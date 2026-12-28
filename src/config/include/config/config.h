/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-27
 */
#pragma once

#include "config/config_port.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"

typedef struct {
    ByteSlice languages_path;
    ByteSlice rc_path;
    bool skip_rc;
    bool skip_languages;
} ConfigLoadSpec;

/**
 * load languages.toml followed by the rc file and remember paths for reload.
 */
[[nodiscard]] ExecStatus config_load(ConfigPort port, Arena* scratch, const ConfigLoadSpec* spec);

/**
 * reset defaults, clear language and server configs, and reload both files.
 */
[[nodiscard]] ExecStatus config_reload(ConfigPort port, Arena* scratch);

/**
 * open a location picker listing problems from the most recent config load.
 */
[[nodiscard]] ExecStatus config_show_errors(ConfigPort port, Arena* scratch);

/**
 * format the focused buffer via external formatter or language server.
 */
[[nodiscard]] ExecStatus config_format(ConfigPort port);

/**
 * begin deferred format-on-save for the focused buffer when configured.
 */
[[nodiscard]] ExecStatus config_write(
    ConfigPort port,
    bool force,
    bool then_quit,
    bool* out_deferred
);

/**
 * save the buffer of a finished or timed-out format-on-save write.
 */
[[nodiscard]] ExecStatus config_format_service(ConfigPort port, Arena* scratch, u64 now_ns);

/**
 * return milliseconds until format servicing is due, or -1 when idle.
 */
[[nodiscard]] i32 config_format_timeout_ms(ConfigPort port, u64 now_ns);

/**
 * notify format-on-save that an external formatter finished for buffer_id.
 */
void config_format_done(ConfigPort port, u32 buffer_id, bool formatted);

/**
 * notify format-on-save that an LSP formatter finished for buffer_id.
 */
void config_format_lsp_done(ConfigPort port, u32 buffer_id, bool formatted);
