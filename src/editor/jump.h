#pragma once

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t JUMPS_MAX = 100;

typedef struct {
    uint64_t pos;
    uint32_t buffer;
} JumpEntry;

/*
 * The places jumps left from and arrived at, as a line like a browser history: entries[cur] is
 * where the cursor is now (its position is refreshed whenever the cursor leaves it), earlier
 * entries are what Ctrl-o steps back to and later ones what Ctrl-i returns to. A new jump drops
 * everything after cur. Positions of a buffer follow its changes; a closed buffer's entries are
 * dropped. buffer is a BufferId's raw value.
 */
typedef struct {
    HeapBuf entries;
    uint64_t cur;
} JumpList;

void jumps_init(JumpList* jl);
void jumps_destroy(JumpList* jl);
uint64_t jumps_count(const JumpList* jl);
const JumpEntry* jumps_items(const JumpList* jl);

[[nodiscard]] ExecStatus jumps_leave(JumpList* jl, JumpEntry from, JumpEntry to);

/* Moves cur one entry and yields it; false at either end. current replaces the entry left. */
bool jumps_step(JumpList* jl, bool forward, JumpEntry current, JumpEntry* out);

void jumps_map(JumpList* jl, uint32_t buffer, const ChangeSet* changes);
void jumps_map_steps(
    JumpList* jl,
    uint32_t buffer,
    const UndoTree* undo,
    const UndoStep* steps,
    uint64_t count
);
void jumps_forget(JumpList* jl, uint32_t buffer);
