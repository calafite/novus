/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-12
 */
#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"

#include <stdint.h>

/*
 * the rc directives of user-configured grammars. each takes the already tokenized arguments
 * after the command name. a recoverable problem (bad path, missing symbol, ABI mismatch, query
 * error, wrong usage) sets the status message and yields STATUS_ERR_INVALID; only STATUS_ERR_OOM
 * is not recoverable.
 *
 *   language <name> [ext <ext...>] [name <filename...>] [shebang <interp...>]
 *   grammar <lang> <path-to-.so>
 *   highlights <lang> <path>
 */
[[nodiscard]] ExecStatus gcmd_language(Workspace* ws, const ByteSlice* args, uint32_t argc);
/*
 * purpose: open a report derived from the built-in lexer and grammar catalogs.
 * invariants: names shared by the catalogs are presented once.
 * algorithm: delegate report creation and focus the resulting scratch buffer.
 * params: ws is the active workspace.
 * returns: success or a recoverable allocation or buffer-edit failure.
 */
[[nodiscard]] ExecStatus gcmd_languages(Workspace* ws);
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
[[nodiscard]] ExecStatus gcmd_apply_spec_rules(
    Workspace* ws,
    GrammarId id,
    const GrammarSpec* spec
);
[[nodiscard]] ExecStatus gcmd_load_installed(
    Workspace* ws,
    Arena* scratch,
    GrammarId id,
    ByteSlice so_path,
    ByteSlice default_hl_path,
    bool report_warnings
);
