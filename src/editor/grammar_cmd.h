#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"

#include <stdint.h>

/*
 * The rc directives of user-configured grammars. Each takes the already tokenized arguments
 * after the command name. A recoverable problem (bad path, missing symbol, ABI mismatch, query
 * error, wrong usage) sets the status message and yields STATUS_ERR_INVALID; only STATUS_ERR_OOM
 * is not recoverable.
 *
 *   language <name> [ext <ext...>] [name <filename...>] [shebang <interp...>]
 *   grammar <lang> <path-to-.so>
 *   highlights <lang> <path>
 */
[[nodiscard]] ExecStatus gcmd_language(
    Workspace* ws,
    const ByteSlice* args,
    uint32_t argc
);
[[nodiscard]] ExecStatus gcmd_grammar(
    Workspace* ws,
    Arena* scratch,
    const ByteSlice* args,
    uint32_t argc
);
[[nodiscard]] ExecStatus gcmd_highlights(
    Workspace* ws,
    Arena* scratch,
    const ByteSlice* args,
    uint32_t argc
);
