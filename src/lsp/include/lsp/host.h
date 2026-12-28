/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/lsp.h"

constexpr u32 LSP_INIT_TIMEOUT_MS = 60000;
constexpr u32 LSP_SHUTDOWN_MS = 1500;
constexpr u32 LSP_CONFIG_NONE = UINT32_MAX;

/**
 * configure the server command for language and resynchronize all open buffers.
 */
[[nodiscard]] ExecStatus lsp_set_server(Lsp* lsp, ByteSlice language, ByteSlice command);

/**
 * configure workspace root markers for language and resynchronize all open buffers.
 */
[[nodiscard]] ExecStatus lsp_set_markers(
    Lsp* lsp,
    ByteSlice language,
    const ByteSlice* markers,
    u32 count
);

/**
 * return the configuration slot index for language, or LSP_CONFIG_NONE when absent.
 */
u32 lsp_config_find(const Lsp* lsp, ByteSlice language);

/**
 * store raw JSON initialization and configuration settings for language.
 */
[[nodiscard]] ExecStatus lsp_set_settings(Lsp* lsp, ByteSlice language, ByteSlice json);

/**
 * clear all configured server commands, root markers, and settings without stopping servers.
 */
void lsp_clear_configs(Lsp* lsp);

/**
 * restart running servers whose command or settings differ from current configuration.
 */
[[nodiscard]] ExecStatus lsp_restart_changed(Lsp* lsp);

/**
 * resolve the LSP configuration language name for a saved buffer id.
 */
bool lsp_buffer_language(const Lsp* lsp, u32 buffer_id, ByteSlice* out_lang);

/**
 * resolve the workspace root directory for file_path using markers, .git, or its parent folder.
 */
[[nodiscard]] ExecStatus lsp_find_root(
    Arena* scratch,
    ByteSlice file_path,
    const LspConfig* config,
    ByteBuffer* out_root
);

/**
 * re-evaluate and synchronize the server binding for one buffer.
 */
[[nodiscard]] ExecStatus lsp_sync_buffer(Lsp* lsp, u32 buffer_id);

/**
 * re-evaluate and synchronize server bindings for every live buffer.
 */
[[nodiscard]] ExecStatus lsp_sync_all(Lsp* lsp);

/**
 * return the running server bound to buffer_id, or null when unbound or not ready.
 */
LspServer* lsp_server_of(Lsp* lsp, u32 buffer_id);

/**
 * send didClose when open and clear the server binding and diagnostics for buffer_id.
 */
void lsp_detach_buffer(Lsp* lsp, u32 buffer_id);

/**
 * stop servers matching language (or all when empty), clear crash counters, and resync buffers.
 */
[[nodiscard]] ExecStatus lsp_restart(Lsp* lsp, ByteSlice language);

/**
 * begin graceful shutdown for servers matching language, or all servers when empty.
 */
void lsp_stop(Lsp* lsp, ByteSlice language);

/**
 * remap overlays and mirror committed buffer edits to the bound server.
 */
[[nodiscard]] ExecStatus lsp_on_changes(Lsp* lsp, u32 buffer_id, const ChangeSet* changes);

/**
 * remap overlays and synchronize undo or redo transitions using TextSource.
 */
[[nodiscard]] ExecStatus lsp_on_steps(Lsp* lsp, u32 buffer_id, const UndoStep* steps, u64 count);

/**
 * send textDocument/didSave when the bound server requested save notifications.
 */
void lsp_on_saved(Lsp* lsp, u32 buffer_id);

/**
 * return true when at least one server slot is not free.
 */
bool lsp_has_servers(const Lsp* lsp);

/**
 * populate poll entries for every active server pipe descriptor worth waiting on.
 */
u32 lsp_poll_fds(const Lsp* lsp, PollEntry* out, u32 capacity);

/**
 * compute the shortest wait timeout in milliseconds across servers and overlay debounces.
 */
i32 lsp_poll_timeout_ms(const Lsp* lsp);

/**
 * service every active server slot and run debounced overlay ticks.
 */
[[nodiscard]] ExecStatus lsp_handle_poll(Lsp* lsp, bool* out_changed);

/**
 * run debounced background overlay requests for the current editor view.
 */
[[nodiscard]] ExecStatus lsp_tick(Lsp* lsp);

/**
 * return true and populate out_info for a live non-free server slot at index.
 */
[[nodiscard]] bool lsp_server_info(const Lsp* lsp, u32 index, LspServerInfo* out_info);

/**
 * return true and populate out_info for an occupied configuration slot at index.
 */
[[nodiscard]] bool lsp_config_info(const Lsp* lsp, u32 index, LspConfigInfo* out_info);

/**
 * return an opaque handle to the occupied configuration slot at index, or null.
 */
[[nodiscard]] const LspConfig* lsp_config_at(const Lsp* lsp, u32 index);

/**
 * return true and store the bound server's position encoding when document is open.
 */
[[nodiscard]] bool lsp_doc_encoding(const Lsp* lsp, const LspDoc* document, LspEncoding* out_enc);

/**
 * shut down every running server within budget_ms, then force-release any survivors.
 */
void lsp_shutdown_all(Lsp* lsp, u32 budget_ms);
