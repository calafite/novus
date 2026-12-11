/*
 * author: Walter Linhares
 * created: 2026-09-26
 * modified: 2026-12-10
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

/**
 * launches the interactive editor using default configuration discovery,
 * opens any requested initial files, and cleans up all resources on exit.
 *
 * @param paths array of initial file paths to open; must not be null when at
 * least one path is provided.
 * @param count number of entries in the paths array.
 * @return success on normal quit, or an initialization, terminal, or runtime
 * error.
 */
[[nodiscard]] ExecStatus app_run(const ByteSlice* paths, uint32_t count);

/**
 * launches the interactive editor with explicit configuration overrides, opens
 * any requested initial files, and guarantees deterministic cleanup on exit or
 * failure.
 *
 * @param paths array of initial file paths to open; must not be null when at
 * least one path is provided.
 * @param count number of entries in the paths array.
 * @param rc_path optional startup configuration file path, or empty for
 * default discovery.
 * @param languages_path optional languages configuration file path, or empty
 * for default discovery.
 * @param skip_rc true to bypass loading the startup configuration file.
 * @param skip_languages true to bypass loading the languages configuration
 * file.
 * @return success on normal quit, or an error if initialization, explicit
 * configuration loading, terminal setup, or runtime execution fails.
 */
[[nodiscard]] ExecStatus app_run_with_config(
    const ByteSlice* paths,
    uint32_t count,
    ByteSlice rc_path,
    ByteSlice languages_path,
    bool skip_rc,
    bool skip_languages
);
