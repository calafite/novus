#include "editor/jump.h"

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/types.h"

#include <stdint.h>

static JumpEntry* entries_mut(JumpList* jl) {
    return (JumpEntry*)jl->entries.data;
}

void jumps_init(JumpList* jl) {
    *jl = (JumpList){ 0 };
    heap_buf_init(&jl->entries);
}

void jumps_destroy(JumpList* jl) {
    heap_buf_destroy(&jl->entries);
    jl->cur = 0;
}

uint64_t jumps_count(const JumpList* jl) {
    return jl->entries.len / (uint64_t)sizeof(JumpEntry);
}

const JumpEntry* jumps_items(const JumpList* jl) {
    return (const JumpEntry*)jl->entries.data;
}

[[nodiscard]] ExecStatus jumps_leave(JumpList* jl, JumpEntry from, JumpEntry to) {
    uint64_t count = jumps_count(jl);
    if (count == 0) {
        ExecStatus st = heap_buf_append(&jl->entries, &from, (uint64_t)sizeof(from));
        if (st != STATUS_OK) {
            return st;
        }
        jl->cur = 0;
    } else {
        entries_mut(jl)[jl->cur] = from;
        jl->entries.len = (jl->cur + 1U) * (uint64_t)sizeof(JumpEntry);
    }
    ExecStatus st = heap_buf_append(&jl->entries, &to, (uint64_t)sizeof(to));
    if (st != STATUS_OK) {
        return st;
    }
    jl->cur = jumps_count(jl) - 1U;
    if (jumps_count(jl) > JUMPS_MAX) {
        core_memmove(
            jl->entries.data, jl->entries.data + sizeof(JumpEntry),
            (jumps_count(jl) - 1U) * (uint64_t)sizeof(JumpEntry)
        );
        jl->entries.len -= (uint64_t)sizeof(JumpEntry);
        jl->cur -= 1U;
    }
    return STATUS_OK;
}

bool jumps_step(JumpList* jl, bool forward, JumpEntry current, JumpEntry* out) {
    uint64_t count = jumps_count(jl);
    if (count == 0) {
        return false;
    }
    if (forward ? jl->cur + 1U >= count : jl->cur == 0) {
        return false;
    }
    entries_mut(jl)[jl->cur] = current;
    jl->cur = forward ? jl->cur + 1U : jl->cur - 1U;
    *out = entries_mut(jl)[jl->cur];
    return true;
}

void jumps_map(JumpList* jl, uint32_t buffer, const ChangeSet* changes) {
    JumpEntry* items = entries_mut(jl);
    uint64_t count = jumps_count(jl);
    for (uint64_t i = 0; i < count; i += 1U) {
        if (items[i].buffer == buffer) {
            items[i].pos = change_map_pos(changes, items[i].pos, ASSOC_BEFORE);
        }
    }
}

void jumps_map_steps(
    JumpList* jl,
    uint32_t buffer,
    const UndoTree* undo,
    const UndoStep* steps,
    uint64_t count
) {
    JumpEntry* items = entries_mut(jl);
    uint64_t total = jumps_count(jl);
    for (uint64_t i = 0; i < total; i += 1U) {
        if (items[i].buffer == buffer) {
            items[i].pos = undo_steps_map_pos(undo, steps, count, items[i].pos, ASSOC_BEFORE);
        }
    }
}

void jumps_forget(JumpList* jl, uint32_t buffer) {
    JumpEntry* items = entries_mut(jl);
    uint64_t total = jumps_count(jl);
    uint64_t kept = 0;
    uint64_t new_cur = 0;
    for (uint64_t i = 0; i < total; i += 1U) {
        if (i == jl->cur) {
            new_cur = kept;
        }
        if (items[i].buffer != buffer) {
            items[kept] = items[i];
            kept += 1U;
        }
    }
    jl->entries.len = kept * (uint64_t)sizeof(JumpEntry);
    jl->cur = kept == 0 ? 0 : min_u64(new_cur, kept - 1U);
}
