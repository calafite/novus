/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-28
 */
#include "editor/lsp_bridge.h"

#include "buffer/buffer.h"
#include "config/config.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/comp_types.h"
#include "editor/complete.h"
#include "editor/config_bridge.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/lsp_cmd.h"
#include "editor/picker.h"
#include "editor/textedit.h"
#include "editor/words.h"
#include "workspace_internal.h"
#include "lsp/host_port.h"
#include "lsp/lsp.h"
#include "lsp/ui.h"
#include "selection/selection.h"

/**
 * lazily allocate a ByteBuffer owned by the heap allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @return success on completion, or an allocation error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator_heap(), 0, slot);
}

/**
 * return the Buffer pointer backing buffer_id.
 */
static Buffer* bridge_get_buffer(void* context, u32 buffer_id) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return ws_buffer(workspace, (BufferId){ .raw = buffer_id })->buf;
}

/**
 * return the LspDoc state owned by buffer_id.
 */
static LspDoc* bridge_get_doc(void* context, u32 buffer_id) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return &ws_buffer(workspace, (BufferId){ .raw = buffer_id })->lsp;
}

/**
 * return the next live buffer raw id after after_id, or 0 when exhausted.
 */
static u32 bridge_next_buffer(void* context, u32 after_id) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return ws_buffer_next_id(workspace, (BufferId){ .raw = after_id }).raw;
}

/**
 * return true when buffer_id refers to a live buffer slot.
 */
static bool bridge_is_live(void* context, u32 buffer_id) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return slab_is_live(workspace->buffers, buffer_id);
}

/**
 * locate an open buffer matching path verbatim or after symlink resolution.
 */
static u32 bridge_find_buffer(void* context, Arena* scratch, ByteSlice path) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    BufferId found = ws_buffer_find_path(workspace, path);
    if (!buffer_id_is_null(found)) {
        return found.raw;
    }
    ByteBuffer* resolved = nullptr;
    if (byte_buffer_create(allocator_heap(), 0, &resolved) == STATUS_OK) {
        if (fs_resolve_target_path(scratch, path, resolved) == STATUS_OK) {
            found = ws_buffer_find_path(workspace, byte_buffer_slice(resolved));
        }
        byte_buffer_destroy(resolved);
    }
    return found.raw;
}

/**
 * open path as a workspace buffer and return its raw id.
 */
static ExecStatus bridge_open_file(void* context, Arena* scratch, ByteSlice path, u32* out_id) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    BufferId id = BUFFER_NULL;
    ExecStatus status = ws_open_file(workspace, scratch, path, &id);
    if (status == STATUS_OK) {
        *out_id = id.raw;
    }
    return status;
}

/**
 * populate metadata describing buffer_id for LSP sync and formatting requests.
 */
static bool bridge_get_meta(void* context, u32 buffer_id, LspDocMeta* out_meta) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    if (!slab_is_live(workspace->buffers, buffer_id)) {
        return false;
    }
    const BufferSlot* slot = ws_buffer_const(workspace, (BufferId){ .raw = buffer_id });
    ByteSlice language = slice_empty();
    static_cast(void, ws_buffer_language(workspace, slot, &language));
    LayoutConfig layout = ws_buffer_layout(workspace, slot);
    *out_meta = (LspDocMeta){
        .language = language,
        .file_path = byte_buffer_slice(slot->real_path),
        .tab_size = ws_buffer_indent_width(workspace, slot, layout.tabstop),
        .insert_spaces = ws_buffer_expandtab(workspace, slot),
        .saved = buffer_file_path(slot->buf).len > 0,
        .is_dirty = buffer_is_dirty(slot->buf),
        .group_open = slot->group_open,
    };
    return true;
}

/**
 * snapshot focused view geometry, selection bounds, mode flags, and UI toggles.
 */
static bool bridge_focused_view(void* context, LspViewSnapshot* out_view) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    const View* view = ws_focused_view_const(workspace);
    Selection primary = sel_set_primary(view->sel);
    u64 start = min_u64(primary.head, primary.anchor);
    u64 end = max_u64(primary.head, primary.anchor);
    bool in_editor = workspace->mode == MODE_INSERT || workspace->mode == MODE_NORMAL;
    if (!in_editor && workspace->mode == MODE_SELECT) {
        in_editor = true;
    }
    *out_view = (LspViewSnapshot){
        .buffer_id = view->buffer.raw,
        .cursor_offset = primary.head,
        .selection_start = start,
        .selection_end = end,
        .top_line_byte = view->anchor.top_line_byte,
        .view_height = view->rect.h,
        .has_selection = start != end,
        .in_insert = workspace->mode == MODE_INSERT,
        .in_editor_mode = in_editor,
        .comp_open = workspace->comp.open,
        .comp_incomplete = workspace->comp.incomplete,
        .comp_path_mode = workspace->comp.path_mode,
        .show_inlay_hints = workspace->options.ui.inlay_hints,
        .show_powerline = workspace->options.ui.powerline,
        .show_semantic_tokens = workspace->options.ui.semantic_tokens,
    };
    return true;
}

/**
 * snapshot the primary typing cursor line range and word prefix length.
 */
static bool bridge_completion_cursor(void* context, LspCompletionCursor* out_cursor) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    EditCtx editor = editor_focus(workspace);
    CompCursor cursor = { 0 };
    if (comp_cursor(&editor, &cursor) != STATUS_OK) {
        return false;
    }
    *out_cursor = (LspCompletionCursor){
        .head = cursor.head,
        .line_start = cursor.line_start,
        .line_end = cursor.line_end,
        .word_back = cursor.word_back,
    };
    return true;
}

/**
 * return a TextSource view over buffer_id's backing Buffer.
 */
static TextSource bridge_text_source(void* context, u32 buffer_id) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return buffer_text_source(ws_buffer_const(workspace, (BufferId){ .raw = buffer_id })->buf);
}

/**
 * return the workspace's LspUi popup and inflight request state.
 */
static LspUi* bridge_get_ui(void* context) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return &workspace->lspui;
}

/**
 * publish a status message to the workspace message line.
 */
static void bridge_post_message(void* context, ByteSlice text) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    ws_set_message_bytes(workspace, text);
}

/**
 * publish an error message to the workspace message line.
 */
static void bridge_post_error(void* context, ByteSlice text) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    ws_set_error_bytes(workspace, text);
}

/**
 * display or dismiss the workspace hover popup.
 */
static void bridge_show_hover(void* context, ByteSlice text, ByteSlice styles) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    LspHover* hover = &workspace->lspui.hover;
    if (text.len == 0) {
        lsp_ui_close_hover(&workspace->lspui);
        return;
    }
    ExecStatus status = STATUS_OK;
    if (hover->text == nullptr) {
        status = byte_buffer_create(allocator_heap(), 0, &hover->text);
    }
    if (status == STATUS_OK && hover->styles == nullptr) {
        status = byte_buffer_create(allocator_heap(), 0, &hover->styles);
    }
    if (status == STATUS_OK) {
        byte_buffer_clear(hover->text);
        byte_buffer_clear(hover->styles);
        hover->truncated = false;
        status = byte_buffer_append(hover->text, text);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(hover->styles, styles);
    }
    if (status != STATUS_OK) {
        lsp_ui_close_hover(&workspace->lspui);
        ws_set_message(workspace, "out of memory");
        return;
    }
    hover->scroll = 0;
    hover->open = true;
}

/**
 * display or dismiss the workspace signature help popup.
 */
static void bridge_show_signature(void* context, ByteSlice text, u32 hl_start, u32 hl_end) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    LspSignature* sig = &workspace->lspui.sig;
    if (text.len == 0) {
        lsp_ui_close_signature(&workspace->lspui);
        return;
    }
    if (sig->text == nullptr) {
        if (byte_buffer_create(allocator_heap(), 0, &sig->text) != STATUS_OK) {
            lsp_ui_close_signature(&workspace->lspui);
            return;
        }
    }
    byte_buffer_clear(sig->text);
    if (byte_buffer_append(sig->text, text) != STATUS_OK) {
        lsp_ui_close_signature(&workspace->lspui);
        return;
    }
    sig->hl_start = hl_start;
    sig->hl_end = hl_end;
    sig->open = true;
}

/**
 * open the location picker populated with resolved LSP navigation targets.
 */
static ExecStatus bridge_show_locations(void* context, const LspLocation* items, u32 count) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    ByteBuffer* strings = nullptr;
    ByteBuffer* entries = nullptr;
    ExecStatus status = byte_buffer_create(allocator_heap(), 0, &strings);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator_heap(), 0, &entries);
    }
    for (u32 index = 0; status == STATUS_OK && index < count; index += 1U) {
        status = picker_list_push(
            strings, entries, items[index].label, items[index].file_path, items[index].buffer_id,
            items[index].byte_offset
        );
    }
    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_LOCATIONS, &strings, &entries);
    }
    byte_buffer_destroy(entries);
    byte_buffer_destroy(strings);
    return status;
}

/**
 * open the code actions picker populated with cached action titles.
 */
static ExecStatus bridge_show_actions(void* context, const LspActionItem* items, u32 count) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    ByteBuffer* strings = nullptr;
    ByteBuffer* entries = nullptr;
    ExecStatus status = byte_buffer_create(allocator_heap(), 0, &strings);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator_heap(), 0, &entries);
    }
    for (u32 index = 0; status == STATUS_OK && index < count; index += 1U) {
        status = picker_list_push(
            strings, entries, items[index].title, slice_empty(), 0, items[index].index
        );
    }
    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_ACTIONS, &strings, &entries);
    }
    byte_buffer_destroy(entries);
    byte_buffer_destroy(strings);
    return status;
}

/**
 * jump the focused view to offset in buffer_id, recording jump list history.
 */
static ExecStatus bridge_jump_to(
    void* context,
    u32 buffer_id,
    u64 offset,
    bool notify,
    bool* out_jumped
) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    return lcmd_jump_buffer_result(
        workspace, (BufferId){ .raw = buffer_id }, offset, notify, out_jumped
    );
}

/**
 * copy text into the completion engine's shared string arena.
 */
static ExecStatus push_comp_string(CompState* comp, ByteSlice text, u32* out_off, u32* out_len) {
    u64 before = byte_buffer_length(comp->strings);
    if (before + text.len > COMP_STRINGS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(ensure_buf(&comp->strings));
    *out_off = narrow_u32(before);
    TRY(byte_buffer_append(comp->strings, text));
    *out_len = narrow_u32(byte_buffer_length(comp->strings) - *out_off);
    return STATUS_OK;
}

/**
 * append one LSP completion item and its additional text edits into CompState.
 */
static ExecStatus push_comp_item(
    CompState* comp,
    const LspCompletionItem* source,
    const LspCompletionExtra* extras,
    u32 extra_total
) {
    CompItem item = {
        .back = source->back,
        .fwd = source->fwd,
        .kind = source->kind,
        .source = COMP_SRC_LSP,
        .seq = comp->seq,
    };
    comp->seq += 1U;
    TRY(push_comp_string(comp, source->label, &item.label_off, &item.label_len));
    TRY(push_comp_string(comp, source->filter, &item.filter_off, &item.filter_len));
    TRY(push_comp_string(comp, source->detail, &item.detail_off, &item.detail_len));
    TRY(push_comp_string(comp, source->insert_text, &item.text_off, &item.text_len));
    item.extra_off =
        narrow_u32(byte_buffer_length(comp->extras) / static_cast(u64, sizeof(CompExtra)));
    for (u32 offset = 0; offset < source->extra_count; offset += 1U) {
        if (source->extra_offset + offset >= extra_total) {
            break;
        }
        const LspCompletionExtra* extra_src = &extras[source->extra_offset + offset];
        CompExtra extra = {
            .start_line = extra_src->start_line,
            .start_char = extra_src->start_char,
            .end_line = extra_src->end_line,
            .end_char = extra_src->end_char,
        };
        TRY(push_comp_string(comp, extra_src->text, &extra.text_off, &extra.text_len));
        TRY(ensure_buf(&comp->extras));
        TRY(byte_buffer_append(
            comp->extras,
            slice_from_parts(reinterpret_cast(const u8*, &extra), static_cast(u64, sizeof(extra)))
        ));
        item.extra_count += 1U;
    }
    TRY(ensure_buf(&comp->items));
    return byte_buffer_append(
        comp->items,
        slice_from_parts(reinterpret_cast(const u8*, &item), static_cast(u64, sizeof(item)))
    );
}

/**
 * deliver a completed LSP completion batch to the completion engine.
 */
static ExecStatus bridge_deliver_completions(void* context, const LspCompletionBatch* batch) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    EditCtx editor = editor_focus(workspace);
    CompCursor cursor = { 0 };
    if (comp_cursor(&editor, &cursor) != STATUS_OK) {
        return STATUS_OK;
    }
    TRY(comp_lsp_begin(workspace, &cursor));
    CompState* comp = &workspace->comp;
    ExecStatus status = STATUS_OK;
    u32 limit = min_u32(batch->count, COMP_LSP_ITEMS_MAX);
    for (u32 index = 0; status == STATUS_OK && index < limit; index += 1U) {
        status = push_comp_item(comp, &batch->items[index], batch->extras, batch->extra_count);
    }
    if (status != STATUS_OK) {
        comp_close(workspace);
        return status;
    }
    status = comp_lsp_finish(workspace, batch->incomplete);
    if (status != STATUS_OK) {
        comp_close(workspace);
    }
    return status;
}

/**
 * update completion engine flags when a trigger character starts completion.
 */
static ExecStatus bridge_update_completions(void* context, const LspCompletionBatch* batch) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    if (batch != nullptr && batch->clear_manual) {
        workspace->comp.manual = false;
        workspace->comp.want_local = false;
    }
    return STATUS_OK;
}

/**
 * open the rename prompt prefilled with current_name.
 */
static ExecStatus bridge_prompt_rename(void* context, ByteSlice current_name) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    TRY(ex_prompt_open(workspace, PROMPT_RENAME));
    TRY(ensure_buf(&workspace->prompt.text));
    TRY(byte_buffer_append(workspace->prompt.text, current_name));
    workspace->prompt.cursor = narrow_u32(byte_buffer_length(workspace->prompt.text));
    return STATUS_OK;
}

/**
 * close completion popups and cancel pending format-on-save for a terminated server slot.
 */
static void bridge_server_gone(void* context, u32 server_slot) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    comp_close(workspace);
    const FormatState* save = workspace->fmtsave;
    bool waiting = format_state_phase(save) == FMTSAVE_WAITING && format_state_is_lsp(save);
    u32 buffer_id = format_state_buffer(save);
    if (waiting && slab_is_live(workspace->buffers, buffer_id)) {
        if (ws_buffer_const(workspace, (BufferId){ .raw = buffer_id })->lsp.server
            == server_slot + 1U) {
            config_format_lsp_done(config_bridge_port(workspace), buffer_id, false);
        }
    }
}

/**
 * request a redraw after asynchronous LSP updates (handled by the main loop poll flag).
 */
static void bridge_request_redraw(void* context) {
    static_cast(void, context);
}

/**
 * prepare and apply an array of LspTextEdits to buffer_id as one undo group.
 */
static ExecStatus bridge_apply_edits(
    void* context,
    u32 buffer_id,
    const LspTextEdit* edits,
    u32 count
) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    TextEditList list = { 0 };
    tedit_init(&list);
    ExecStatus status = STATUS_OK;
    for (u32 index = 0; status == STATUS_OK && index < count; index += 1U) {
        u64 start = edits[index].byte_offset;
        u64 end = start + edits[index].delete_len;
        status = tedit_push(&list, start, end, edits[index].insert_text, 0);
    }
    if (status == STATUS_OK) {
        status = tedit_apply(workspace, (BufferId){ .raw = buffer_id }, &list);
    }
    tedit_destroy(&list);
    return status;
}

/**
 * reserve hook for host-delegated workspace edits (parsed inside novus_lsp).
 */
static ExecStatus bridge_apply_workspace_edit(
    void* context,
    u32 buffer_id,
    const ByteSlice* payload,
    ByteBuffer* out_reason
) {
    static_cast(void, context);
    static_cast(void, buffer_id);
    static_cast(void, payload);
    static_cast(void, out_reason);
    return STATUS_ERR_INVALID;
}

/**
 * notify the format-on-save state machine that an LSP formatting request completed.
 */
static void bridge_on_format_done(void* context, u32 buffer_id, u64 request_id, ExecStatus status) {
    static_cast(void, request_id);
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    config_format_lsp_done(config_bridge_port(workspace), buffer_id, status == STATUS_OK);
}

/**
 * gather buffer word candidates matching prefix into out_words.
 */
static ExecStatus bridge_word_candidates(
    void* context,
    u32 buffer_id,
    ByteSlice prefix,
    ByteBuffer* out_words
) {
    Workspace* workspace = reinterpret_cast(Workspace*, context);
    if (!slab_is_live(workspace->buffers, buffer_id)) {
        return STATUS_ERR_NOT_FOUND;
    }
    BufferSlot* slot = ws_buffer(workspace, (BufferId){ .raw = buffer_id });
    TRY(words_ensure(&slot->words, slot->buf));
    const WordOcc* items = words_items(&slot->words);
    u64 count = words_count(&slot->words);
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].len < prefix.len) {
            continue;
        }
        u8 word_bytes[WORD_LEN_MAX];
        if (buffer_read(slot->buf, items[index].start, items[index].len, word_bytes) != STATUS_OK) {
            continue;
        }
        ByteSlice word = slice_from_parts(word_bytes, items[index].len);
        if (prefix.len == 0 || slice_starts_with(word, prefix)) {
            TRY(byte_buffer_append(out_words, word));
            TRY(byte_buffer_append(out_words, SLICE_LIT("\n")));
        }
    }
    return STATUS_OK;
}

/**
 * reserve hook for host-executed commands (dispatched through workspace/executeCommand).
 */
static ExecStatus bridge_execute_command(void* context, ByteSlice name, ByteSlice args_json) {
    static_cast(void, context);
    static_cast(void, name);
    static_cast(void, args_json);
    return STATUS_OK;
}

/**
 * build the concrete Workspace adapter implementing LspHostPort.
 */
LspHostPort lsp_bridge_port(Workspace* workspace) {
    return (LspHostPort){
        .context = workspace,
        .docs = {
            .get_buffer = bridge_get_buffer,
            .get_doc = bridge_get_doc,
            .next_buffer = bridge_next_buffer,
            .is_live = bridge_is_live,
            .find_buffer = bridge_find_buffer,
            .open_file = bridge_open_file,
            .get_meta = bridge_get_meta,
            .focused_view = bridge_focused_view,
            .completion_cursor = bridge_completion_cursor,
            .text_source = bridge_text_source,
        },
        .ui = {
            .get_ui = bridge_get_ui,
            .post_message = bridge_post_message,
            .post_error = bridge_post_error,
            .show_hover = bridge_show_hover,
            .show_signature = bridge_show_signature,
            .show_locations = bridge_show_locations,
            .show_actions = bridge_show_actions,
            .jump_to = bridge_jump_to,
            .deliver_completions = bridge_deliver_completions,
            .update_completions = bridge_update_completions,
            .prompt_rename = bridge_prompt_rename,
            .server_gone = bridge_server_gone,
            .request_redraw = bridge_request_redraw,
        },
        .edits = {
            .apply_edits = bridge_apply_edits,
            .apply_workspace_edit = bridge_apply_workspace_edit,
            .on_format_done = bridge_on_format_done,
            .word_candidates = bridge_word_candidates,
            .execute_command = bridge_execute_command,
        },
    };
}

/**
 * bind workspace's LspHostPort adapter onto workspace->lsp.
 */
void lsp_bridge_attach(Workspace* workspace) {
    lsp_set_host_port(&workspace->lsp, lsp_bridge_port(workspace));
}
