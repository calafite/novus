/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-28
 */
#include "editor/relex.h"

#include "core/fs.h"
#include "core/types.h"
#include "workspace_internal.h"
#include "grammar/parse.h"
#include "syntax/syntax.h"

#include <assert.h>

/**
 * reports whether a buffer slot has pending incremental syntax lexing or
 * Tree-sitter parsing work.
 *
 * @param slot buffer slot to inspect, must not be null.
 * @return true when either syntax or grammar work remains.
 */
[[nodiscard]] static bool slot_has_work(const BufferSlot* slot) {
    assert(slot != nullptr);

    return syntax_has_work(slot->syntax) || grammar_parse_has_work(slot->gparse);
}

/**
 * computes an absolute monotonic deadline from a relative time budget,
 * returning zero when no deadline applies.
 *
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param budget_ns relative budget in nanoseconds, or maximum unsigned value
 * for no deadline.
 * @return absolute monotonic deadline in nanoseconds, or zero if unbounded.
 */
[[nodiscard]] static u64 compute_deadline(u64 now_ns, u64 budget_ns) {
    if (budget_ns == UINT64_MAX) {
        return 0;
    }
    if (budget_ns > UINT64_MAX - now_ns) {
        return UINT64_MAX;
    }
    return now_ns + budget_ns;
}

/**
 * reports whether any open buffer has pending incremental lexing or Tree-sitter
 * parse work.
 *
 * @param workspace workspace to inspect, must not be null.
 * @return true when at least one buffer needs syntax or grammar work.
 */
[[nodiscard]] bool editor_has_syntax_work(const Workspace* workspace) {
    assert(workspace != nullptr);

    for (BufferId id = ws_buffer_next_id(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(workspace, id)) {
        if (slot_has_work(ws_buffer_const(workspace, id))) {
            return true;
        }
    }
    return false;
}

/**
 * advances incremental lexing and Tree-sitter parsing across open buffers
 * until all pending work finishes or the time budget expires.
 *
 * @param workspace workspace owning the open buffers, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param budget_ns time budget in nanoseconds, or maximum unsigned value for
 * no deadline.
 * @return success on completion, or the first syntax or parse error.
 */
[[nodiscard]] ExecStatus editor_run_syntax(Workspace* workspace, u64 now_ns, u64 budget_ns) {
    assert(workspace != nullptr);

    const u64 deadline = compute_deadline(now_ns, budget_ns);
    const SyntaxBudget budget = { .max_lines = workspace->syntax_step_lines,
                                  .deadline_ns = deadline };
    for (BufferId id = ws_buffer_next_id(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(workspace, id)) {
        BufferSlot* slot = ws_buffer(workspace, id);
        if (!slot_has_work(slot)) {
            continue;
        }
        ExecStatus status = syntax_advance(slot->syntax, slot->buf, budget);
        if (status != STATUS_OK) {
            return status;
        }
        status = grammar_parse_advance(slot->gparse, slot->buf, deadline);
        if (status != STATUS_OK) {
            return status;
        }
        const bool budget_spent = deadline != 0 && fs_monotonic_ns() >= deadline;
        if (budget_spent) {
            break;
        }
    }
    return STATUS_OK;
}
