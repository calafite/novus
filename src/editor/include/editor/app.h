/*
 * author: Walter Linhares
 * created: 2026-09-26
 * modified: 2026-12-28
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"

/**
 * startup file paths and configuration overrides supplied to app_run_config.
 */
typedef struct {
    const ByteSlice* paths;
    u32 path_count;
    ByteSlice rc_path;
    ByteSlice languages_path;
    bool skip_rc;
    bool skip_languages;
} AppConfig;

/**
 * launch the interactive editor using default configuration discovery, open
 * any requested initial files, and clean up all resources on exit.
 *
 * @param paths array of initial file paths to open; must not be null when at
 * least one path is provided.
 * @param count number of entries in the paths array.
 * @return success on normal quit, or an initialization, terminal, or runtime
 * error.
 */
[[nodiscard]] ExecStatus app_run(const ByteSlice* paths, u32 count);

/**
 * launch the interactive editor with explicit configuration overrides, open
 * any requested initial files, and guarantee deterministic cleanup on exit or
 * failure.
 *
 * @param config startup configuration and initial file paths, must not be null.
 * @return success on normal quit, or an error if initialization, explicit
 * configuration loading, terminal setup, or runtime execution fails.
 */
[[nodiscard]] ExecStatus app_run_config(const AppConfig* config);

/**
 * execute the full editor CLI entry point including terminal interactivity
 * verification, runtime initialization, argument parsing, execution, and
 * human-readable error reporting.
 *
 * @param argument_count process argument count.
 * @param argument_values process argument vector.
 * @return zero on normal exit, or one on usage, terminal, or runtime failure.
 */
[[nodiscard]] int app_main(int argument_count, char** argument_values);
