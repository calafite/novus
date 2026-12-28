/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#include "lsp/host.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/diag.h"
#include "lsp/feature.h"
#include "lsp/lsp.h"
#include "lsp/overlay.h"
#include "lsp/ui.h"
#include "lsp_internal.h"

#include <assert.h>

/**
 * report that this build omits live LSP support through the host message port.
 */
static void report_unsupported(const Lsp* lsp) {
    if (lsp != nullptr && lsp->host.ui.post_message != nullptr) {
        lsp->host.ui.post_message(lsp->host.context, SLICE_LIT("lsp support not built"));
    }
}

/**
 * return false when the build omits live LSP protocol support.
 */
bool lsp_supported(void) {
    return false;
}

/**
 * allocate an opaque empty LSP client state backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_create(Allocator allocator, Lsp** out_lsp) {
    if (out_lsp == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    *out_lsp = nullptr;
    void* raw = nullptr;
    TRY(allocator_alloc(allocator, sizeof(Lsp), alignof(Lsp), &raw));
    Lsp* lsp = reinterpret_cast(Lsp*, raw);
    *lsp = (Lsp){ .allocator = allocator };
    *out_lsp = lsp;
    return STATUS_OK;
}

/**
 * bind host document, ui, and edit callbacks to an LSP client instance.
 */
void lsp_set_port(Lsp* lsp, LspHostPort port) {
    assert(lsp != nullptr);
    lsp->host = port;
}

/**
 * defer or resume automatic server synchronization while batching config reloads.
 */
void lsp_set_defer_sync(Lsp* lsp, bool defer) {
    assert(lsp != nullptr);
    lsp->defer_sync = defer;
}

/**
 * release LSP state resources and free lsp; ignores null.
 */
void lsp_destroy(Lsp* lsp) {
    if (lsp == nullptr) {
        return;
    }
    allocator_free(lsp->allocator, lsp, sizeof(Lsp));
}

/**
 * return false because no servers run when LSP support is disabled.
 */
[[nodiscard]] bool lsp_server_info(const Lsp* lsp, u32 index, LspServerInfo* out_info) {
    static_cast(void, lsp);
    static_cast(void, index);
    static_cast(void, out_info);
    return false;
}

/**
 * return false because no configurations are stored when LSP support is disabled.
 */
[[nodiscard]] bool lsp_config_info(const Lsp* lsp, u32 index, LspConfigInfo* out_info) {
    static_cast(void, lsp);
    static_cast(void, index);
    static_cast(void, out_info);
    return false;
}

/**
 * return null because no configurations are stored when LSP support is disabled.
 */
[[nodiscard]] const LspConfig* lsp_config_at(const Lsp* lsp, u32 index) {
    static_cast(void, lsp);
    static_cast(void, index);
    return nullptr;
}

/**
 * return false because no server is bound when LSP support is disabled.
 */
[[nodiscard]] bool lsp_doc_encoding(const Lsp* lsp, const LspDoc* document, LspEncoding* out_enc) {
    static_cast(void, lsp);
    static_cast(void, document);
    static_cast(void, out_enc);
    return false;
}

/**
 * reject server configuration when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lsp_set_server(Lsp* lsp, ByteSlice language, ByteSlice command) {
    static_cast(void, language);
    static_cast(void, command);
    report_unsupported(lsp);
    return STATUS_ERR_INVALID;
}

/**
 * reject root marker configuration when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lsp_set_markers(
    Lsp* lsp,
    ByteSlice language,
    const ByteSlice* markers,
    u32 count
) {
    static_cast(void, language);
    static_cast(void, markers);
    static_cast(void, count);
    report_unsupported(lsp);
    return STATUS_ERR_INVALID;
}

/**
 * return LSP_CONFIG_NONE when LSP support is disabled.
 */
u32 lsp_config_find(const Lsp* lsp, ByteSlice language) {
    static_cast(void, lsp);
    static_cast(void, language);
    return LSP_CONFIG_NONE;
}

/**
 * ignore raw settings updates when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lsp_set_settings(Lsp* lsp, ByteSlice language, ByteSlice json) {
    static_cast(void, lsp);
    static_cast(void, language);
    static_cast(void, json);
    return STATUS_OK;
}

/**
 * ignore config clears when LSP support is disabled.
 */
void lsp_clear_configs(Lsp* lsp) {
    static_cast(void, lsp);
}

/**
 * perform no restarts when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lsp_restart_changed(Lsp* lsp) {
    static_cast(void, lsp);
    return STATUS_OK;
}

/**
 * report no buffer language binding when LSP support is disabled.
 */
bool lsp_buffer_language(const Lsp* lsp, u32 buffer_id, ByteSlice* out_lang) {
    static_cast(void, lsp);
    static_cast(void, buffer_id);
    static_cast(void, out_lang);
    return false;
}

/**
 * fail root lookup when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lsp_find_root(
    Arena* scratch,
    ByteSlice file_path,
    const LspConfig* config,
    ByteBuffer* out_root
) {
    static_cast(void, scratch);
    static_cast(void, file_path);
    static_cast(void, config);
    byte_buffer_clear(out_root);
    return STATUS_ERR_INVALID;
}

/**
 * skip buffer synchronization when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lsp_sync_buffer(Lsp* lsp, u32 buffer_id) {
    static_cast(void, lsp);
    static_cast(void, buffer_id);
    return STATUS_OK;
}

/**
 * skip full buffer synchronization when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lsp_sync_all(Lsp* lsp) {
    static_cast(void, lsp);
    return STATUS_OK;
}

/**
 * return null because no server runs when LSP support is disabled.
 */
LspServer* lsp_server_of(Lsp* lsp, u32 buffer_id) {
    static_cast(void, lsp);
    static_cast(void, buffer_id);
    return nullptr;
}

/**
 * skip buffer detach when LSP support is disabled.
 */
void lsp_detach_buffer(Lsp* lsp, u32 buffer_id) {
    static_cast(void, lsp);
    static_cast(void, buffer_id);
}

/**
 * reject server restart requests when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lsp_restart(Lsp* lsp, ByteSlice language) {
    static_cast(void, language);
    report_unsupported(lsp);
    return STATUS_ERR_INVALID;
}

/**
 * report missing support when stopping servers in a disabled build.
 */
void lsp_stop(Lsp* lsp, ByteSlice language) {
    static_cast(void, language);
    report_unsupported(lsp);
}

/**
 * remap existing diagnostics and overlays across committed buffer changes.
 */
[[nodiscard]] ExecStatus lsp_on_changes(Lsp* lsp, u32 buffer_id, const ChangeSet* changes) {
    assert(lsp != nullptr);
    LspDoc* document = lsp->host.docs.get_doc(lsp->host.context, buffer_id);
    LspUi* ui = lsp->host.ui.get_ui(lsp->host.context);
    lsp_diags_map(&document->diags, changes);
    lsp_hints_map(&document->hints, changes, &ui->virt_epoch);
    lsp_symbols_map(&document->symbols, changes);
    lsp_sem_map(&document->sem_tokens, changes);
    return STATUS_OK;
}

/**
 * remap existing diagnostics and overlays across undo or redo steps.
 */
[[nodiscard]] ExecStatus lsp_on_steps(Lsp* lsp, u32 buffer_id, const UndoStep* steps, u64 count) {
    assert(lsp != nullptr);
    LspDoc* document = lsp->host.docs.get_doc(lsp->host.context, buffer_id);
    const Buffer* backing = lsp->host.docs.get_buffer(lsp->host.context, buffer_id);
    LspUi* ui = lsp->host.ui.get_ui(lsp->host.context);
    const UndoTree* tree = buffer_undo_tree(backing);
    lsp_diags_map_steps(&document->diags, tree, steps, count);
    lsp_hints_map_steps(&document->hints, tree, steps, count, &ui->virt_epoch);
    lsp_symbols_map_steps(&document->symbols, tree, steps, count);
    lsp_sem_map_steps(&document->sem_tokens, tree, steps, count);
    return STATUS_OK;
}

/**
 * ignore save notifications when LSP support is disabled.
 */
void lsp_on_saved(Lsp* lsp, u32 buffer_id) {
    static_cast(void, lsp);
    static_cast(void, buffer_id);
}

/**
 * return false because no servers can run when LSP support is disabled.
 */
bool lsp_has_servers(const Lsp* lsp) {
    static_cast(void, lsp);
    return false;
}

/**
 * register no poll entries when LSP support is disabled.
 */
u32 lsp_poll_fds(const Lsp* lsp, PollEntry* out, u32 capacity) {
    static_cast(void, lsp);
    static_cast(void, out);
    static_cast(void, capacity);
    return 0;
}

/**
 * return -1 to indicate no active poll timeout when LSP support is disabled.
 */
i32 lsp_poll_timeout_ms(const Lsp* lsp) {
    static_cast(void, lsp);
    return -1;
}

/**
 * skip poll servicing when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lsp_handle_poll(Lsp* lsp, bool* out_changed) {
    static_cast(void, lsp);
    static_cast(void, out_changed);
    return STATUS_OK;
}

/**
 * skip background ticks when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lsp_tick(Lsp* lsp) {
    static_cast(void, lsp);
    return STATUS_OK;
}

/**
 * skip shutdown waits when LSP support is disabled.
 */
void lsp_shutdown_all(Lsp* lsp, u32 budget_ms) {
    static_cast(void, lsp);
    static_cast(void, budget_ms);
}

/**
 * report missing LSP support for hover requests.
 */
[[nodiscard]] ExecStatus lfeat_hover(Lsp* lsp) {
    report_unsupported(lsp);
    return STATUS_OK;
}

/**
 * report missing LSP support for navigation requests.
 */
[[nodiscard]] ExecStatus lfeat_navigate(Lsp* lsp, LfeatNav kind) {
    static_cast(void, kind);
    report_unsupported(lsp);
    return STATUS_OK;
}

/**
 * ignore completion requests when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lfeat_complete(Lsp* lsp) {
    static_cast(void, lsp);
    return STATUS_OK;
}

/**
 * return false because LSP completion is unavailable in stub builds.
 */
bool lfeat_can_complete(Lsp* lsp) {
    static_cast(void, lsp);
    return false;
}

/**
 * report missing LSP support for signature help requests.
 */
[[nodiscard]] ExecStatus lfeat_signature(Lsp* lsp) {
    report_unsupported(lsp);
    return STATUS_OK;
}

/**
 * ignore typed-character hooks when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lfeat_text_typed(Lsp* lsp, u32 scalar) {
    static_cast(void, lsp);
    static_cast(void, scalar);
    return STATUS_OK;
}

/**
 * ignore delete hooks when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lfeat_text_deleted(Lsp* lsp) {
    static_cast(void, lsp);
    return STATUS_OK;
}

/**
 * report missing LSP support for formatting requests.
 */
[[nodiscard]] ExecStatus lfeat_format(Lsp* lsp) {
    report_unsupported(lsp);
    return STATUS_OK;
}

/**
 * return false because LSP formatting is unavailable in stub builds.
 */
bool lfeat_can_format(Lsp* lsp) {
    static_cast(void, lsp);
    return false;
}

/**
 * clear out_id and report missing LSP support for tracked formatting requests.
 */
[[nodiscard]] ExecStatus lfeat_format_request(Lsp* lsp, u64* out_id) {
    *out_id = 0;
    report_unsupported(lsp);
    return STATUS_OK;
}

/**
 * ignore formatting cancellation when LSP support is disabled.
 */
void lfeat_format_cancel(Lsp* lsp, u32 buffer_id, u64 id) {
    static_cast(void, lsp);
    static_cast(void, buffer_id);
    static_cast(void, id);
}

/**
 * report missing LSP support for rename requests.
 */
[[nodiscard]] ExecStatus lfeat_rename(Lsp* lsp, ByteSlice new_name) {
    static_cast(void, new_name);
    report_unsupported(lsp);
    return STATUS_OK;
}

/**
 * report missing LSP support for rename prompt requests.
 */
[[nodiscard]] ExecStatus lfeat_rename_prompt(Lsp* lsp) {
    report_unsupported(lsp);
    return STATUS_OK;
}

/**
 * report missing LSP support for code action requests.
 */
[[nodiscard]] ExecStatus lfeat_code_actions(Lsp* lsp) {
    report_unsupported(lsp);
    return STATUS_OK;
}

/**
 * report missing LSP support for accepting code actions.
 */
[[nodiscard]] ExecStatus lfeat_action_accept(Lsp* lsp, u64 index) {
    static_cast(void, index);
    report_unsupported(lsp);
    return STATUS_OK;
}

/**
 * skip overlay ticks when LSP support is disabled.
 */
[[nodiscard]] ExecStatus lfeat_overlay_tick(Lsp* lsp) {
    static_cast(void, lsp);
    return STATUS_OK;
}

/**
 * return -1 to indicate no overlay debounce timeout when LSP support is disabled.
 */
i32 lfeat_overlay_timeout_ms(const Lsp* lsp) {
    static_cast(void, lsp);
    return -1;
}
