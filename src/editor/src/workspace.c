/*
 * author: Walter Linhares
 * created: 2026-10-24
 * modified: 2026-12-28
 */
#include "workspace_internal.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "config/langconf.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/scheduler.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/complete.h"
#include "editor/filter.h"
#include "editor/gitsigns.h"
#include "editor/grammar_install.h"
#include "editor/job.h"
#include "editor/keymap.h"
#include "editor/lsp_bridge.h"
#include "editor/msgbuf.h"
#include "editor/picker.h"
#include "editor/registers.h"
#include "editor/tree.h"
#include "editor/words.h"
#include "grammar/catalog.h"
#include "lsp/host.h"
#include "selection/geometry.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "term/layout.h"
#include "text/width.h"
#include "ui/theme.h"

#include <assert.h>

constexpr u64 WS_MMAP_THRESHOLD = 256ULL * 1024ULL;
constexpr u32 WS_INITIAL_POOL_CAP = 8;

/*
 * observer lifetime invariant:
 * every BufferSlot attaches syntax_obs and grammar_obs to slot->buf immediately
 * after slot->buf is created, opened, or swapped during reload. slot_detach_obs
 * always runs before slot->buf, slot->syntax, or slot->gparse is destroyed so
 * no BufferObserver ever retains a dangling context or bound_buffer pointer.
 */

/**
 * detach and unbind any attached syntax and grammar observers from a buffer slot.
 *
 * @param slot non-null buffer slot whose observers should be detached.
 */
static void slot_detach_obs(BufferSlot* slot) {
    assert(slot != nullptr);
    if (slot->syntax_attached) {
        if (slot->buf != nullptr) {
            buffer_detach_observer(slot->buf, slot->syntax_obs);
        }
        if (slot->syntax != nullptr) {
            syntax_cache_bind_buffer(slot->syntax, nullptr);
        }
        slot->syntax_obs = (BufferObserver){ 0 };
        slot->syntax_attached = false;
    }
    if (slot->grammar_attached) {
        if (slot->buf != nullptr) {
            buffer_detach_observer(slot->buf, slot->grammar_obs);
        }
        if (slot->gparse != nullptr) {
            grammar_parse_bind(slot->gparse, nullptr, nullptr);
        }
        slot->grammar_obs = (BufferObserver){ 0 };
        slot->grammar_attached = false;
    }
}

/**
 * bind and attach syntax cache and grammar parse observers onto slot->buf.
 *
 * rolls back both registrations and clears bindings on error.
 *
 * @param workspace non-null workspace owning the grammar registry.
 * @param slot non-null buffer slot with valid buf, syntax, and gparse handles.
 * @return success status STATUS_OK, or an observer registration error.
 */
[[nodiscard]] static ExecStatus slot_attach_obs(Workspace* workspace, BufferSlot* slot) {
    assert(workspace != nullptr);
    assert(slot != nullptr);
    assert(slot->buf != nullptr);
    assert(slot->syntax != nullptr);
    assert(slot->gparse != nullptr);
    assert(!slot->syntax_attached);
    assert(!slot->grammar_attached);

    BufferObserver syntax_obs = syntax_cache_as_observer(slot->syntax, slot->buf);
    ExecStatus status = buffer_attach_observer(slot->buf, syntax_obs);
    if (status != STATUS_OK) {
        syntax_cache_bind_buffer(slot->syntax, nullptr);
        return status;
    }
    slot->syntax_obs = syntax_obs;
    slot->syntax_attached = true;

    grammar_parse_bind(slot->gparse, workspace->grammars, slot->buf);
    BufferObserver grammar_obs = grammar_parse_as_observer(slot->gparse);
    status = buffer_attach_observer(slot->buf, grammar_obs);
    if (status != STATUS_OK) {
        slot_detach_obs(slot);
        return status;
    }
    slot->grammar_obs = grammar_obs;
    slot->grammar_attached = true;
    return STATUS_OK;
}

/**
 * look up a mutable buffer slot by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return pointer to the buffer slot, valid until pool mutation.
 */
BufferSlot* ws_buffer(Workspace* workspace, BufferId id) {
    assert(workspace != nullptr);
    return ws_slot_mut(workspace, id);
}

/**
 * look up an immutable buffer slot by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return read-only pointer to the buffer slot, valid until pool mutation.
 */
const BufferSlot* ws_buffer_const(const Workspace* workspace, BufferId id) {
    assert(workspace != nullptr);
    return ws_slot_ref(workspace, id);
}

/**
 * look up a mutable view by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live view identifier.
 * @return pointer to the view, valid until pool mutation.
 */
View* ws_view(Workspace* workspace, ViewId id) {
    assert(workspace != nullptr);
    return slab_get(workspace->views, id.raw);
}

/**
 * look up an immutable view by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live view identifier.
 * @return read-only pointer to the view, valid until pool mutation.
 */
const View* ws_view_const(const Workspace* workspace, ViewId id) {
    assert(workspace != nullptr);
    return slab_get_const(workspace->views, id.raw);
}

/**
 * return the currently focused mutable view.
 *
 * @param workspace non-null workspace handle.
 * @return pointer to the focused view.
 */
View* ws_focused_view(Workspace* workspace) {
    return ws_view(workspace, workspace->focus);
}

/**
 * return the currently focused immutable view.
 *
 * @param workspace non-null workspace handle.
 * @return read-only pointer to the focused view.
 */
const View* ws_focused_view_const(const Workspace* workspace) {
    return ws_view_const(workspace, workspace->focus);
}

/**
 * return the buffer slot displayed by the currently focused view.
 *
 * @param workspace non-null workspace handle.
 * @return pointer to the focused buffer slot.
 */
BufferSlot* ws_focused_buffer(Workspace* workspace) {
    return ws_slot_mut(workspace, ws_focused_view(workspace)->buffer);
}

/**
 * return the immutable buffer slot displayed by the currently focused view.
 *
 * @param workspace non-null workspace handle.
 * @return read-only pointer to the focused buffer slot.
 */
const BufferSlot* ws_focused_buffer_const(const Workspace* workspace) {
    return ws_slot_ref(workspace, ws_focused_view_const(workspace)->buffer);
}

/**
 * append a status or error message into the bounded workspace message ring buffer.
 *
 * @param workspace non-null workspace handle.
 * @param text message bytes to record.
 * @param is_error true when the entry represents an error message.
 */
static void record_message(Workspace* workspace, ByteSlice text, bool is_error) {
    if (text.len == 0) {
        return;
    }
    u64 copy_len = min_u64(text.len, static_cast(u64, EDITOR_MESSAGE_CAP));
    u32 slot =
        (workspace->msg_history_head + workspace->msg_history_count) % EDITOR_MSG_HISTORY_CAP;
    if (workspace->msg_history_count < EDITOR_MSG_HISTORY_CAP) {
        workspace->msg_history_count += 1U;
    } else {
        slot = workspace->msg_history_head;
        workspace->msg_history_head = (workspace->msg_history_head + 1U) % EDITOR_MSG_HISTORY_CAP;
    }
    MsgHistoryEntry* entry = &workspace->msg_history[slot];
    core_memcpy(entry->text, text.ptr, copy_len);
    entry->len = u16_from_u64(copy_len);
    entry->is_error = is_error;
}

/**
 * update the active status message and record it in history.
 *
 * @param workspace non-null workspace handle.
 * @param text message bytes to publish.
 * @param is_error true to mark the message with the error face.
 */
static void set_message_impl(Workspace* workspace, ByteSlice text, bool is_error) {
    assert(workspace != nullptr);
    u64 copy_len = min_u64(text.len, static_cast(u64, EDITOR_MESSAGE_CAP));
    if (copy_len > 0) {
        core_memcpy(workspace->message, text.ptr, copy_len);
    }
    workspace->message_len = u16_from_u64(copy_len);
    workspace->message_is_error = is_error;
    record_message(workspace, slice_from_parts(workspace->message, copy_len), is_error);
}

/**
 * publish a non-error status message from a byte slice.
 *
 * @param workspace non-null workspace handle.
 * @param text message bytes to copy and record in history.
 */
void ws_post_message(Workspace* workspace, ByteSlice text) {
    set_message_impl(workspace, text, false);
}

/**
 * publish an error status message from a zero-terminated string.
 *
 * @param workspace non-null workspace handle.
 * @param text zero-terminated error text.
 */
void ws_set_error(Workspace* workspace, const char* text) {
    ws_post_error(workspace, slice_from_cstr(text));
}

/**
 * publish an error status message from a byte slice.
 *
 * @param workspace non-null workspace handle.
 * @param text error message bytes to copy and record in history.
 */
void ws_post_error(Workspace* workspace, ByteSlice text) {
    set_message_impl(workspace, text, true);
}

/**
 * publish a non-error status message from a zero-terminated string.
 *
 * @param workspace non-null workspace handle.
 * @param text zero-terminated message text.
 */
void ws_set_message(Workspace* workspace, const char* text) {
    ws_post_message(workspace, slice_from_cstr(text));
}

/**
 * clear pending operator prefix, numeric count, and register selection state.
 *
 * @param workspace non-null workspace handle.
 */
void ws_reset_command(Workspace* workspace) {
    workspace->count = 0;
    workspace->reg = REG_DEFAULT;
    workspace->reg_char = 0;
    workspace->pending = PENDING_NONE;
    workspace->pending_len = 0;
}

/**
 * return the accumulated workspace output byte slice.
 *
 * @param workspace non-null workspace handle.
 * @return borrowed slice viewing current output bytes.
 */
ByteSlice ws_output(const Workspace* workspace) {
    return byte_buffer_slice(workspace->output);
}

/**
 * clear the accumulated workspace output buffer.
 *
 * @param workspace non-null workspace handle.
 */
void ws_clear_output(Workspace* workspace) {
    byte_buffer_clear(workspace->output);
}

/**
 * invalidate layout caches on every live view in the workspace.
 *
 * @param workspace non-null workspace handle.
 */
static void clear_view_caches(Workspace* workspace) {
    for (u32 slot = ws_pool_next(workspace->views, 0); slot != 0;
         slot = ws_pool_next(workspace->views, slot)) {
        View* view = slab_get(workspace->views, slot);
        layout_cache_invalidate_all(view->cache);
    }
}

/**
 * resize the terminal dimensions tracked by the workspace and relayout all views.
 *
 * @param workspace non-null workspace handle.
 * @param rows new terminal height in cells.
 * @param cols new terminal width in cells.
 */
void ws_resize(Workspace* workspace, u16 rows, u16 cols) {
    assert(workspace != nullptr);
    workspace->rows = rows;
    workspace->cols = cols;
    clear_view_caches(workspace);
    ws_relayout(workspace);
}

/**
 * reserve bottom terminal rows outside the split tree layout area.
 *
 * @param workspace non-null workspace handle.
 * @param reserved_rows number of bottom rows reserved for status or prompt UI.
 */
void ws_reserve_rows(Workspace* workspace, u16 reserved_rows) {
    assert(workspace != nullptr);
    workspace->reserved_rows = reserved_rows;
    clear_view_caches(workspace);
    ws_relayout(workspace);
}

/**
 * update the active character width mode across all views and invalidate layout caches.
 *
 * @param workspace non-null workspace handle.
 * @param mode character width calculation mode to apply.
 */
void ws_set_width(Workspace* workspace, WidthMode mode) {
    assert(workspace != nullptr);
    workspace->options.layout.width_mode = mode;
    for (u32 slot = ws_pool_next(workspace->views, 0); slot != 0;
         slot = ws_pool_next(workspace->views, slot)) {
        View* view = slab_get(workspace->views, slot);
        view->cfg.width_mode = mode;
        layout_cache_invalidate_all(view->cache);
    }
}

/**
 * override the width mode explicitly so later configuration reloads preserve it.
 *
 * @param workspace non-null workspace handle.
 * @param mode character width calculation mode to lock in.
 */
void ws_override_width(Workspace* workspace, WidthMode mode) {
    assert(workspace != nullptr);
    workspace->options.width_mode_overridden = true;
    ws_set_width(workspace, mode);
}

/**
 * compute the effective layout configuration for a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @return layout configuration incorporating per-language tab width overrides.
 */
LayoutConfig ws_buffer_layout(const Workspace* workspace, const BufferSlot* slot) {
    assert(workspace != nullptr);
    LayoutConfig layout = workspace->options.layout;
    if (slot->indent.set) {
        layout.tabstop = slot->indent.tab_width;
    }
    return layout;
}

/**
 * propagate updated per-buffer tabstop settings to all views showing slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot whose options changed.
 */
static void sync_view_cfgs(Workspace* workspace, const BufferSlot* slot) {
    u8 tabstop = ws_buffer_layout(workspace, slot).tabstop;
    for (u32 view_slot = ws_pool_next(workspace->views, 0); view_slot != 0;
         view_slot = ws_pool_next(workspace->views, view_slot)) {
        View* view = slab_get(workspace->views, view_slot);
        if (ws_slot_mut(workspace, view->buffer) == slot) {
            view->cfg.tabstop = tabstop;
            layout_cache_invalidate_all(view->cache);
        }
    }
}

/**
 * apply language configuration indentation and auto-pair rules onto a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null target buffer slot.
 */
static void apply_lang_opts(Workspace* workspace, BufferSlot* slot) {
    ByteSlice name = slice_empty();
    const LangEntry* entry = nullptr;
    if (ws_buffer_language(workspace, slot, &name)) {
        entry = langconf_find(workspace->langconf, name);
    }
    if (entry != nullptr) {
        slot->indent = langconf_entry_indent(entry);
        slot->pairs = langconf_entry_pairs(entry);
    } else {
        slot->indent = (LangIndent){ 0 };
        slot->pairs = (LangPairs){ 0 };
    }
    sync_view_cfgs(workspace, slot);
}

/**
 * refresh indentation and auto-pair options across all open buffers from language config.
 *
 * @param workspace non-null workspace handle.
 */
void ws_refresh_language(Workspace* workspace) {
    assert(workspace != nullptr);
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        apply_lang_opts(workspace, ws_slot_mut(workspace, id));
    }
}

/**
 * return whether a buffer slot expands tabs to spaces.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @return true when spaces should be inserted for indentation.
 */
bool ws_buffer_expandtab(const Workspace* workspace, const BufferSlot* slot) {
    assert(workspace != nullptr);
    if (slot->indent.set) {
        return slot->indent.expandtab;
    }
    return workspace->options.expandtab;
}

/**
 * return the effective indentation width in columns for a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @param tabstop fallback tabstop width when expandtab indentation is not overridden.
 * @return effective indentation width in columns.
 */
u32 ws_indent_width(const Workspace* workspace, const BufferSlot* slot, u32 tabstop) {
    assert(workspace != nullptr);
    static_cast(void, workspace);
    if (slot->indent.set && slot->indent.expandtab) {
        return slot->indent.unit_len;
    }
    return tabstop;
}

/**
 * configure highlighting on a buffer slot using a grammar identifier or built-in lexer.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null target buffer slot.
 * @param grammar grammar identifier to attach, or GRAMMAR_NULL for built-in lexing.
 * @param kind built-in lexer kind used when grammar is GRAMMAR_NULL.
 * @return success status STATUS_OK, or a grammar attach error.
 */
[[nodiscard]] ExecStatus ws_set_language(
    Workspace* workspace,
    BufferSlot* slot,
    GrammarId grammar,
    LexerKind kind
) {
    assert(workspace != nullptr);
    assert(slot != nullptr);
    if (grammar_id_is_null(grammar)) {
        if (grammar_parse_is_active(slot->gparse)) {
            TRY(grammar_parse_attach(slot->gparse, workspace->grammars, GRAMMAR_NULL));
            syntax_cache_reset(slot->syntax);
        }
        if (kind != syntax_cache_kind(slot->syntax)) {
            syntax_cache_set_kind(slot->syntax, kind);
        }
        apply_lang_opts(workspace, slot);
        return STATUS_OK;
    }
    if (!grammar_id_eq(grammar_parse_lang(slot->gparse), grammar)) {
        TRY(grammar_parse_attach(slot->gparse, workspace->grammars, grammar));
    }
    syntax_cache_set_kind(slot->syntax, LEXER_PLAIN);
    apply_lang_opts(workspace, slot);
    return STATUS_OK;
}

/**
 * read up to GRAMMAR_SHEBANG_LINE_MAX bytes from the first line of a buffer.
 *
 * @param buffer non-null buffer to inspect.
 * @param scratch caller-owned buffer of at least GRAMMAR_SHEBANG_LINE_MAX bytes.
 * @return slice covering the first line excluding LF.
 */
static ByteSlice first_line(const Buffer* buffer, u8* scratch) {
    u64 read_len = min_u64(buffer_total_bytes(buffer), GRAMMAR_SHEBANG_LINE_MAX);
    u64 end = 0;
    if (read_len > 0 && buffer_read(buffer, 0, read_len, scratch) == STATUS_OK) {
        while (end < read_len && scratch[end] != '\n') {
            end += 1U;
        }
    }
    return slice_from_parts(scratch, end);
}

/**
 * resolve the configuration language name for a buffer slot when known.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot to inspect.
 * @param out_name non-null output receiving the borrowed language name slice.
 * @return true when a language name is resolved, false for plain text.
 */
bool ws_buffer_language(const Workspace* workspace, const BufferSlot* slot, ByteSlice* out_name) {
    assert(workspace != nullptr);
    if (grammar_parse_is_active(slot->gparse)) {
        *out_name = grammar_lang_name(workspace->grammars, grammar_parse_lang(slot->gparse));
        return true;
    }
    if (!slot->syntax_overridden && buffer_file_path(slot->buf).len > 0) {
        u8 head[GRAMMAR_SHEBANG_LINE_MAX];
        ByteSlice line = first_line(slot->buf, head);
        GrammarId id =
            grammar_detect_declared(workspace->grammars, buffer_file_path(slot->buf), line);
        if (!grammar_id_is_null(id)) {
            *out_name = grammar_lang_name(workspace->grammars, id);
            return true;
        }
    }
    if (syntax_cache_kind(slot->syntax) != LEXER_PLAIN) {
        *out_name = lexer_name(syntax_cache_kind(slot->syntax));
        return true;
    }
    return false;
}

/**
 * detect and apply either a loaded user grammar or built-in lexer for a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null target buffer slot.
 * @param path file path used for detection rules.
 * @return success status STATUS_OK, or a language attach error.
 */
static ExecStatus detect_syntax(Workspace* workspace, BufferSlot* slot, ByteSlice path) {
    u8 head[GRAMMAR_SHEBANG_LINE_MAX];
    ByteSlice line = first_line(slot->buf, head);
    GrammarId grammar = grammar_detect(workspace->grammars, path, line);
    LexerKind kind = LEXER_PLAIN;
    if (grammar_id_is_null(grammar)) {
        kind = syntax_detect(slot->buf, path);
    }
    return ws_set_language(workspace, slot, grammar, kind);
}

/**
 * clear a stale missing-grammar hint once the focused buffer gains an active grammar.
 *
 * @param workspace non-null workspace handle.
 */
static void clear_grammar_hint(Workspace* workspace) {
    if (workspace->message_len == 0 || view_id_is_null(workspace->focus)) {
        return;
    }
    ByteSlice message = slice_from_parts(workspace->message, workspace->message_len);
    if (!slice_starts_with(message, SLICE_LIT("no grammar for "))) {
        return;
    }
    if (grammar_parse_is_active(ws_focused_buffer_const(workspace)->gparse)) {
        workspace->message_len = 0;
        workspace->message_is_error = false;
    }
}

/**
 * re-run language detection on every buffer without an explicit syntax override.
 *
 * @param workspace non-null workspace handle.
 * @return success status STATUS_OK, or a grammar or LSP sync error.
 */
[[nodiscard]] ExecStatus ws_redetect_syntax(Workspace* workspace) {
    assert(workspace != nullptr);
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        BufferSlot* slot = ws_slot_mut(workspace, id);
        if (slot->syntax_overridden) {
            continue;
        }
        TRY(detect_syntax(workspace, slot, buffer_file_path(slot->buf)));
        TRY(lsp_sync_buffer(workspace->lsp, id.raw));
    }
    clear_grammar_hint(workspace);
    return STATUS_OK;
}

/**
 * allocate a buffer slot and initialize its syntax cache, grammar parse state, and metadata.
 *
 * @param workspace non-null workspace handle.
 * @param out_id non-null output receiving the allocated buffer identifier.
 * @return success status STATUS_OK, or an allocation error.
 */
static ExecStatus slot_alloc(Workspace* workspace, BufferId* out_id) {
    u32 slot_idx = 0;
    TRY(slab_alloc(workspace->buffers, &slot_idx));
    BufferSlot* slot = ws_slot_mut(workspace, (BufferId){ .raw = slot_idx });
    ExecStatus status = syntax_cache_create(workspace->allocator, LEXER_PLAIN, &slot->syntax);
    if (status != STATUS_OK) {
        slab_free(workspace->buffers, slot_idx);
        return status;
    }
    status = grammar_parse_create(workspace->allocator, &slot->gparse);
    if (status != STATUS_OK) {
        syntax_cache_destroy(slot->syntax);
        slot->syntax = nullptr;
        slab_free(workspace->buffers, slot_idx);
        return status;
    }
    status = lsp_doc_create(workspace->allocator, &slot->lsp);
    if (status != STATUS_OK) {
        grammar_parse_destroy(slot->gparse);
        slot->gparse = nullptr;
        syntax_cache_destroy(slot->syntax);
        slot->syntax = nullptr;
        slab_free(workspace->buffers, slot_idx);
        return status;
    }
    slot->real_path = nullptr;
    words_init(&slot->words, workspace->allocator);
    gsign_slot_init(&slot->signs);
    *out_id = (BufferId){ .raw = slot_idx };
    return STATUS_OK;
}

/**
 * release all fields of a buffer slot in safe observer-first teardown order.
 *
 * @param slot non-null buffer slot to clear.
 */
static void slot_clear_fields(BufferSlot* slot) {
    slot_detach_obs(slot);
    buffer_destroy(slot->buf);
    slot->buf = nullptr;
    byte_buffer_destroy(slot->real_path);
    slot->real_path = nullptr;
    syntax_cache_destroy(slot->syntax);
    slot->syntax = nullptr;
    grammar_parse_destroy(slot->gparse);
    slot->gparse = nullptr;
    lsp_doc_destroy(slot->lsp);
    slot->lsp = nullptr;
    words_destroy(&slot->words);
    gsign_slot_destroy(&slot->signs);
}

/**
 * release a buffer slot whose Buffer creation failed before completion.
 *
 * @param workspace non-null workspace handle.
 * @param id buffer identifier to release.
 */
static void slot_release_raw(Workspace* workspace, BufferId id) {
    slot_clear_fields(ws_slot_mut(workspace, id));
    slab_free(workspace->buffers, id.raw);
}

/**
 * cancel buffer-scoped background tasks, detach observers, and destroy a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier to destroy.
 */
static void slot_destroy(Workspace* workspace, BufferId id) {
    if (buffer_id_eq(workspace->messages_buffer, id)) {
        workspace->messages_buffer = BUFFER_NULL;
    }
    job_cancel_buffer(workspace, id);
    filter_cancel_buffer(workspace, id);
    gsigns_cancel_buffer(workspace, id.raw);
    lsp_detach_buffer(workspace->lsp, id.raw);
    comp_close_popups(workspace);
    jumps_forget(&workspace->jumps, id.raw);
    slot_clear_fields(ws_slot_mut(workspace, id));
    slab_free(workspace->buffers, id.raw);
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
static ExecStatus resolve_path(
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
    ByteSlice src = path;
    if (status == STATUS_OK) {
        src = byte_buffer_slice(resolved);
    }
    status = ensure_buf(out_path, allocator);
    if (status == STATUS_OK) {
        byte_buffer_clear(*out_path);
        status = byte_buffer_append(*out_path, src);
    }
    byte_buffer_destroy(resolved);
    return status;
}

/**
 * create a new unnamed empty scratch buffer with attached observers.
 *
 * @param workspace non-null workspace handle.
 * @param out_id non-null output receiving the new buffer identifier.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_new_scratch(Workspace* workspace, BufferId* out_id) {
    assert(workspace != nullptr);
    assert(out_id != nullptr);
    BufferId id = BUFFER_NULL;
    TRY(slot_alloc(workspace, &id));
    BufferSlot* slot = ws_slot_mut(workspace, id);
    ExecStatus status = buffer_create_empty(workspace->allocator, &slot->buf);
    if (status != STATUS_OK) {
        slot_release_raw(workspace, id);
        return status;
    }
    status = slot_attach_obs(workspace, slot);
    if (status != STATUS_OK) {
        slot_destroy(workspace, id);
        return status;
    }
    if (workspace->options.undo_limit < UNDO_LIMIT_UNLIMITED) {
        status = buffer_cap_undo(slot->buf, workspace->options.undo_limit);
        if (status != STATUS_OK) {
            slot_destroy(workspace, id);
            return status;
        }
    }
    *out_id = id;
    ws_sync_tabline(workspace);
    return STATUS_OK;
}

/**
 * return the count of live buffers in the workspace.
 *
 * @param workspace non-null workspace handle.
 * @return number of open buffers.
 */
u32 ws_buffer_count(const Workspace* workspace) {
    assert(workspace != nullptr);
    return slab_live_count(workspace->buffers);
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
    return (BufferId){ .raw = ws_pool_next(workspace->buffers, after.raw) };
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
    u32 next = 0;
    if (forward) {
        next = ws_pool_next(workspace->buffers, from.raw);
    } else {
        next = ws_pool_prev(workspace->buffers, from.raw);
    }
    if (next == 0) {
        if (forward) {
            next = ws_pool_next(workspace->buffers, 0);
        } else {
            next = ws_pool_last(workspace->buffers);
        }
    }
    return (BufferId){ .raw = next };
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
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        ByteSlice have = byte_buffer_slice(ws_slot_ref(workspace, id)->real_path);
        if (have.len > 0 && slice_eq(have, real_path)) {
            return id;
        }
    }
    return BUFFER_NULL;
}

/**
 * report whether a buffer has unsaved edits or format changes.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return true when the buffer is dirty.
 */
bool ws_buffer_dirty(const Workspace* workspace, BufferId id) {
    const BufferSlot* slot = ws_slot_ref(workspace, id);
    if (slot->group_open && change_set_count(buffer_open_changes(slot->buf)) > 0) {
        return true;
    }
    if (buffer_format_dirty(slot->buf)) {
        return true;
    }
    UndoId current = undo_tree_current(buffer_undo_tree(slot->buf));
    return !undo_id_eq(current, buffer_saved_undo(slot->buf));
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
    ByteSlice line = first_line(slot->buf, head);
    const GrammarSpec* spec = grammar_catalog_match(path, line);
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
    TRY(slot_alloc(workspace, &id));
    BufferSlot* slot = ws_slot_mut(workspace, id);
    ExecStatus status =
        buffer_open_file(workspace->allocator, scratch, path, WS_MMAP_THRESHOLD, &slot->buf);
    if (status != STATUS_OK) {
        slot_release_raw(workspace, id);
        return status;
    }
    status = slot_attach_obs(workspace, slot);
    if (status == STATUS_OK && workspace->options.undo_limit < UNDO_LIMIT_UNLIMITED) {
        status = buffer_cap_undo(slot->buf, workspace->options.undo_limit);
    }
    if (status != STATUS_OK) {
        slot_destroy(workspace, id);
        return status;
    }
    byte_buffer_destroy(slot->real_path);
    slot->real_path = *real;
    *real = nullptr;
    status = detect_syntax(workspace, slot, path);
    if (status == STATUS_OK) {
        status = lsp_sync_buffer(workspace->lsp, id.raw);
    }
    if (status != STATUS_OK) {
        slot_destroy(workspace, id);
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
    ExecStatus status = resolve_path(workspace->allocator, scratch, path, &real);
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
    BufferId id = BUFFER_NULL;
    status = load_new_file(workspace, scratch, path, &real, &id);
    byte_buffer_destroy(real);
    if (status != STATUS_OK) {
        return status;
    }
    hint_missing_grammar(workspace, ws_slot_ref(workspace, id), path);
    *out_id = id;
    ws_sync_tabline(workspace);
    return STATUS_OK;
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
    TRY(buffer_save(slot->buf, scratch, override_path, force));
    slot->git_fresh = false;
    gsign_slot_mark_stale(&slot->signs);
    if (override_path.len == 0) {
        lsp_on_saved(workspace->lsp, id.raw);
        return STATUS_OK;
    }
    lsp_detach_buffer(workspace->lsp, id.raw);
    if (!slot->syntax_overridden) {
        TRY(detect_syntax(workspace, slot, override_path));
    }
    TRY(resolve_path(workspace->allocator, scratch, override_path, &slot->real_path));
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
    ExecStatus status = resolve_path(workspace->allocator, scratch, path, out_real);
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
    ByteSlice path_copy = slice_empty();
    TRY(arena_copy_slice(scratch, buffer_file_path(slot->buf), &path_copy));
    Buffer* next = nullptr;
    ByteBuffer* real = nullptr;
    TRY(open_reload_buf(workspace, scratch, path_copy, &next, &real));
    job_cancel_buffer(workspace, id);
    filter_cancel_buffer(workspace, id);
    lsp_detach_buffer(workspace->lsp, id.raw);
    slot_detach_obs(slot);
    buffer_destroy(slot->buf);
    byte_buffer_destroy(slot->real_path);
    slot->buf = next;
    slot->real_path = real;
    syntax_cache_reset(slot->syntax);
    gsign_slot_mark_stale(&slot->signs);
    grammar_parse_reset(slot->gparse);
    TRY(slot_attach_obs(workspace, slot));
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        if (buffer_id_eq(ws_view_const(workspace, view_id)->buffer, id)) {
            TRY(ws_bind_buffer(workspace, view_id, id));
        }
    }
    return lsp_sync_buffer(workspace->lsp, id.raw);
}

/**
 * release selection, goal column, and layout cache resources owned by a view.
 *
 * @param view non-null view to tear down.
 */
void ws_view_teardown(View* view) {
    sel_set_destroy(view->sel);
    view->sel = nullptr;
    goal_cols_destroy(&view->goals);
    layout_cache_destroy(view->cache);
    view->cache = nullptr;
}

/**
 * allocate a fresh single collapsed selection at byte zero for buffer.
 *
 * @param buffer non-null buffer defining selection bounds.
 * @param out_set non-null output receiving the created selection set.
 * @return success status STATUS_OK, or an allocation error.
 */
static ExecStatus fresh_selection(
    Allocator allocator,
    const Buffer* buffer,
    SelectionSet** out_set
) {
    SelectionSet* set = nullptr;
    ExecStatus status = sel_set_create(allocator, &set);
    if (status == STATUS_OK) {
        status = sel_set_push(set, sel_point(0));
    }
    if (status == STATUS_OK) {
        status = sel_collapse_cursor(buffer, set);
    }
    if (status != STATUS_OK) {
        sel_set_destroy(set);
        return status;
    }
    *out_set = set;
    return STATUS_OK;
}

/**
 * initialize a view displaying buffer with a fresh collapsed selection at byte zero.
 *
 * @param workspace non-null workspace handle.
 * @param view non-null view storage to initialize.
 * @param buffer live buffer identifier to display.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_view_fresh(Workspace* workspace, View* view, BufferId buffer) {
    *view = (View){
        .buffer = buffer,
        .cfg = ws_buffer_layout(workspace, ws_slot_mut(workspace, buffer)),
    };
    goal_cols_init(&view->goals, workspace->allocator);
    ExecStatus status = layout_cache_create(workspace->allocator, &view->cache);
    if (status == STATUS_OK) {
        status =
            fresh_selection(workspace->allocator, ws_slot_mut(workspace, buffer)->buf, &view->sel);
    }
    if (status == STATUS_OK) {
        status = goal_cols_reset(&view->goals, 1);
    }
    if (status != STATUS_OK) {
        ws_view_teardown(view);
    }
    return status;
}

/**
 * initialize a view by cloning buffer, config, anchor, and selections from source.
 *
 * @param view non-null destination view storage.
 * @param source non-null source view to clone.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_view_copy(View* view, const View* source, Allocator allocator) {
    *view = (View){
        .buffer = source->buffer,
        .cfg = source->cfg,
        .anchor = source->anchor,
    };
    goal_cols_init(&view->goals, allocator);
    ExecStatus status = layout_cache_create(allocator, &view->cache);
    if (status == STATUS_OK) {
        status = sel_set_clone(allocator, source->sel, &view->sel);
    }
    if (status == STATUS_OK) {
        status = goal_cols_reset(&view->goals, sel_set_count(view->sel));
    }
    if (status != STATUS_OK) {
        ws_view_teardown(view);
    }
    return status;
}

/**
 * cancel view-scoped work, tear down view resources, and return its slab slot.
 *
 * @param workspace non-null workspace handle.
 * @param view live view identifier to release.
 */
void ws_drop_view(Workspace* workspace, ViewId view) {
    job_cancel_view(workspace, view);
    filter_view_gone(workspace, view);
    ws_view_teardown(ws_view(workspace, view));
    slab_free(workspace->views, view.raw);
}

/**
 * return the count of live views in the workspace.
 *
 * @param workspace non-null workspace handle.
 * @return number of open views.
 */
u32 ws_view_count(const Workspace* workspace) {
    assert(workspace != nullptr);
    return slab_live_count(workspace->views);
}

/**
 * walk live view identifiers in creation slot order.
 *
 * @param workspace non-null workspace handle.
 * @param after previous view identifier, or VIEW_NULL for the first live view.
 * @return next live view identifier, or VIEW_NULL at the end.
 */
ViewId ws_next_view(const Workspace* workspace, ViewId after) {
    assert(workspace != nullptr);
    return (ViewId){ .raw = ws_pool_next(workspace->views, after.raw) };
}

/**
 * switch a view to show another buffer with a fresh selection at byte zero.
 *
 * @param workspace non-null workspace handle.
 * @param view live view identifier.
 * @param buffer live buffer identifier to display.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_bind_buffer(Workspace* workspace, ViewId view, BufferId buffer) {
    assert(workspace != nullptr);
    assert(!ws_slot_mut(workspace, ws_view(workspace, view)->buffer)->group_open);
    SelectionSet* fresh = nullptr;
    GoalCols goals = { 0 };
    goal_cols_init(&goals, workspace->allocator);
    job_cancel_view(workspace, view);
    filter_view_gone(workspace, view);
    ExecStatus status =
        fresh_selection(workspace->allocator, ws_slot_mut(workspace, buffer)->buf, &fresh);
    if (status == STATUS_OK) {
        status = goal_cols_reset(&goals, 1);
    }
    if (status != STATUS_OK) {
        sel_set_destroy(fresh);
        goal_cols_destroy(&goals);
        return status;
    }
    View* target = ws_view(workspace, view);
    sel_set_destroy(target->sel);
    goal_cols_destroy(&target->goals);
    target->sel = fresh;
    target->goals = goals;
    target->buffer = buffer;
    BufferSlot* slot = ws_slot_mut(workspace, buffer);
    slot->git_fresh = false;
    gsign_slot_mark_stale(&slot->signs);
    target->cfg.tabstop = ws_buffer_layout(workspace, slot).tabstop;
    target->anchor = (ScrollAnchor){ 0 };
    layout_cache_invalidate_all(target->cache);
    if (view_id_eq(view, workspace->focus)) {
        ws_reset_command(workspace);
    }
    return STATUS_OK;
}

/**
 * report whether a buffer is an unused, unnamed, empty, unmodified scratch buffer.
 *
 * @param workspace non-null workspace handle.
 * @param id buffer identifier to inspect.
 * @return true when safe to auto-close after opening a file.
 */
static bool pristine_scratch(const Workspace* workspace, BufferId id) {
    const BufferSlot* slot = ws_slot_ref(workspace, id);
    if (buffer_file_path(slot->buf).len > 0 || slot->group_open) {
        return false;
    }
    if (ws_buffer_dirty(workspace, id) || buffer_total_bytes(slot->buf) > 0) {
        return false;
    }
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        if (buffer_id_eq(ws_view_const(workspace, view_id)->buffer, id)) {
            return false;
        }
    }
    return true;
}

/**
 * display a newly opened buffer in a view, retiring an unused pristine scratch buffer.
 *
 * @param workspace non-null workspace handle.
 * @param view target view identifier.
 * @param buffer buffer identifier to display.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_show_opened(Workspace* workspace, ViewId view, BufferId buffer) {
    assert(workspace != nullptr);
    BufferId previous = ws_view_const(workspace, view)->buffer;
    TRY(ws_bind_buffer(workspace, view, buffer));
    if (buffer_id_eq(previous, buffer) || !pristine_scratch(workspace, previous)) {
        return STATUS_OK;
    }
    return ws_close_buffer(workspace, previous, false);
}

/**
 * update a buffer's stored path and language detection after a file rename or move.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param scratch scratch arena for filesystem path resolution.
 * @param new_path non-empty replacement file path slice.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_buffer_moved(
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    ByteSlice new_path
) {
    assert(workspace != nullptr);
    assert(new_path.len > 0);
    BufferSlot* slot = ws_slot_mut(workspace, id);
    ByteBuffer* real = nullptr;
    ExecStatus status = resolve_path(workspace->allocator, scratch, new_path, &real);
    if (status == STATUS_OK) {
        status = buffer_set_path(slot->buf, new_path);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(real);
        return status;
    }
    byte_buffer_destroy(slot->real_path);
    slot->real_path = real;
    slot->git_fresh = false;
    gsign_slot_mark_stale(&slot->signs);
    lsp_detach_buffer(workspace->lsp, id.raw);
    if (!slot->syntax_overridden) {
        TRY(detect_syntax(workspace, slot, new_path));
    }
    return lsp_sync_buffer(workspace->lsp, id.raw);
}

/**
 * close a buffer, switching views to another buffer or a fresh scratch buffer.
 *
 * detaches buffer observers before destroying the buffer or its highlighting state.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param force true to close even when the buffer has unsaved changes.
 * @return success status STATUS_OK, STATUS_ERR_BUSY when dirty without force, or an error status.
 */
[[nodiscard]] ExecStatus ws_close_buffer(Workspace* workspace, BufferId id, bool force) {
    assert(workspace != nullptr);
    assert(!ws_slot_mut(workspace, id)->group_open);
    if (!force && ws_buffer_dirty(workspace, id)) {
        return STATUS_ERR_BUSY;
    }
    BufferId replacement = ws_buffer_cycle(workspace, id, true);
    if (buffer_id_eq(replacement, id)) {
        TRY(ws_new_scratch(workspace, &replacement));
    }
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        if (buffer_id_eq(ws_view_const(workspace, view_id)->buffer, id)) {
            TRY(ws_bind_buffer(workspace, view_id, replacement));
        }
    }
    slot_destroy(workspace, id);
    ws_sync_tabline(workspace);
    return STATUS_OK;
}

/**
 * request workspace quit when confirmed or when no buffers are dirty.
 *
 * @param workspace non-null workspace handle.
 * @param confirmed true to ignore dirty buffers.
 * @return true when quit was armed and accepted.
 */
bool ws_try_quit(Workspace* workspace, bool confirmed) {
    assert(workspace != nullptr);
    if (confirmed || ws_dirty_count(workspace) == 0) {
        workspace->quit_requested = true;
        return true;
    }
    return false;
}

/**
 * remap one sibling view's selection set, layout cache, anchor, and goal columns.
 *
 * @param workspace non-null workspace handle.
 * @param view non-null sibling view to remap.
 * @param changes non-null forward change set applied to the view's buffer.
 * @return success status STATUS_OK, or a remap error.
 */
static ExecStatus remap_one(Workspace* workspace, View* view, const ChangeSet* changes) {
    const Buffer* buffer = ws_slot_mut(workspace, view->buffer)->buf;
    TRY(sel_set_map(view->sel, changes, SEL_MAP_FORWARD, ASSOC_BEFORE));
    layout_cache_on_changes(view->cache, buffer, changes);
    view->anchor.top_line_byte = change_map_pos(changes, view->anchor.top_line_byte, ASSOC_BEFORE);
    return goal_cols_reset(&view->goals, sel_set_count(view->sel));
}

/**
 * fan out a forward change set to LSP, word index, jumps, jobs, filters, and sibling views.
 *
 * syntax cache and grammar parse updates are delivered via attached buffer observers on commit.
 *
 * @param workspace non-null workspace handle.
 * @param buffer modified buffer identifier.
 * @param skip view identifier already remapped by the caller, or VIEW_NULL.
 * @param changes non-null forward change set applied to the buffer.
 * @return success status STATUS_OK, or a remap error.
 */
[[nodiscard]] ExecStatus ws_remap_views(
    Workspace* workspace,
    BufferId buffer,
    ViewId skip,
    const ChangeSet* changes
) {
    assert(workspace != nullptr);
    BufferSlot* slot = ws_slot_mut(workspace, buffer);
    TRY(lsp_on_changes(workspace->lsp, buffer.raw, changes));
    TRY(words_on_changes(&slot->words, slot->buf, changes));
    jumps_map(&workspace->jumps, buffer.raw, changes);
    lsp_ui_close_hover(workspace->lspui);
    if (workspace->comp.open && workspace->comp.buffer == buffer.raw) {
        workspace->comp.line_start =
            change_map_pos(changes, workspace->comp.line_start, ASSOC_BEFORE);
    }
    TRY(job_remap_changes(workspace, buffer, changes));
    TRY(filter_remap_changes(workspace, buffer, changes));
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        View* view = ws_view(workspace, id);
        if (view_id_eq(id, skip) || !buffer_id_eq(view->buffer, buffer)) {
            continue;
        }
        TRY(remap_one(workspace, view, changes));
    }
    return STATUS_OK;
}

/**
 * remap one sibling view across an undo or redo step sequence.
 *
 * @param workspace non-null workspace handle.
 * @param view non-null sibling view to remap.
 * @param steps undo step sequence applied to the view's buffer.
 * @param count number of entries in steps.
 * @return success status STATUS_OK, or a remap error.
 */
static ExecStatus remap_one_steps(
    Workspace* workspace,
    View* view,
    const UndoStep* steps,
    u64 count
) {
    const UndoTree* undo = buffer_undo_tree(ws_slot_mut(workspace, view->buffer)->buf);
    for (u64 step = 0; step < count; step += 1U) {
        const UndoNode* node = undo_tree_get_const(undo, steps[step].node_id);
        SelMapDir direction = SEL_MAP_FORWARD;
        if (steps[step].is_inverse) {
            direction = SEL_MAP_INVERSE;
        }
        TRY(sel_set_map(view->sel, undo_node_changes(node), direction, ASSOC_BEFORE));
    }
    view->anchor.top_line_byte =
        undo_steps_map_pos(undo, steps, count, view->anchor.top_line_byte, ASSOC_BEFORE);
    layout_cache_invalidate_all(view->cache);
    return goal_cols_reset(&view->goals, sel_set_count(view->sel));
}

/**
 * fan out undo or redo steps to LSP, word index, jumps, jobs, filters, and sibling views.
 *
 * syntax cache and grammar parse updates are delivered via attached buffer observers.
 *
 * @param workspace non-null workspace handle.
 * @param buffer modified buffer identifier.
 * @param skip view identifier already remapped by the caller, or VIEW_NULL.
 * @param steps undo step sequence applied to the buffer.
 * @param count number of entries in steps.
 * @return success status STATUS_OK, or a remap error.
 */
[[nodiscard]] ExecStatus ws_remap_steps(
    Workspace* workspace,
    BufferId buffer,
    ViewId skip,
    const UndoStep* steps,
    u64 count
) {
    assert(workspace != nullptr);
    BufferSlot* slot = ws_slot_mut(workspace, buffer);
    TRY(lsp_on_steps(workspace->lsp, buffer.raw, steps, count));
    TRY(words_on_steps(&slot->words, slot->buf, steps, count));
    jumps_map_steps(&workspace->jumps, buffer.raw, buffer_undo_tree(slot->buf), steps, count);
    comp_close_popups(workspace);
    TRY(job_remap_steps(workspace, buffer, steps, count));
    TRY(filter_remap_steps(workspace, buffer, steps, count));
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        View* view = ws_view(workspace, id);
        if (view_id_eq(id, skip) || !buffer_id_eq(view->buffer, buffer)) {
            continue;
        }
        TRY(remap_one_steps(workspace, view, steps, count));
    }
    return STATUS_OK;
}

/**
 * tear down prompt state, history buffers, search state, and job scratch buffers.
 *
 * @param workspace non-null workspace handle.
 */
static void destroy_scratch(Workspace* workspace) {
    byte_buffer_destroy(workspace->job.search.hits);
    workspace->job.search.hits = nullptr;
    sel_set_destroy(workspace->job.structural.src);
    workspace->job.structural.src = nullptr;
    byte_buffer_destroy(workspace->job.structural.hits);
    workspace->job.structural.hits = nullptr;
    byte_buffer_destroy(workspace->job.structural.text);
    workspace->job.structural.text = nullptr;
    byte_buffer_destroy(workspace->job.structural.tmpl);
    workspace->job.structural.tmpl = nullptr;
    byte_buffer_destroy(workspace->job.structural.slices);
    workspace->job.structural.slices = nullptr;
    byte_buffer_destroy(workspace->last_search.pattern);
    workspace->last_search.pattern = nullptr;
    sel_set_destroy(workspace->prompt.orig_sel);
    workspace->prompt.orig_sel = nullptr;
    byte_buffer_destroy(workspace->prompt.seed);
    workspace->prompt.seed = nullptr;
    byte_buffer_destroy(workspace->prompt.cands);
    workspace->prompt.cands = nullptr;
    byte_buffer_destroy(workspace->prompt.draft);
    workspace->prompt.draft = nullptr;
    byte_buffer_destroy(workspace->prompt.text);
    workspace->prompt.text = nullptr;
    for (u32 kind = 0; kind < PROMPT_HIST_COUNT; kind += 1U) {
        for (u32 entry = 0; entry < PROMPT_HIST_CAP; entry += 1U) {
            byte_buffer_destroy(workspace->prompt_hist[kind].entries[entry]);
            workspace->prompt_hist[kind].entries[entry] = nullptr;
        }
    }
    byte_buffer_destroy(workspace->scratch_buf);
    workspace->scratch_buf = nullptr;
    byte_buffer_destroy(workspace->output);
    workspace->output = nullptr;
    byte_buffer_destroy(workspace->undo_steps);
    workspace->undo_steps = nullptr;
}

/**
 * release all live views and buffers, detaching observers before slot teardown.
 *
 * @param workspace non-null workspace handle.
 */
static void destroy_pools(Workspace* workspace) {
    for (u32 slot = ws_pool_next(workspace->views, 0); slot != 0;
         slot = ws_pool_next(workspace->views, slot)) {
        ws_view_teardown(slab_get(workspace->views, slot));
    }
    for (u32 slot = ws_pool_next(workspace->buffers, 0); slot != 0;
         slot = ws_pool_next(workspace->buffers, slot)) {
        slot_clear_fields(slab_get(workspace->buffers, slot));
    }
    slab_destroy(workspace->views);
    workspace->views = nullptr;
    slab_destroy(workspace->buffers);
    workspace->buffers = nullptr;
    slab_destroy(workspace->splits);
    workspace->splits = nullptr;
}

/**
 * release all resources owned by a workspace.
 *
 * detaches buffer observers before destroying any syntax cache, grammar parse state, or buffer.
 *
 * @param workspace workspace to tear down, must not be null.
 */
void ws_destroy(Workspace* workspace) {
    assert(workspace != nullptr);
    destroy_pools(workspace);
    lsp_destroy(workspace->lsp);
    workspace->lsp = nullptr;
    lsp_ui_destroy(workspace->lspui);
    workspace->lspui = nullptr;
    comp_state_destroy(&workspace->comp);
    langconf_destroy(workspace->langconf);
    workspace->langconf = nullptr;
    format_state_destroy(workspace->fmtsave);
    workspace->fmtsave = nullptr;
    jumps_destroy(&workspace->jumps);
    grammar_registry_destroy(workspace->grammars);
    workspace->grammars = nullptr;
    job_cancel(workspace);
    filter_destroy(workspace);
    ginst_destroy(&workspace->ginst);
    gsigns_destroy(&workspace->gsigns);
    change_set_destroy(workspace->changes);
    workspace->changes = nullptr;
    picker_destroy(&workspace->picker);
    tree_state_destroy(&workspace->tree);
    mouse_state_destroy(&workspace->mouse);
    theme_destroy(workspace->theme);
    workspace->theme = nullptr;
    destroy_scratch(workspace);
    keymap_destroy(&workspace->keymap);
    reg_destroy(&workspace->regs);
}

/**
 * allocate the buffer, view, and split-node slab pools.
 *
 * @param workspace non-null workspace handle.
 * @return success status STATUS_OK, or an allocation error with pools cleaned up.
 */
static ExecStatus init_pools(Workspace* workspace) {
    ExecStatus status = slab_create(
        workspace->allocator, static_cast(u32, sizeof(BufferSlot)),
        static_cast(u32, alignof(BufferSlot)), WS_INITIAL_POOL_CAP, &workspace->buffers
    );
    if (status == STATUS_OK) {
        status = slab_create(
            workspace->allocator, static_cast(u32, sizeof(View)), static_cast(u32, alignof(View)),
            WS_INITIAL_POOL_CAP, &workspace->views
        );
    }
    if (status == STATUS_OK) {
        status = slab_create(
            workspace->allocator, static_cast(u32, sizeof(SplitNode)),
            static_cast(u32, alignof(SplitNode)), WS_INITIAL_POOL_CAP, &workspace->splits
        );
    }
    if (status != STATUS_OK) {
        slab_destroy(workspace->views);
        workspace->views = nullptr;
        slab_destroy(workspace->buffers);
        workspace->buffers = nullptr;
        slab_destroy(workspace->splits);
        workspace->splits = nullptr;
    }
    return status;
}

/**
 * initialize prompt, history, search, job, and scratch buffers in a fresh workspace.
 *
 * @param workspace non-null workspace handle.
 */
static void init_scratch(Workspace* workspace) {
    workspace->undo_steps = nullptr;
    workspace->output = nullptr;
    workspace->scratch_buf = nullptr;
    workspace->prompt.text = nullptr;
    workspace->prompt.draft = nullptr;
    workspace->prompt.hist_cursor = -1;
    workspace->prompt.seed = nullptr;
    workspace->prompt.cands = nullptr;
    workspace->prompt.orig_sel = nullptr;
    for (u32 kind = 0; kind < PROMPT_HIST_COUNT; kind += 1U) {
        for (u32 entry = 0; entry < PROMPT_HIST_CAP; entry += 1U) {
            workspace->prompt_hist[kind].entries[entry] = nullptr;
        }
    }
    workspace->last_search.pattern = nullptr;
    workspace->job.search.hits = nullptr;
    workspace->job.structural.src = nullptr;
    workspace->job.structural.hits = nullptr;
    workspace->job.structural.text = nullptr;
    workspace->job.structural.tmpl = nullptr;
    workspace->job.structural.slices = nullptr;
}

/**
 * allocate heap-backed workspace subsystems, keymap, and slab pools.
 *
 * @param workspace non-null workspace handle.
 * @return success status STATUS_OK, or an allocation error.
 */
static ExecStatus init_subsystems(Workspace* workspace) {
    TRY(theme_create(workspace->allocator, &workspace->theme));
    TRY(tree_state_init(&workspace->tree, workspace->allocator));
    TRY(mouse_state_init(&workspace->mouse, workspace->allocator));
    TRY(change_set_create(workspace->allocator, &workspace->changes));
    TRY(grammar_registry_create(workspace->allocator, &workspace->grammars));
    TRY(langconf_create(workspace->allocator, &workspace->langconf));
    TRY(format_state_create(workspace->allocator, &workspace->fmtsave));
    TRY(lsp_create(workspace->allocator, &workspace->lsp));
    TRY(lsp_ui_create(workspace->allocator, &workspace->lspui));
    lsp_bridge_attach(workspace);
    TRY(byte_buffer_create(workspace->allocator, 0, &workspace->undo_steps));
    TRY(byte_buffer_create(workspace->allocator, 0, &workspace->job.structural.text));
    TRY(sel_set_create(workspace->allocator, &workspace->prompt.orig_sel));
    TRY(sel_set_create(workspace->allocator, &workspace->job.structural.src));
    TRY(keymap_init_default(&workspace->keymap, workspace->allocator));
    return init_pools(workspace);
}

/**
 * return the default options used by a fresh workspace and configuration reload.
 *
 * @return initialized workspace option values.
 */
WsOptions ws_options_default(void) {
    WsOptions options = {
        .layout = layout_config_default(),
        .ui = ui_options_default(),
        .undo_limit = UNDO_LIMIT_UNLIMITED,
        .filter_jobs = min_u32(proc_online_cpus(), FILTER_JOBS_MAX),
        .completion_delay_ms = 150,
        .completion_min_chars = 2,
        .expandtab = true,
        .auto_pairs = true,
        .auto_completion = true,
        .width_mode_overridden = false,
    };
    options.layout.relative_line_numbers = true;
    return options;
}

/**
 * return the allocator injected when initializing workspace.
 *
 * @param workspace non-null workspace handle.
 * @return allocator used for workspace-owned allocations.
 */
[[nodiscard]] Allocator ws_allocator(const Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->allocator;
}

/**
 * initialize a workspace opening an initial file or empty scratch buffer.
 *
 * leaves nothing allocated if initialization fails.
 *
 * @param workspace workspace storage to initialize, must not be null.
 * @param allocator allocator used for all workspace-owned allocations.
 * @param scratch scratch arena for filesystem path resolution.
 * @param path initial file path, or empty for a scratch buffer.
 * @param spec terminal dimensions from the open request.
 * @return success status STATUS_OK, or an initialization or file error.
 */
[[nodiscard]] static ExecStatus ws_open_initial(
    Workspace* workspace,
    Allocator allocator,
    Arena* scratch,
    ByteSlice path,
    WsOpenSpec spec
) {
    assert(workspace != nullptr);
    *workspace = (Workspace){ .allocator = allocator, .rows = spec.rows, .cols = spec.cols };
    reg_init(&workspace->regs, allocator);
    ginst_init(&workspace->ginst);
    gsigns_init(&workspace->gsigns);
    comp_state_init(&workspace->comp, allocator);
    jumps_init(&workspace->jumps, allocator);
    init_scratch(workspace);
    workspace->job_step_bytes = JOB_BYTES_UNLIMITED;
    workspace->job_immediate_ns = DEFAULT_STEP_BUDGET_NS;
    workspace->syntax_step_lines = SYNTAX_LINES_UNLIMITED;
    workspace->syntax_render_ns = DEFAULT_STEP_BUDGET_NS / 2U;
    picker_init(&workspace->picker, allocator);
    workspace->options = ws_options_default();
    workspace->clock_minute = -1;
    workspace->reg = REG_DEFAULT;
    ExecStatus status = init_subsystems(workspace);
    BufferId first = BUFFER_NULL;
    if (status == STATUS_OK) {
        if (path.len == 0) {
            status = ws_new_scratch(workspace, &first);
        } else {
            status = ws_open_file(workspace, scratch, path, &first);
        }
    }
    if (status == STATUS_OK) {
        status = ws_first_view(workspace, first);
    }
    if (status != STATUS_OK) {
        ws_destroy(workspace);
        return status;
    }
    ws_relayout(workspace);
    return STATUS_OK;
}

/**
 * initialize a workspace opening multiple files, deduplicating identical real paths.
 *
 * leaves nothing allocated if initialization fails.
 *
 * @param workspace workspace storage to initialize, must not be null.
 * @param allocator allocator used for all workspace-owned allocations.
 * @param scratch scratch arena for filesystem path resolution.
 * @param spec initial file path list and terminal dimensions.
 * @return success status STATUS_OK, or an initialization or file error.
 */
[[nodiscard]] ExecStatus ws_open_all(
    Workspace* workspace,
    Allocator allocator,
    Arena* scratch,
    WsOpenSpec spec
) {
    ByteSlice first_path = slice_empty();
    if (spec.count > 0) {
        first_path = spec.paths[0];
    }
    TRY(ws_open_initial(workspace, allocator, scratch, first_path, spec));
    for (u32 slot = 1; slot < spec.count; slot += 1U) {
        BufferId id = BUFFER_NULL;
        ExecStatus status = ws_open_file(workspace, scratch, spec.paths[slot], &id);
        if (status != STATUS_OK) {
            ws_destroy(workspace);
            return status;
        }
    }
    return STATUS_OK;
}
