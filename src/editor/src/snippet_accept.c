/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-29
 */
#include "snippet_accept.h"

#include "buffer/buffer.h"
#include "complete.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "comp_types.h"
#include "edit_ops.h"
#include "editor.h"
#include "selection/edit.h"
#include "selection/selection.h"
#include "snippet.h"
#include "snippet_text.h"
#include "textedit.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u8 TAG_SECONDARY = 1U;
static constexpr u8 TAG_PRIMARY = 2U;

typedef struct {
    BufferId buffer;
    u64 identity;
    u64 revision;
    SelectionSet* selections;
} SnipSnapshot;

typedef struct {
    TextEditList edits;
    ByteBuffer* offsets;
    ByteBuffer* texts;
    SelectionSet* swept;
    SelectionSet* cursors;
} SnipPlan;

/**
 * compares two equally sized buffer ranges.
 *
 * @param buffer target buffer, must not be null.
 * @param first start of the first range.
 * @param second start of the second range.
 * @param length size of both ranges in bytes.
 * @param out_equal destination for the comparison result, must not be null.
 * @return success, or a buffer read error.
 */
[[nodiscard]] static ExecStatus ranges_equal(
    const Buffer* buffer,
    u64 first,
    u64 second,
    u64 length,
    bool* out_equal
) {
    *out_equal = false;
    for (u64 offset = 0U; offset < length; offset += 1U) {
        u8 left = 0U;
        u8 right = 0U;
        TRY(buffer_read(buffer, first + offset, 1U, &left));
        TRY(buffer_read(buffer, second + offset, 1U, &right));
        if (left != right) {
            return STATUS_OK;
        }
    }
    *out_equal = true;
    return STATUS_OK;
}

/**
 * checks that every cursor directly follows the text typed at the primary one,
 * so that replacing it cannot remove anything else.
 *
 * @param edit focused edit context, must not be null.
 * @param back size of the typed trigger in bytes.
 * @param out_match destination for the result, must not be null.
 * @return success, or a buffer read error.
 */
[[nodiscard]] static ExecStatus triggers_match(const EditCtx* edit, u64 back, bool* out_match) {
    *out_match = false;
    const SelectionSet* selections = edit->view->sel;
    const u64 primary = sel_set_primary(selections).head;
    if (back == 0U || primary < back) {
        return STATUS_OK;
    }
    u8 trigger = 0U;
    TRY(buffer_read(edit->buf, primary - back, 1U, &trigger));
    if (trigger != '@') {
        return STATUS_OK;
    }
    for (u64 index = 0U; index < sel_set_count(selections); index += 1U) {
        const u64 head = sel_set_items(selections)[index].head;
        if (head < back) {
            return STATUS_OK;
        }
        bool equal = false;
        TRY(ranges_equal(edit->buf, primary - back, head - back, back, &equal));
        if (!equal) {
            return STATUS_OK;
        }
    }
    *out_match = true;
    return STATUS_OK;
}

/**
 * reports whether the editing context is still the one captured before the
 * provider ran.
 *
 * @param workspace active workspace, must not be null.
 * @param snapshot context captured earlier, must not be null.
 * @return true when mode, buffer contents and selections are unchanged.
 */
[[nodiscard]] static bool snapshot_holds(Workspace* workspace, const SnipSnapshot* snapshot) {
    if (workspace->modal.mode != MODE_INSERT) {
        return false;
    }
    if (!session_buffer_live(workspace->session, snapshot->buffer.raw)) {
        return false;
    }
    const EditCtx edit = editor_focus(workspace);
    if (!buffer_id_eq(edit.view->buffer, snapshot->buffer)) {
        return false;
    }
    if (edit.slot->identity != snapshot->identity) {
        return false;
    }
    if (buffer_edit_rev(edit.buf) != snapshot->revision) {
        return false;
    }
    return sel_set_equal(edit.view->sel, snapshot->selections);
}

/**
 * copies the leading blanks of the line holding a cursor.
 *
 * @param buffer source buffer, must not be null.
 * @param head cursor byte offset.
 * @param indent destination, cleared first, must not be null.
 * @return success, overflow for excessive indentation, or a read or allocation error.
 */
[[nodiscard]] static ExecStatus copy_indent(const Buffer* buffer, u64 head, ByteBuffer* indent) {
    u64 line = 0U;
    u64 start = 0U;
    TRY(buffer_line_at(buffer, head, &line, &start));
    byte_buffer_clear(indent);
    for (u64 offset = start; offset < head; offset += 1U) {
        u8 byte = 0U;
        TRY(buffer_read(buffer, offset, 1U, &byte));
        if (byte != ' ' && byte != '\t') {
            return STATUS_OK;
        }
        if (byte_buffer_length(indent) >= SNIP_EXPANSION_MAX) {
            return STATUS_ERR_OVERFLOW;
        }
        TRY(byte_buffer_append(indent, slice_from_parts(&byte, 1U)));
    }
    return STATUS_OK;
}

/**
 * validates provider output independently of where it will be inserted.
 *
 * @param expansion provider output, must not be null.
 * @return true when the text has no NUL and both size and cursor are in range.
 */
[[nodiscard]] static bool expansion_valid(const SnipExpansion* expansion) {
    const ByteSlice text = byte_buffer_slice(expansion->text);
    if (text.len > SNIP_EXPANSION_MAX || expansion->cursor > text.len) {
        return false;
    }
    for (u64 index = 0U; index < text.len; index += 1U) {
        if (text.ptr[index] == 0U) {
            return false;
        }
    }
    return true;
}

/**
 * allocates the empty buffers of an edit plan.
 *
 * @param plan zeroed plan to initialize, must not be null.
 * @param allocator allocator for plan storage.
 * @return success, or an allocation error; the plan must be destroyed either way.
 */
[[nodiscard]] static ExecStatus plan_init(SnipPlan* plan, Allocator allocator) {
    tedit_init(&plan->edits, allocator);
    TRY(byte_buffer_create(allocator, 0U, &plan->offsets));
    TRY(byte_buffer_create(allocator, 0U, &plan->texts));
    TRY(sel_set_create(allocator, &plan->swept));
    return sel_set_create(allocator, &plan->cursors);
}

/**
 * releases an edit plan, including one that failed to initialize.
 *
 * @param plan plan to destroy, must not be null.
 */
static void plan_destroy(SnipPlan* plan) {
    sel_set_destroy(plan->cursors);
    sel_set_destroy(plan->swept);
    byte_buffer_destroy(plan->texts);
    byte_buffer_destroy(plan->offsets);
    tedit_destroy(&plan->edits);
}

/**
 * adds one replacement per cursor, indented for that cursor's line.
 *
 * @param plan initialized plan, must not be null.
 * @param edit focused edit context, must not be null.
 * @param expansion validated provider output, must not be null.
 * @param back size of the replaced trigger in bytes.
 * @param indent scratch buffer for indentation, must not be null.
 * @return success, overflow when the insertion is too large, or an allocation error.
 */
[[nodiscard]] static ExecStatus plan_edits(
    SnipPlan* plan,
    const EditCtx* edit,
    const SnipExpansion* expansion,
    u64 back,
    ByteBuffer* indent
) {
    const SelectionSet* selections = edit->view->sel;
    u64 inserted = 0U;
    for (u64 index = 0U; index < sel_set_count(selections); index += 1U) {
        const u64 head = sel_set_items(selections)[index].head;
        TRY(copy_indent(edit->buf, head, indent));
        const SnipTextSpec spec = {
            .text = byte_buffer_slice(expansion->text),
            .cursor = expansion->cursor,
            .indent = byte_buffer_slice(indent),
            .newline = SLICE_LIT("\n"),
        };
        u64 offset = 0U;
        TRY(snip_text_build(spec, plan->texts, &offset));
        const ByteSlice text = byte_buffer_slice(plan->texts);
        if (text.len > SNIP_TOTAL_MAX - inserted) {
            return STATUS_ERR_OVERFLOW;
        }
        inserted += text.len;
        u8 tag = TAG_SECONDARY;
        if (index == sel_set_primary_index(selections)) {
            tag = TAG_PRIMARY;
        }
        TRY(tedit_push(&plan->edits, head - back, head, text, tag));
        TRY(byte_buffer_append(
            plan->offsets, slice_from_parts(reinterpret_cast(const u8*, &offset), sizeof(offset))
        ));
    }
    return STATUS_OK;
}

/**
 * computes the final cursors from the sorted edits, merging any that coincide.
 *
 * working this out before the buffer changes keeps the last fallible steps to
 * the edit itself.
 *
 * @param plan plan holding prepared edits, must not be null.
 * @return success, or an allocation error.
 */
[[nodiscard]] static ExecStatus plan_cursors(SnipPlan* plan) {
    const TextEdit* edits = tedit_items(&plan->edits);
    const u64* offsets = reinterpret_cast(
        const u64*, reinterpret_cast(const void*, byte_buffer_data(plan->offsets))
    );
    u64 inserted = 0U;
    u64 deleted = 0U;
    u64 primary = 0U;
    for (u64 index = 0U; index < tedit_count(&plan->edits); index += 1U) {
        const TextEdit* edit = &edits[index];
        assert(edit->start >= deleted);
        const u64 landed = edit->start - deleted + inserted;
        if (edit->tag == TAG_PRIMARY) {
            primary = index;
        }
        TRY(sel_set_push(plan->cursors, sel_point(landed + offsets[edit->order])));
        inserted += edit->text_len;
        deleted += edit->end - edit->start;
    }
    sel_set_set_primary(plan->cursors, primary);
    return sel_set_normalize(plan->cursors);
}

/**
 * builds the complete edit plan without touching the buffer.
 *
 * @param plan initialized plan, must not be null.
 * @param edit focused edit context, must not be null.
 * @param expansion validated provider output, must not be null.
 * @param back size of the replaced trigger in bytes.
 * @return success, or an overflow, range or allocation error.
 */
[[nodiscard]] static ExecStatus plan_build(
    SnipPlan* plan,
    const EditCtx* edit,
    const SnipExpansion* expansion,
    u64 back
) {
    ByteBuffer* indent = nullptr;
    TRY(byte_buffer_create(byte_buffer_allocator(plan->texts), 0U, &indent));
    const ExecStatus status = plan_edits(plan, edit, expansion, back, indent);
    byte_buffer_destroy(indent);
    if (status != STATUS_OK) {
        return status;
    }
    TRY(tedit_prepare(&plan->edits, buffer_total_bytes(edit->buf), false));
    TRY(plan_cursors(plan));
    byte_buffer_clear(plan->texts);
    return tedit_to_set(&plan->edits, plan->swept, plan->texts);
}

/**
 * applies a finished plan inside the open insert undo group.
 *
 * @param edit focused edit context, must not be null.
 * @param plan complete plan whose cursors move into the view, must not be null.
 * @return success, or an edit or allocation error.
 */
[[nodiscard]] static ExecStatus plan_apply(EditCtx* edit, SnipPlan* plan) {
    if (!edit->slot->group_open) {
        TRY(ed_group_begin(edit));
    }
    const ByteSlice* texts = reinterpret_cast(
        const ByteSlice*, reinterpret_cast(const void*, byte_buffer_data(plan->texts))
    );
    const SelEditSpec spec = { SEL_EDIT_REPLACE, SEL_LAND_COVER };
    TRY(ed_sweep_other(edit, plan->swept, spec, texts, tedit_count(&plan->edits)));
    ed_swap_set(edit, &plan->cursors);
    return ed_changes_finish(edit, false, ASSOC_AFTER);
}

/**
 * plans and inserts validated provider output, reporting output that cannot be
 * placed.
 *
 * @param workspace active workspace, must not be null.
 * @param expansion provider output, must not be null.
 * @param back size of the replaced trigger in bytes.
 * @return success, also after a reported rejection, or an allocation or edit error.
 */
[[nodiscard]] static ExecStatus insert_expansion(
    Workspace* workspace,
    const SnipExpansion* expansion,
    u64 back
) {
    if (!expansion_valid(expansion)) {
        ws_set_message(workspace, "snippet: expansion is invalid or too large");
        return STATUS_OK;
    }
    EditCtx edit = editor_focus(workspace);
    SnipPlan plan = { 0 };
    ExecStatus status = plan_init(&plan, workspace->allocator);
    if (status == STATUS_OK) {
        status = plan_build(&plan, &edit, expansion, back);
    }
    if (status == STATUS_OK) {
        status = plan_apply(&edit, &plan);
    } else if (status != STATUS_ERR_OOM) {
        ws_set_message(workspace, "snippet: expansion is invalid or too large");
        status = STATUS_OK;
    }
    plan_destroy(&plan);
    return status;
}

/**
 * runs the provider and inserts its output if the editing context is unchanged.
 *
 * @param workspace active workspace, must not be null.
 * @param view definition to expand, must not be null.
 * @param snapshot context captured before the call, must not be null.
 * @param back size of the replaced trigger in bytes.
 * @return success, also after a reported failure, or an allocation or edit error.
 */
[[nodiscard]] static ExecStatus run_provider(
    Workspace* workspace,
    const SnipView* view,
    const SnipSnapshot* snapshot,
    u64 back
) {
    ByteBuffer* text = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0U, &text));
    SnipExpansion expansion = { .text = text };
    ExecStatus status = view->expand(view->context, view->token, &expansion);
    if (status == STATUS_OK && !snapshot_holds(workspace, snapshot)) {
        ws_set_message(workspace, "snippet: the buffer changed during expansion");
    } else if (status == STATUS_OK) {
        status = insert_expansion(workspace, &expansion, back);
    } else if (status != STATUS_ERR_OOM) {
        status = STATUS_OK;
    }
    byte_buffer_destroy(text);
    return status;
}

/**
 * expands the selected snippet once and replaces its trigger at every cursor.
 *
 * @param workspace active workspace in insert mode, must not be null.
 * @param item copy of the selected snippet candidate, must not be null.
 * @param delta cursor movement in bytes since the completion request.
 * @return success, also after a reported rejection, or an allocation or edit error.
 */
[[nodiscard]] ExecStatus snip_accept(Workspace* workspace, const CompItem* item, i64 delta) {
    assert(workspace != nullptr);
    assert(item != nullptr);

    comp_close(workspace);
    SnipView view = { 0 };
    if (!snip_reg_find(workspace->snippets, item->ref, &view)) {
        ws_set_message(workspace, "snippet: the definition is no longer available");
        return STATUS_OK;
    }
    const EditCtx edit = editor_focus(workspace);
    const i64 back = static_cast(i64, item->back) + delta;
    bool match = false;
    if (back > 0) {
        TRY(triggers_match(&edit, static_cast(u64, back), &match));
    }
    if (!match) {
        ws_set_message(workspace, "snippet: every cursor must follow the same trigger");
        return STATUS_OK;
    }
    SnipSnapshot snapshot = {
        .buffer = edit.view->buffer,
        .identity = edit.slot->identity,
        .revision = buffer_edit_rev(edit.buf),
    };
    TRY(sel_set_clone(workspace->allocator, edit.view->sel, &snapshot.selections));
    const ExecStatus status = run_provider(workspace, &view, &snapshot, static_cast(u64, back));
    sel_set_destroy(snapshot.selections);
    return status;
}
