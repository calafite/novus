/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-12
 */

#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"

#include <stdint.h>

/*
 * the rc directives and ex commands of the language server client. each takes the already
 * tokenized arguments after the command name. a recoverable problem sets the status message and
 * yields STATUS_ERR_INVALID; only STATUS_ERR_OOM is not recoverable.
 *
 *   lsp <language> <command...>       the server command, run through /bin/sh -c
 *   lsp_root <language> <marker...>   files or directories that mark a project root
 *   lsp-restart [language]
 *   lsp-stop [language]
 *   lsp-info                          opens a scratch buffer describing servers and the buffer
 */
[[nodiscard]] ExecStatus lcmd_lsp(Workspace* ws, const ByteSlice* args, uint32_t argc);
[[nodiscard]] ExecStatus lcmd_lsp_root(Workspace* ws, const ByteSlice* args, uint32_t argc);
[[nodiscard]] ExecStatus lcmd_restart(Workspace* ws, const ByteSlice* args, uint32_t argc);
[[nodiscard]] ExecStatus lcmd_stop(Workspace* ws, const ByteSlice* args, uint32_t argc);
[[nodiscard]] ExecStatus lcmd_info(Workspace* ws, const ByteSlice* args, uint32_t argc);

/* moves the focused view's cursor to the next or previous diagnostic, wrapping. */
[[nodiscard]] ExecStatus lcmd_diag_goto(Workspace* ws, bool forward);

/* sets the cursor of the focused view to pos and clears the other selections. */
[[nodiscard]] ExecStatus lcmd_jump_to(Workspace* ws, uint64_t pos);

/*
 * jumps for navigation: each records where it left from so ctrl-o returns. lcmd_jump_path opens
 * the file when needed. a jump is refused while an insert group is open. callers may suppress the
 * status message for speculative navigation.
 */
[[nodiscard]] ExecStatus lcmd_jump_buffer_result(
    Workspace* ws,
    BufferId buffer,
    uint64_t pos,
    bool notify,
    bool* out_jumped
);
[[nodiscard]] ExecStatus lcmd_jump_buffer(Workspace* ws, BufferId buffer, uint64_t pos);
[[nodiscard]] ExecStatus lcmd_jump_path(Workspace* ws, Arena* frame, ByteSlice path, uint64_t pos);

/* ctrl-o and ctrl-i: the previous or next place in the jump list, remapped through edits. */
[[nodiscard]] ExecStatus lcmd_jump_step(Workspace* ws, bool forward);
