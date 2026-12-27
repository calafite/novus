/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "lsp/host.h"

#include "core/arena.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "lsp/feature.h"
#include "lsp/lsp.h"

#include <assert.h>
#include <stdint.h>

bool lsp_supported(void) {
    return false;
}

void lsp_init(Lsp* lsp) {
    assert(lsp != nullptr);
    *lsp = (Lsp){ 0 };
}

void lsp_destroy(Lsp* lsp) {
    (void)lsp;
}

[[nodiscard]] ExecStatus lsp_set_server(Workspace* ws, ByteSlice lang, ByteSlice command) {
    (void)lang;
    (void)command;
    ws_set_message(ws, "lsp support not built");
    return STATUS_ERR_INVALID;
}

[[nodiscard]] ExecStatus lsp_set_root_markers(
    Workspace* ws,
    ByteSlice lang,
    const ByteSlice* markers,
    uint32_t count
) {
    (void)lang;
    (void)markers;
    (void)count;
    ws_set_message(ws, "lsp support not built");
    return STATUS_ERR_INVALID;
}

uint32_t lsp_config_find(const Lsp* lsp, ByteSlice lang) {
    (void)lsp;
    (void)lang;
    return LSP_CONFIG_NONE;
}

[[nodiscard]] ExecStatus lsp_set_settings(Workspace* ws, ByteSlice lang, ByteSlice json) {
    (void)ws;
    (void)lang;
    (void)json;
    return STATUS_OK;
}

void lsp_clear_configs(Workspace* ws) {
    (void)ws;
}

[[nodiscard]] ExecStatus lsp_restart_changed(Workspace* ws) {
    (void)ws;
    return STATUS_OK;
}

bool lsp_buffer_language(const Workspace* ws, const BufferSlot* slot, ByteSlice* out_lang) {
    (void)ws;
    (void)slot;
    (void)out_lang;
    return false;
}

[[nodiscard]] ExecStatus lsp_find_root(
    Arena* scratch,
    ByteSlice file_path,
    const LspConfig* cfg,
    HeapBuf* out_root
) {
    (void)scratch;
    (void)file_path;
    (void)cfg;
    out_root->len = 0;
    return STATUS_ERR_INVALID;
}

[[nodiscard]] ExecStatus lsp_sync_buffer(Workspace* ws, BufferId buffer) {
    (void)ws;
    (void)buffer;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lsp_sync_all(Workspace* ws) {
    (void)ws;
    return STATUS_OK;
}

void lsp_detach_buffer(Workspace* ws, BufferId buffer) {
    (void)ws;
    (void)buffer;
}

[[nodiscard]] ExecStatus lsp_restart(Workspace* ws, ByteSlice lang) {
    (void)lang;
    ws_set_message(ws, "lsp support not built");
    return STATUS_ERR_INVALID;
}

void lsp_stop(Workspace* ws, ByteSlice lang) {
    (void)lang;
    ws_set_message(ws, "lsp support not built");
}

[[nodiscard]] ExecStatus lsp_on_changes(Workspace* ws, BufferId buffer, const ChangeSet* changes) {
    BufferSlot* slot = ws_buffer(ws, buffer);
    lsp_diags_map(&slot->lsp.diags, changes);
    lsp_hints_map(&slot->lsp.hints, changes, &ws->lspui.virt_epoch);
    lsp_symbols_map(&slot->lsp.symbols, changes);
    lsp_sem_map(&slot->lsp.sem_tokens, changes);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lsp_on_undo_steps(
    Workspace* ws,
    BufferId buffer,
    const UndoStep* steps,
    uint64_t count
) {
    BufferSlot* slot = ws_buffer(ws, buffer);
    lsp_diags_map_steps(&slot->lsp.diags, buffer_undo_tree(slot->buf), steps, count);
    lsp_hints_map_steps(
        &slot->lsp.hints, buffer_undo_tree(slot->buf), steps, count, &ws->lspui.virt_epoch
    );
    lsp_symbols_map_steps(&slot->lsp.symbols, buffer_undo_tree(slot->buf), steps, count);
    lsp_sem_map_steps(&slot->lsp.sem_tokens, buffer_undo_tree(slot->buf), steps, count);
    return STATUS_OK;
}

void lsp_on_saved(Workspace* ws, BufferId buffer) {
    (void)ws;
    (void)buffer;
}

bool lsp_has_servers(const Workspace* ws) {
    (void)ws;
    return false;
}

uint32_t lsp_poll_fds(const Workspace* ws, PollEntry* out, uint32_t cap) {
    (void)ws;
    (void)out;
    (void)cap;
    return 0;
}

int32_t lsp_poll_timeout_ms(const Workspace* ws) {
    (void)ws;
    return -1;
}

[[nodiscard]] ExecStatus lsp_handle_poll(Workspace* ws, bool* out_changed) {
    (void)ws;
    (void)out_changed;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lsp_tick(Workspace* ws) {
    (void)ws;
    return STATUS_OK;
}

void lsp_shutdown_all(Workspace* ws, uint32_t budget_ms) {
    (void)ws;
    (void)budget_ms;
}

[[nodiscard]] ExecStatus lfeat_hover(Workspace* ws) {
    ws_set_message(ws, "lsp support not built");
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lfeat_navigate(Workspace* ws, LfeatNav kind) {
    (void)kind;
    ws_set_message(ws, "lsp support not built");
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lfeat_complete(Workspace* ws) {
    (void)ws;
    return STATUS_OK;
}

bool lfeat_can_complete(Workspace* ws) {
    (void)ws;
    return false;
}

[[nodiscard]] ExecStatus lfeat_signature(Workspace* ws) {
    ws_set_message(ws, "lsp support not built");
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lfeat_text_typed(Workspace* ws, uint32_t scalar) {
    (void)ws;
    (void)scalar;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lfeat_text_deleted(Workspace* ws) {
    (void)ws;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lfeat_format(Workspace* ws) {
    ws_set_message(ws, "lsp support not built");
    return STATUS_OK;
}

bool lfeat_can_format(Workspace* ws) {
    (void)ws;
    return false;
}

[[nodiscard]] ExecStatus lfeat_format_request(Workspace* ws, uint64_t* out_id) {
    *out_id = 0;
    ws_set_message(ws, "lsp support not built");
    return STATUS_OK;
}

void lfeat_format_cancel(Workspace* ws, BufferId buffer, uint64_t id) {
    (void)ws;
    (void)buffer;
    (void)id;
}

[[nodiscard]] ExecStatus lfeat_rename(Workspace* ws, ByteSlice new_name) {
    (void)new_name;
    ws_set_message(ws, "lsp support not built");
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lfeat_rename_prompt(Workspace* ws) {
    ws_set_message(ws, "lsp support not built");
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lfeat_code_actions(Workspace* ws) {
    ws_set_message(ws, "lsp support not built");
    return STATUS_OK;
}

[[nodiscard]] ExecStatus lfeat_action_accept(Workspace* ws, uint64_t index) {
    (void)index;
    ws_set_message(ws, "lsp support not built");
    return STATUS_OK;
}
