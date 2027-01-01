/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2027-01-01
 */
#include "workspace_internal.h"
#include "ws_bus.h"
#include "overlay.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "filter.h"
#include "gitsigns.h"
#include "grammar_install.h"
#include "job.h"
#include "msgbuf.h"
#include "picker.h"
#include "picker_preview.h"
#include "tree.h"
#include "grammar/catalog.h"
#include "lsp/host.h"
#include "syntax/lex.h"
#include "syntax/language_defaults.h"
#include "syntax/syntax.h"
#include "term/layout.h"

#include <assert.h>

static constexpr u64 WS_MMAP_THRESHOLD = 256ULL * 1024ULL;

/**
 * cancel buffer-scoped background tasks, detach observers, and destroy a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier to destroy.
 */
void ws_slot_destroy(Workspace* workspace, BufferId id) {
    if (buffer_id_eq(workspace->msg_log->messages_buffer, id)) {
        workspace->msg_log->messages_buffer = BUFFER_NULL;
    }
    job_cancel_buffer(workspace, id);
    filter_cancel_buffer(workspace, id);
    lsp_detach_buffer(workspace->lsp, id.raw);
    jumps_forget(session_jumps(workspace->session), id.raw);
    session_free_slot(workspace->session, id);
}

/**
 * lazily allocate a byte buffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success status STATUS_OK, or an out-of-memory error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * resolve a target file path to its canonical path, falling back to the raw input path.
 *
 * @param allocator allocator used for temporary and destination buffers.
 * @param scratch scratch arena for filesystem resolution.
 * @param path file path to resolve.
 * @param out_path non-null byte buffer handle receiving the resolved path.
 * @return success status STATUS_OK, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus ws_resolve_path(
    Allocator allocator,
    Arena* scratch,
    ByteSlice path,
    ByteBuffer** out_path
) {
    ByteBuffer* resolved = nullptr;
    ExecStatus status = byte_buffer_create(allocator, 0, &resolved);
    if (status == STATUS_OK) {
        status = fs_resolve_path(scratch, path, resolved);
    }
    if (status == STATUS_ERR_OOM) {
        byte_buffer_destroy(resolved);
        return status;
    }
    ByteSlice source = path;
    if (status == STATUS_OK) {
        source = byte_buffer_slice(resolved);
    }
    status = ensure_buf(out_path, allocator);
    if (status == STATUS_OK) {
        byte_buffer_clear(*out_path);
        status = byte_buffer_append(*out_path, source);
    }
    byte_buffer_destroy(resolved);
    return status;
}

/**
 * report whether a buffer survived an event, whose hooks may close it and reuse its identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id buffer identifier to inspect.
 * @param identity slot identity recorded before the event.
 * @return true when id is live and still has that identity.
 */
[[nodiscard]] bool ws_buffer_is(const Workspace* workspace, BufferId id, u64 identity) {
    assert(workspace != nullptr);
    return session_buffer_live(workspace->session, id.raw)
           && ws_slot_ref(workspace, id)->identity == identity;
}

/**
 * report an opened buffer on the workspace bus.
 *
 * @param workspace non-null workspace handle, whose state must be settled.
 * @param id live buffer identifier.
 * @param path resolved file path that outlives the event, or empty.
 * @return success status STATUS_OK, or STATUS_ERR_NOT_FOUND when a hook closed the buffer.
 */
[[nodiscard]] ExecStatus ws_emit_opened(Workspace* workspace, BufferId id, ByteSlice path) {
    assert(workspace != nullptr);
    const u64 identity = ws_slot_ref(workspace, id)->identity;
    WsEvent opened = {
        .kind = WS_EVT_BUF_OPENED,
        .buffer = id,
        .view = VIEW_NULL,
        .path = path,
    };
    ws_bus_emit(workspace->bus, &opened);
    if (!ws_buffer_is(workspace, id, identity)) {
        return STATUS_ERR_NOT_FOUND;
    }
    return STATUS_OK;
}

/**
 * create a new unnamed empty scratch buffer without reporting it on the workspace bus.
 *
 * @param workspace non-null workspace handle.
 * @param out_id non-null output receiving the new buffer identifier.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_make_scratch(Workspace* workspace, BufferId* out_id) {
    assert(workspace != nullptr);
    assert(out_id != nullptr);
    BufferId id = BUFFER_NULL;
    TRY(session_alloc_slot(workspace->session, &id));
    BufferSlot* slot = ws_slot_mut(workspace, id);
    ExecStatus status = buffer_create_empty(workspace->allocator, &slot->buf);
    if (status != STATUS_OK) {
        session_free_slot(workspace->session, id);
        return status;
    }
    status = session_attach_obs(slot, workspace->grammars);
    if (status != STATUS_OK) {
        ws_slot_destroy(workspace, id);
        return status;
    }
    if (workspace->options.undo_limit < UNDO_LIMIT_UNLIMITED) {
        status = buffer_cap_undo(slot->buf, workspace->options.undo_limit);
        if (status != STATUS_OK) {
            ws_slot_destroy(workspace, id);
            return status;
        }
    }
    *out_id = id;
    ws_sync_tabline(workspace);
    return STATUS_OK;
}

/**
 * create a new unnamed empty scratch buffer with attached observers.
 *
 * @param workspace non-null workspace handle.
 * @param out_id non-null output receiving the new buffer identifier.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_new_scratch(Workspace* workspace, BufferId* out_id) {
    TRY(ws_make_scratch(workspace, out_id));
    return ws_emit_opened(workspace, *out_id, slice_empty());
}

/**
 * return the count of live buffers in the workspace.
 *
 * @param workspace non-null workspace handle.
 * @return number of open buffers.
 */
u32 ws_buffer_count(const Workspace* workspace) {
    assert(workspace != nullptr);
    return session_buffer_count(workspace->session);
}

/**
 * walk live buffer identifiers in slot order.
 *
 * @param workspace non-null workspace handle.
 * @param after previous buffer identifier, or BUFFER_NULL for the first live buffer.
 * @return next live buffer identifier, or BUFFER_NULL at the end.
 */
BufferId ws_next_buffer(const Workspace* workspace, BufferId after) {
    assert(workspace != nullptr);
    return session_next_buffer(workspace->session, after);
}

/**
 * cycle forward or backward through live buffers, wrapping around ends.
 *
 * @param workspace non-null workspace handle.
 * @param from starting buffer identifier.
 * @param forward true to move forward, false to move backward.
 * @return next buffer identifier in cycle order.
 */
BufferId ws_buffer_cycle(const Workspace* workspace, BufferId from, bool forward) {
    assert(workspace != nullptr);
    return session_buffer_cycle(workspace->session, from, forward);
}

/**
 * find a live buffer matching a resolved real path.
 *
 * @param workspace non-null workspace handle.
 * @param real_path symlink-resolved absolute path to match.
 * @return matching buffer identifier, or BUFFER_NULL when absent.
 */
BufferId ws_find_path(const Workspace* workspace, ByteSlice real_path) {
    assert(workspace != nullptr);
    return session_find_path(workspace->session, real_path);
}

/**
 * report whether a buffer has unsaved edits or format changes.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return true when the buffer is dirty.
 */
bool ws_buffer_dirty(const Workspace* workspace, BufferId id) {
    assert(workspace != nullptr);
    return session_buffer_dirty(workspace->session, id);
}

/**
 * report whether the focused view's buffer is dirty.
 *
 * @param workspace non-null workspace handle.
 * @return true when the focused buffer is dirty.
 */
bool ws_focused_dirty(const Workspace* workspace) {
    return ws_buffer_dirty(workspace, ws_focused_view_const(workspace)->buffer);
}

/**
 * check that the focused buffer and its file hold the same text, or say why they do not.
 *
 * tools that report line numbers of the saved file need this before those numbers are used here.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena for the path lookup, must not be null.
 * @return true when nothing is unsaved and the file is unchanged on disk.
 */
bool ws_focus_saved(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr && scratch != nullptr);
    if (ws_focused_dirty(workspace)) {
        ws_set_error(workspace, "unsaved changes: save the file first");
        return false;
    }
    Buffer* buffer = ws_slot_mut(workspace, ws_focused_view(workspace)->buffer)->buf;
    const ExecStatus status = buffer_check_disk(buffer, scratch, buffer_file_path(buffer));
    if (status == STATUS_ERR_CONFLICT) {
        ws_set_error(workspace, "file changed on disk: reload or save it first");
    } else if (status != STATUS_OK) {
        ws_set_error(workspace, "cannot check the file on disk");
    }
    return status == STATUS_OK;
}

/**
 * count how many live buffers are currently dirty.
 *
 * @param workspace non-null workspace handle.
 * @return total number of dirty buffers.
 */
u32 ws_dirty_count(const Workspace* workspace) {
    u32 dirty = 0;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        if (ws_buffer_dirty(workspace, id)) {
            dirty += 1U;
        }
    }
    return dirty;
}

/**
 * publish an informational hint when a known catalog grammar is missing for path.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot opened from path.
 * @param path file path used for catalog matching.
 */
static void hint_missing_grammar(Workspace* workspace, const BufferSlot* slot, ByteSlice path) {
    if (!grammar_supported() || grammar_parse_is_active(slot->gparse)) {
        return;
    }
    if (syntax_cache_kind(slot->syntax) != LEXER_PLAIN) {
        return;
    }
    u8 head[GRAMMAR_SHEBANG_LINE_MAX];
    ByteSlice line = ws_first_line(slot->buf, head);
    GrammarId explicit = grammar_detect_explicit(workspace->grammars, path, line);
    if (!grammar_id_is_null(explicit)) {
        return;
    }
    const BuiltinLanguage* language = language_defaults_detect(path, line);
    const GrammarSpec* spec = nullptr;
    if (language != nullptr && language->grammar != nullptr) {
        spec = grammar_catalog_find(slice_from_cstr(language->grammar));
    } else if (language == nullptr) {
        spec = grammar_catalog_match(path, line);
    }
    if (spec == nullptr) {
        return;
    }
    ByteSlice name = slice_from_cstr(spec->name);
    GrammarId grammar = grammar_find(workspace->grammars, name);
    if (!grammar_id_is_null(grammar) && grammar_lang_is_loaded(workspace->grammars, grammar)) {
        return;
    }
    GrammarId declared = grammar_detect_declared(workspace->grammars, path, line);
    if (!grammar_id_is_null(declared) && grammar_lang_is_loaded(workspace->grammars, declared)) {
        return;
    }
    MsgBuf text = { 0 };
    msgbuf_append(&text, SLICE_LIT("no grammar for "));
    msgbuf_append(&text, name);
    msgbuf_append(&text, SLICE_LIT("; run :grammar-install "));
    msgbuf_append(&text, name);
    msgbuf_publish(workspace, &text);
}

/**
 * populate a freshly allocated buffer slot from disk, attach observers, and sync LSP.
 *
 * @param workspace non-null workspace handle.
 * @param scratch scratch arena for filesystem path resolution.
 * @param path non-empty file path slice.
 * @param real destination pointer owning the resolved path buffer, consumed on success.
 * @param out_id non-null output receiving the new buffer identifier.
 * @return success status STATUS_OK, or an error status on failure.
 */
static ExecStatus load_new_file(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice path,
    ByteBuffer** real,
    BufferId* out_id
) {
    BufferId id = BUFFER_NULL;
    TRY(session_alloc_slot(workspace->session, &id));
    BufferSlot* slot = ws_slot_mut(workspace, id);
    ExecStatus status =
        buffer_open_file(workspace->allocator, scratch, path, WS_MMAP_THRESHOLD, &slot->buf);
    if (status != STATUS_OK) {
        session_free_slot(workspace->session, id);
        return status;
    }
    status = session_attach_obs(slot, workspace->grammars);
    if (status == STATUS_OK && workspace->options.undo_limit < UNDO_LIMIT_UNLIMITED) {
        status = buffer_cap_undo(slot->buf, workspace->options.undo_limit);
    }
    if (status != STATUS_OK) {
        ws_slot_destroy(workspace, id);
        return status;
    }
    byte_buffer_destroy(slot->real_path);
    slot->real_path = *real;
    *real = nullptr;
    status = ws_detect_syntax(workspace, slot, path);
    if (status == STATUS_OK) {
        status = lsp_sync_buffer(workspace->lsp, id.raw);
    }
    if (status != STATUS_OK) {
        ws_slot_destroy(workspace, id);
        return status;
    }
    *out_id = id;
    return STATUS_OK;
}

/**
 * open a file into a buffer, reusing an existing buffer with the same real path.
 *
 * attaches buffer observers for syntax caching and grammar parsing after creation.
 *
 * @param workspace non-null workspace handle.
 * @param scratch scratch arena for filesystem path resolution.
 * @param path non-empty file path slice.
 * @param out_id non-null output receiving the opened or reused buffer identifier.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_open_file(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice path,
    BufferId* out_id
) {
    assert(workspace != nullptr);
    assert(out_id != nullptr);
    if (path.len == 0) {
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* real = nullptr;
    ExecStatus status = ws_resolve_path(workspace->allocator, scratch, path, &real);
    if (status != STATUS_OK) {
        byte_buffer_destroy(real);
        return status;
    }
    BufferId found = ws_find_path(workspace, byte_buffer_slice(real));
    if (!buffer_id_is_null(found)) {
        byte_buffer_destroy(real);
        *out_id = found;
        return STATUS_OK;
    }
    ByteSlice event_path = slice_empty();
    status = arena_copy_slice(scratch, byte_buffer_slice(real), &event_path);
    if (status != STATUS_OK) {
        byte_buffer_destroy(real);
        return status;
    }
    BufferId id = BUFFER_NULL;
    status = load_new_file(workspace, scratch, path, &real, &id);
    byte_buffer_destroy(real);
    if (status != STATUS_OK) {
        return status;
    }
    hint_missing_grammar(workspace, ws_slot_ref(workspace, id), path);
    *out_id = id;
    ws_sync_tabline(workspace);
    return ws_emit_opened(workspace, id, event_path);
}

/**
 * save a buffer to disk, optionally renaming it to override_path.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param scratch scratch arena for filesystem path resolution.
 * @param override_path non-empty destination path to rename on save, or empty to save in place.
 * @param force true to overwrite despite external disk conflicts.
 * @return success status STATUS_OK, STATUS_ERR_CONFLICT on disk conflict without force, or an
 * error.
 */
[[nodiscard]] ExecStatus ws_save_buffer(
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    ByteSlice override_path,
    bool force
) {
    assert(workspace != nullptr);
    BufferSlot* slot = ws_slot_mut(workspace, id);
    bool was_dirty = ws_buffer_dirty(workspace, id);
    u64 identity = slot->identity;
    ByteSlice path = buffer_file_path(slot->buf);
    if (override_path.len > 0) {
        path = override_path;
    }
    ByteSlice event_path = slice_empty();
    TRY(arena_copy_slice(scratch, path, &event_path));
    TRY(buffer_save(slot->buf, scratch, override_path, force));
    WsEvent saved = {
        .kind = WS_EVT_BUF_SAVED,
        .buffer = id,
        .view = VIEW_NULL,
        .path = event_path,
    };
    ws_bus_emit(workspace->bus, &saved);
    if (!ws_buffer_is(workspace, id, identity)) {
        return STATUS_OK;
    }
    if (was_dirty && !ws_buffer_dirty(workspace, id)) {
        WsEvent dirty_evt = {
            .kind = WS_EVT_DIRTY_CHANGED,
            .buffer = id,
            .view = VIEW_NULL,
            .path = event_path,
        };
        ws_bus_emit(workspace->bus, &dirty_evt);
        if (!ws_buffer_is(workspace, id, identity)) {
            return STATUS_OK;
        }
    }
    slot = ws_slot_mut(workspace, id);
    bool first_save = byte_buffer_length(slot->real_path) == 0U;
    if (override_path.len == 0 && !first_save) {
        lsp_on_saved(workspace->lsp, id.raw);
        return STATUS_OK;
    }
    lsp_detach_buffer(workspace->lsp, id.raw);
    if (!slot->syntax_overridden) {
        TRY(ws_detect_syntax(workspace, slot, event_path));
    }
    TRY(ws_resolve_path(workspace->allocator, scratch, event_path, &slot->real_path));
    return lsp_sync_buffer(workspace->lsp, id.raw);
}

/**
 * open a fresh replacement buffer handle from disk for reload.
 *
 * @param workspace non-null workspace handle.
 * @param scratch scratch arena for filesystem path resolution.
 * @param path file path copy residing in scratch.
 * @param out_buf non-null output receiving the reloaded buffer handle.
 * @param out_real non-null output receiving the resolved real path.
 * @return success status STATUS_OK, or a file or allocation error.
 */
static ExecStatus open_reload_buf(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice path,
    Buffer** out_buf,
    ByteBuffer** out_real
) {
    Buffer* next = nullptr;
    TRY(buffer_open_file(workspace->allocator, scratch, path, WS_MMAP_THRESHOLD, &next));
    if (workspace->options.undo_limit < UNDO_LIMIT_UNLIMITED) {
        ExecStatus status = buffer_cap_undo(next, workspace->options.undo_limit);
        if (status != STATUS_OK) {
            buffer_destroy(next);
            return status;
        }
    }
    ExecStatus status = ws_resolve_path(workspace->allocator, scratch, path, out_real);
    if (status != STATUS_OK) {
        byte_buffer_destroy(*out_real);
        *out_real = nullptr;
        buffer_destroy(next);
        return status;
    }
    *out_buf = next;
    return STATUS_OK;
}

/**
 * release an unattached replacement buffer and its parser state.
 *
 * @param replacement replacement slot whose resources are owned by the caller.
 */
static void reload_discard(BufferSlot* replacement) {
    session_detach_obs(replacement);
    syntax_cache_destroy(replacement->syntax);
    grammar_parse_destroy(replacement->gparse);
    byte_buffer_destroy(replacement->real_path);
    buffer_destroy(replacement->buf);
    *replacement = (BufferSlot){ 0 };
}

/**
 * prepare replacement contents, language state, and observers before publication.
 *
 * @param workspace active workspace.
 * @param identity stable identity copied from the live buffer.
 * @param scratch scratch arena for disk path resolution.
 * @param path file path to reopen.
 * @param replacement receives owned resources on success.
 * @return success or an error while the live buffer remains untouched.
 */
[[nodiscard]] static ExecStatus reload_prepare(
    Workspace* workspace,
    u64 identity,
    Arena* scratch,
    ByteSlice path,
    BufferSlot* replacement
) {
    *replacement = (BufferSlot){ .identity = identity };
    ExecStatus status =
        open_reload_buf(workspace, scratch, path, &replacement->buf, &replacement->real_path);
    if (status == STATUS_OK) {
        status = syntax_cache_create(workspace->allocator, LEXER_PLAIN, &replacement->syntax);
    }
    if (status == STATUS_OK) {
        status = grammar_parse_create(workspace->allocator, &replacement->gparse);
    }
    if (status == STATUS_OK) {
        status = ws_detect_syntax(workspace, replacement, path);
    }
    if (status == STATUS_OK) {
        status = session_attach_obs(replacement, workspace->grammars);
    }
    if (status != STATUS_OK) {
        reload_discard(replacement);
    }
    return status;
}

/**
 * publish prepared resources into the live slot and destroy its old state.
 *
 * @param slot live buffer slot receiving the prepared state.
 * @param replacement prepared resources transferred into the live slot.
 */
static void reload_publish(BufferSlot* slot, BufferSlot* replacement) {
    session_detach_obs(slot);
    buffer_destroy(slot->buf);
    byte_buffer_destroy(slot->real_path);
    syntax_cache_destroy(slot->syntax);
    grammar_parse_destroy(slot->gparse);
    slot->buf = replacement->buf;
    slot->real_path = replacement->real_path;
    slot->syntax = replacement->syntax;
    slot->gparse = replacement->gparse;
    slot->syntax_obs = replacement->syntax_obs;
    slot->grammar_obs = replacement->grammar_obs;
    slot->syntax_attached = replacement->syntax_attached;
    slot->grammar_attached = replacement->grammar_attached;
    ws_set_buffer_language(
        slot, slice_from_parts(replacement->language_name, replacement->language_name_len)
    );
    slot->indent = replacement->indent;
    slot->pairs = replacement->pairs;
    replacement->buf = nullptr;
    replacement->real_path = nullptr;
    replacement->syntax = nullptr;
    replacement->gparse = nullptr;
    replacement->syntax_attached = false;
    replacement->grammar_attached = false;
}

/**
 * reload a buffer's contents from disk and reattach observers to the new buffer handle.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param scratch scratch arena for filesystem path resolution.
 * @param force true to reload even when the buffer has unsaved changes.
 * @return success status STATUS_OK, STATUS_ERR_BUSY when dirty without force, or an error status.
 */
[[nodiscard]] ExecStatus ws_reload_buffer(
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    bool force
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    BufferSlot* slot = ws_slot_mut(workspace, id);
    assert(!slot->group_open);
    if (buffer_file_path(slot->buf).len == 0) {
        return STATUS_ERR_INVALID;
    }
    if (!force && ws_buffer_dirty(workspace, id)) {
        return STATUS_ERR_BUSY;
    }
    bool was_dirty = ws_buffer_dirty(workspace, id);
    ByteSlice path_copy = slice_empty();
    TRY(arena_copy_slice(scratch, buffer_file_path(slot->buf), &path_copy));
    BufferSlot replacement = { 0 };
    TRY(reload_prepare(workspace, slot->identity, scratch, path_copy, &replacement));
    ByteSlice event_path = slice_empty();
    ExecStatus status =
        arena_copy_slice(scratch, byte_buffer_slice(replacement.real_path), &event_path);
    if (status == STATUS_OK) {
        status = session_refresh_identity(workspace->session, id);
    }
    if (status != STATUS_OK) {
        reload_discard(&replacement);
        return status;
    }
    job_cancel_buffer(workspace, id);
    filter_cancel_buffer(workspace, id);
    lsp_detach_buffer(workspace->lsp, id.raw);
    reload_publish(slot, &replacement);
    slot->syntax_overridden = false;
    picker_preview_clear(workspace->picker.preview);
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        if (buffer_id_eq(ws_view_const(workspace, view_id)->buffer, id)) {
            TRY(ws_rebind_view(workspace, view_id, id));
        }
    }
    const u64 identity = slot->identity;
    status = lsp_sync_buffer(workspace->lsp, id.raw);
    WsEvent event = {
        .kind = WS_EVT_BUF_RELOADED,
        .buffer = id,
        .view = VIEW_NULL,
        .path = event_path,
    };
    ws_bus_emit(workspace->bus, &event);
    const bool gone_or_dirty =
        !ws_buffer_is(workspace, id, identity) || ws_buffer_dirty(workspace, id);
    if (was_dirty && !gone_or_dirty) {
        event.kind = WS_EVT_DIRTY_CHANGED;
        ws_bus_emit(workspace->bus, &event);
    }
    if (buffer_id_eq(ws_focused_view_const(workspace)->buffer, id)) {
        ws_emit_focus(workspace);
    }
    return status;
}
