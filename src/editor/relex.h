/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-10
 */
#pragma once

#include "core/types.h"
#include "editor/workspace.h"

#include <stdint.h>

/**
 * reports whether any open buffer has pending incremental lexing or Tree-sitter
 * parse work. background re-lexing runs independently of the user job slot so
 * it never blocks or gets cancelled by foreground search or structural edits.
 *
 * @param ws workspace to inspect, must not be null.
 * @return true when at least one buffer needs syntax or grammar work.
 */
[[nodiscard]] bool editor_has_syntax_work(const Workspace* ws);

/**
 * advances incremental lexing and Tree-sitter parsing across open buffers
 * with pending work, stopping once the time budget expires.
 *
 * @param ws workspace owning the open buffers, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param budget_ns time budget in nanoseconds, or maximum unsigned value for
 * no deadline.
 * @return success on completion, or the first syntax or parse error.
 */
[[nodiscard]] ExecStatus editor_run_syntax(Workspace* ws, uint64_t now_ns, uint64_t budget_ns);
