/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */

#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"

/**
 * configures a language server shell command for a language from tokenized command arguments.
 *
 * @param workspace active workspace, must not be null.
 * @param args tokenized command arguments starting with language and command words.
 * @param argc number of elements in args.
 * @return success on update, STATUS_ERR_INVALID on bad arguments or missing support, or
 * STATUS_ERR_OOM.
 */
[[nodiscard]] ExecStatus lcmd_lsp(Workspace* workspace, const ByteSlice* args, u32 argc);

/**
 * configures project root marker files or directories for a language from tokenized arguments.
 *
 * @param workspace active workspace, must not be null.
 * @param args tokenized command arguments starting with language and marker names.
 * @param argc number of elements in args.
 * @return success on update, STATUS_ERR_INVALID on bad arguments or missing support, or
 * STATUS_ERR_OOM.
 */
[[nodiscard]] ExecStatus lcmd_lsp_root(Workspace* workspace, const ByteSlice* args, u32 argc);

/**
 * restarts running language servers for an optional language or all configured languages.
 *
 * @param workspace active workspace, must not be null.
 * @param args optional single language argument.
 * @param argc number of elements in args, zero or one.
 * @return success on restart, STATUS_ERR_INVALID on bad arguments or missing support, or
 * STATUS_ERR_OOM.
 */
[[nodiscard]] ExecStatus lcmd_restart(Workspace* workspace, const ByteSlice* args, u32 argc);

/**
 * begins graceful shutdown for running language servers matching an optional language or all.
 *
 * @param workspace active workspace, must not be null.
 * @param args optional single language argument.
 * @param argc number of elements in args, zero or one.
 * @return success on stop, or STATUS_ERR_INVALID on bad arguments or missing support.
 */
[[nodiscard]] ExecStatus lcmd_stop(Workspace* workspace, const ByteSlice* args, u32 argc);

/**
 * opens a scratch buffer summarizing the focused document, configured servers, and active servers.
 *
 * @param workspace active workspace, must not be null.
 * @param args unused command arguments.
 * @param argc number of elements in args, must be zero.
 * @return success on completion, STATUS_ERR_INVALID on bad arguments or missing support, or
 * STATUS_ERR_OOM.
 */
[[nodiscard]] ExecStatus lcmd_info(Workspace* workspace, const ByteSlice* args, u32 argc);

/**
 * moves the focused view cursor to the next or previous diagnostic in the active buffer, wrapping.
 *
 * @param workspace active workspace, must not be null.
 * @param forward true to jump forward, false to jump backward.
 * @return success on completion or when no diagnostics exist, or an allocation error.
 */
[[nodiscard]] ExecStatus lcmd_diag_goto(Workspace* workspace, bool forward);

/**
 * sets the focused view cursor to a clamped byte offset and clears other selections.
 *
 * @param workspace active workspace, must not be null.
 * @param offset requested byte offset within the focused buffer.
 * @return success on update, or an allocation error.
 */
[[nodiscard]] ExecStatus lcmd_jump_to(Workspace* workspace, u64 offset);

/**
 * jumps to a buffer and byte offset, recording jump history and reporting whether the jump ran.
 *
 * refuses the jump when an insert edit group is open and leaves out_jumped false.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer destination buffer identifier.
 * @param offset requested byte offset, clamped to the buffer length.
 * @param notify whether a refused jump publishes its ordinary status message.
 * @param out_jumped receives true only after the destination move completes, must not be null.
 * @return navigation status; handled no-ops return success.
 */
[[nodiscard]] ExecStatus lcmd_jump_buffer_result(
    Workspace* workspace,
    BufferId buffer,
    u64 offset,
    bool notify,
    bool* out_jumped
);

/**
 * jumps to a buffer and byte offset, recording jump history and publishing refusal messages.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer destination buffer identifier.
 * @param offset requested byte offset, clamped to the buffer length.
 * @return navigation status; handled no-ops return success.
 */
[[nodiscard]] ExecStatus lcmd_jump_buffer(Workspace* workspace, BufferId buffer, u64 offset);

/**
 * opens a file if needed and jumps to the requested byte offset while recording jump history.
 *
 * @param workspace active workspace, must not be null.
 * @param frame frame scratch arena used for path resolution, must not be null.
 * @param path file path slice to open and navigate to.
 * @param offset requested byte offset, clamped to the buffer length.
 * @return navigation status; non-OOM open errors set a status message and return success.
 */
[[nodiscard]] ExecStatus lcmd_jump_path(
    Workspace* workspace,
    Arena* frame,
    ByteSlice path,
    u64 offset
);

/**
 * steps backward or forward in the workspace jump list and moves the focused view cursor.
 *
 * @param workspace active workspace, must not be null.
 * @param forward true to step to a newer jump, false to step to an older jump.
 * @return success on completion or when blocked at a boundary, or an allocation error.
 */
[[nodiscard]] ExecStatus lcmd_jump_step(Workspace* workspace, bool forward);
