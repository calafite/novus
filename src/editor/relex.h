#pragma once

#include "core/types.h"
#include "editor/workspace.h"

#include <stdint.h>

/*
 * Background re-lexing is driven beside the single user Job slot, not through it: it never
 * competes with a search for the slot, Ctrl+c does not cancel it and it has no result to apply.
 * The host calls editor_run_syntax once per loop iteration while editor_has_syntax_work holds;
 * each call advances every buffer whose lexer cache is behind what it was asked to cover,
 * stopping when budget_ns (UINT64_MAX for none) is spent. ws->syntax_step_lines additionally
 * caps the lines one buffer lexes per call. A buffer highlighted by a tree-sitter grammar is
 * advanced the same way: its parse halts at the deadline and resumes on the next call.
 */
bool editor_has_syntax_work(const Workspace* ws);
[[nodiscard]] ExecStatus editor_run_syntax(Workspace* ws, uint64_t now_ns, uint64_t budget_ns);
