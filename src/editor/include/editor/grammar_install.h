/*
 * author: Walter Linhares
 * created: 2026-12-07
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/catalog.h"

typedef struct Workspace Workspace;

constexpr u32 GINST_POLL_CAP = 2;
constexpr i32 GINST_REAP_POLL_MS = 50;

/**
 * state for an asynchronous background grammar download and compilation job.
 */
typedef struct {
    bool active;
    GrammarSpec spec;
    ChildProcess* proc;
    ByteBuffer* config_dir;
    ByteBuffer* err;
} GrammarInstall;

/**
 * initialize an empty grammar installer state.
 *
 * @param installer installer state to initialize, must not be null.
 */
void ginst_init(GrammarInstall* installer);

/**
 * cancel any active installer process and free owned buffers.
 *
 * @param installer installer state to destroy, must not be null.
 */
void ginst_destroy(GrammarInstall* installer);

/**
 * execute the :grammar-install command with an optional language name argument.
 *
 * @param workspace active workspace owning the installer state.
 * @param scratch scratch arena used when opening the grammar picker.
 * @param args tokenized command arguments after the command name.
 * @param argc number of entries in args.
 * @return success, invalid on bad usage or state, or an allocation error.
 */
[[nodiscard]] ExecStatus ginst_command(
    Workspace* workspace,
    Arena* scratch,
    const ByteSlice* args,
    u32 argc
);

/**
 * start a background install job for a catalog grammar specification.
 *
 * @param workspace active workspace owning the installer state.
 * @param spec catalog specification to fetch, verify, compile, and install.
 * @param config_dir target configuration directory receiving compiled artifacts.
 * @return success, invalid if already running or unconfigured, or an allocation error.
 */
[[nodiscard]] ExecStatus ginst_start_spec(
    Workspace* workspace,
    const GrammarSpec* spec,
    ByteSlice config_dir
);

/**
 * report whether a background grammar installation is currently running.
 *
 * @param workspace active workspace to inspect.
 * @return true when an installer process is active.
 */
bool ginst_has_active(const Workspace* workspace);

/**
 * populate poll descriptors for open streams of an active grammar install job.
 *
 * @param workspace active workspace owning the installer state.
 * @param out_entries destination array receiving poll entries.
 * @param capacity maximum number of entries to write into out_entries.
 * @return number of poll entries populated.
 */
u32 ginst_poll_fds(const Workspace* workspace, PollEntry* out_entries, u32 capacity);

/**
 * return the event-loop poll timeout required while waiting on an active install.
 *
 * @param workspace active workspace to inspect.
 * @return timeout in milliseconds while active, or -1 when idle.
 */
i32 ginst_poll_timeout_ms(const Workspace* workspace);

/**
 * drain installer pipes, reap an exited child process, and load the installed grammar.
 *
 * @param workspace active workspace owning the installer state.
 * @param scratch scratch arena for loading and compiling the installed grammar.
 * @param out_changed output set to true when the install finishes and updates state.
 * @return success or an out-of-memory error.
 */
[[nodiscard]] ExecStatus ginst_handle_poll(Workspace* workspace, Arena* scratch, bool* out_changed);

/**
 * cancel any active background grammar installation and discard its state.
 *
 * @param workspace active workspace owning the installer state.
 */
void ginst_cancel(Workspace* workspace);
