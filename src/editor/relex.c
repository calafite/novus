#include "editor/relex.h"

#include "core/fs.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "grammar/parse.h"
#include "syntax/syntax.h"

#include <assert.h>
#include <stdint.h>

bool editor_has_syntax_work(const Workspace* ws) {
    assert(ws != nullptr);
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const BufferSlot* slot = ws_buffer_const(ws, id);
        if (syntax_has_work(&slot->syntax) || gparse_has_work(&slot->gparse)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] ExecStatus editor_run_syntax(Workspace* ws, uint64_t now_ns, uint64_t budget_ns) {
    assert(ws != nullptr);
    uint64_t deadline = 0;
    if (budget_ns != UINT64_MAX) {
        deadline = budget_ns > UINT64_MAX - now_ns ? UINT64_MAX : now_ns + budget_ns;
    }
    SyntaxBudget budget = { .max_lines = ws->syntax_step_lines, .deadline_ns = deadline };
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        BufferSlot* slot = ws_buffer(ws, id);
        if (!syntax_has_work(&slot->syntax) && !gparse_has_work(&slot->gparse)) {
            continue;
        }
        ExecStatus st = syntax_advance(&slot->syntax, &slot->buf, budget);
        if (st == STATUS_OK) {
            st = gparse_advance(&slot->gparse, &slot->buf, deadline);
        }
        if (st != STATUS_OK) {
            return st;
        }
        if (deadline != 0 && fs_monotonic_ns() >= deadline) {
            break;
        }
    }
    return STATUS_OK;
}
