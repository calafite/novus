/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-29
 */
#include "comp_accept.h"
#include "complete.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "comp_types.h"
#include "snippet_accept.h"
#include "edit_ops.h"
#include "editor.h"
#include "textedit.h"
#include "workspace_internal.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "selection/edit.h"
#include "selection/selection.h"

#include <assert.h>

typedef struct {
    const CompItem* item;
    ByteSlice text;
    i64 delta;
} CursorEditSpec;

typedef struct {
    TextEditList list;
    SelectionSet* swept;
    SelectionSet* cursors;
    ByteBuffer* texts;
} AcceptEdit;

/**
 * reports whether offset lies on a UTF-8 codepoint boundary or buffer end.
 *
 * @param buffer target buffer to inspect, must not be null.
 * @param offset byte offset to check.
 * @return true when offset is not inside a UTF-8 continuation sequence.
 */
static bool is_boundary(const Buffer* buffer, u64 offset) {
    if (offset >= buffer_total_bytes(buffer)) {
        return true;
    }
    u8 byte = 0;
    return buffer_read(buffer, offset, 1, &byte) == STATUS_OK && (byte & 0xC0U) != 0x80U;
}

/**
 * pushes primary and secondary cursor replacement edits onto list, checking
 * bounds and UTF-8 boundaries for every cursor.
 *
 * @param edit active edit context, must not be null.
 * @param spec replacement item, text, and column delta.
 * @param list destination text edit list, must not be null.
 * @param out_fit destination flag set to false when edits cannot fit, must not be null.
 * @return success on completion, or out-of-memory.
 */
static ExecStatus push_cursor_edits(
    const EditCtx* edit,
    CursorEditSpec spec,
    TextEditList* list,
    bool* out_fit
) {
    const SelectionSet* set = edit->view->sel;
    u64 count = sel_set_count(set);
    i64 signed_back = static_cast(i64, spec.item->back) + spec.delta;
    if (signed_back < 0) {
        *out_fit = false;
        return STATUS_OK;
    }
    u64 back = static_cast(u64, signed_back);
    u64 total = buffer_total_bytes(edit->buf);
    *out_fit = true;
    for (u64 cursor_index = 0; cursor_index < count; cursor_index += 1U) {
        u64 head = sel_set_items(set)[cursor_index].head;
        if (head < back || head + spec.item->fwd > total) {
            *out_fit = false;
            return STATUS_OK;
        }
        u64 start = head - back;
        u64 end = head + spec.item->fwd;
        if (!is_boundary(edit->buf, start) || !is_boundary(edit->buf, end)) {
            *out_fit = false;
            return STATUS_OK;
        }
        u8 tag = 1U;
        if (cursor_index == sel_set_primary_index(set)) {
            tag = 2U;
        }
        ExecStatus status = tedit_push(list, start, end, spec.text, tag);
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * pushes additional LSP text edits associated with item onto list using the
 * open document mirror.
 *
 * @param workspace active workspace, must not be null.
 * @param edit active edit context, must not be null.
 * @param item accepted completion item, must not be null.
 * @param list destination text edit list, must not be null.
 * @param out_fit destination flag set to false when edits cannot fit, must not be null.
 * @return success on completion, or out-of-memory.
 */
static ExecStatus push_extra_edits(
    const Workspace* workspace,
    const EditCtx* edit,
    const CompItem* item,
    TextEditList* list,
    bool* out_fit
) {
    *out_fit = true;
    if (item->extra_count == 0) {
        return STATUS_OK;
    }
    const LspDoc* doc = ws_buffer_const(workspace, edit->view->buffer)->lsp;
    LspEncoding enc = LSP_ENC_UTF16;
    if (!lsp_doc_encoding(workspace->lsp, doc, &enc)) {
        *out_fit = false;
        return STATUS_OK;
    }
    const CompState* comp = &workspace->comp;
    const CompExtra* extras = reinterpret_cast(
        const CompExtra*, reinterpret_cast(const void*, byte_buffer_data(comp->extras))
    );
    const LspMirror* mirror = lsp_doc_mirror(doc);
    u64 line_count = lsp_mirror_line_count(mirror);
    for (u32 extra_index = 0; extra_index < item->extra_count; extra_index += 1U) {
        const CompExtra* extra = &extras[item->extra_off + extra_index];
        LspPos from = { .line = extra->start_line, .character = extra->start_char };
        LspPos to = { .line = extra->end_line, .character = extra->end_char };
        if (from.line >= line_count || to.line >= line_count) {
            *out_fit = false;
            return STATUS_OK;
        }
        u64 start = lsp_mirror_to_byte(mirror, enc, from);
        u64 end = lsp_mirror_to_byte(mirror, enc, to);
        ByteSlice text = comp_string(comp, extra->text_off, extra->text_len);
        ExecStatus status = tedit_push(list, start, end, text, 0);
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * computes post-acceptance cursor positions from swept spans or change maps
 * for each tagged cursor edit in list.
 *
 * @param list prepared text edit list, must not be null.
 * @param swept selection set swept by the edit, must not be null.
 * @param changes workspace change log for fallback mapping, must not be null.
 * @param out destination selection set receiving cursor points, must not be null.
 * @return success on completion, or out-of-memory.
 */
static ExecStatus cursors_after(
    const TextEditList* list,
    const SelectionSet* swept,
    const ChangeSet* changes,
    SelectionSet* out
) {
    const TextEdit* edits = tedit_items(list);
    const Selection* spans = sel_set_items(swept);
    u64 count = tedit_count(list);
    bool aligned = sel_set_count(swept) == count;
    u64 primary = 0;
    for (u64 edit_index = 0; edit_index < count; edit_index += 1U) {
        if (edits[edit_index].tag == 0) {
            continue;
        }
        if (edits[edit_index].tag == 2U) {
            primary = sel_set_count(out);
        }
        u64 offset = 0;
        if (aligned) {
            offset = sel_end(spans[edit_index]);
        } else {
            offset = change_map_pos(changes, edits[edit_index].end, ASSOC_AFTER);
        }
        ExecStatus status = sel_set_push(out, sel_point(offset));
        if (status != STATUS_OK) {
            return status;
        }
    }
    sel_set_set_primary(out, primary);
    return STATUS_OK;
}

/**
 * executes prepared acceptance edits inside an undo group, updates cursors,
 * and commits change notifications.
 *
 * @param workspace active workspace, must not be null.
 * @param edit active edit context, must not be null.
 * @param accept prepared edit state, must not be null.
 * @return success on completion, or a sweep or selection error.
 */
static ExecStatus apply_accept(Workspace* workspace, EditCtx* edit, AcceptEdit* accept) {
    ExecStatus status = STATUS_OK;
    if (!edit->slot->group_open) {
        status = ed_group_begin(edit);
    }
    if (status == STATUS_OK) {
        status = ed_sweep_other(
            edit, accept->swept, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER },
            reinterpret_cast(
                const ByteSlice*, reinterpret_cast(const void*, byte_buffer_data(accept->texts))
            ),
            tedit_count(&accept->list)
        );
    }
    if (status == STATUS_OK) {
        status = cursors_after(
            &accept->list, accept->swept, session_changes(workspace->session), accept->cursors
        );
    }
    if (status == STATUS_OK) {
        ed_swap_set(edit, &accept->cursors);
        status = ed_changes_finish(edit, false, ASSOC_AFTER);
    }
    return status;
}

/**
 * builds and validates the cursor and extra edits for an accepted completion
 * item into accept.
 *
 * @param workspace active workspace, must not be null.
 * @param edit active edit context, must not be null.
 * @param spec replacement item, text, and column delta.
 * @param accept initialized acceptance scratch state, must not be null.
 * @param out_fit destination flag set to true when edits fit cleanly, must not be null.
 * @return success on completion, or an allocation error.
 */
static ExecStatus prepare_accept(
    const Workspace* workspace,
    const EditCtx* edit,
    CursorEditSpec spec,
    AcceptEdit* accept,
    bool* out_fit
) {
    *out_fit = false;
    bool fit_extra = false;
    ExecStatus status = push_cursor_edits(edit, spec, &accept->list, out_fit);
    if (status != STATUS_OK || !*out_fit) {
        return status;
    }
    status = push_extra_edits(workspace, edit, spec.item, &accept->list, &fit_extra);
    if (status != STATUS_OK) {
        return status;
    }
    if (!fit_extra) {
        *out_fit = false;
        return STATUS_OK;
    }
    status = tedit_prepare(&accept->list, buffer_total_bytes(edit->buf), false);
    if (status == STATUS_ERR_INVALID) {
        *out_fit = false;
        return STATUS_OK;
    }
    if (status != STATUS_OK) {
        return status;
    }
    status = tedit_to_set(&accept->list, accept->swept, accept->texts);
    if (status == STATUS_ERR_INVALID) {
        *out_fit = false;
        return STATUS_OK;
    }
    *out_fit = status == STATUS_OK;
    return status;
}

/**
 * replaces the typed prefix at every cursor with the selected candidate and
 * applies its additional edits inside one undo sweep, reopening on directories.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or a sweep, selection, or reopen error.
 */
[[nodiscard]] ExecStatus comp_accept(Workspace* workspace) {
    CompState* comp = &workspace->comp;
    assert(comp->open);
    EditCtx edit = editor_focus(workspace);
    i64 delta = 0;
    u64 matches = comp_match_count(comp);
    if (workspace->modal.mode != MODE_INSERT || matches == 0) {
        comp_close(workspace);
        return STATUS_OK;
    }
    if (!comp_cursor_context(&edit, comp, &delta)) {
        comp_close(workspace);
        return STATUS_OK;
    }
    const CompMatch* match = &comp_matches(comp)[min_u64(comp->selected, matches - 1U)];
    const CompItem item = comp_items(comp)[match->item];
    if (item.source == COMP_SRC_SNIPPET) {
        return snip_accept(workspace, &item, delta);
    }
    AcceptEdit accept = { 0 };
    tedit_init(&accept.list, workspace->allocator);
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &accept.texts);
    if (status == STATUS_OK) {
        status = sel_set_create(workspace->allocator, &accept.swept);
    }
    if (status == STATUS_OK) {
        status = sel_set_create(workspace->allocator, &accept.cursors);
    }
    bool fit = false;
    if (status == STATUS_OK) {
        CursorEditSpec spec = {
            .item = &item,
            .text = comp_string(comp, item.text_off, item.text_len),
            .delta = delta,
        };
        status = prepare_accept(workspace, &edit, spec, &accept, &fit);
    }
    if (status == STATUS_OK && !fit) {
        ws_set_message(workspace, "completion: the edit does not fit the text");
        comp_close(workspace);
    }
    bool reopen = (item.flags & COMP_FLAG_DIR) != 0;
    if (status == STATUS_OK && fit) {
        status = apply_accept(workspace, &edit, &accept);
        comp_close(workspace);
    }
    byte_buffer_destroy(accept.texts);
    sel_set_destroy(accept.cursors);
    sel_set_destroy(accept.swept);
    tedit_destroy(&accept.list);
    if (status != STATUS_OK) {
        return status;
    }
    if (fit && reopen) {
        return comp_open(workspace, false);
    }
    return STATUS_OK;
}
