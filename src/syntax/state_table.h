#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

/*
 * A line state is a handle into a StateTable. Handle 0 is the empty record, the state every
 * lexer starts a file in. Equal records intern to equal handles, so comparing two states is an
 * integer comparison.
 */
typedef struct {
    uint32_t raw;
} LineState;

constexpr LineState LINE_STATE_DEFAULT = { .raw = 0 };

constexpr uint32_t STATE_RECORD_MAX = 64;
constexpr uint32_t STATE_TABLE_MAX_RECORDS = 1U << 16;

static inline bool line_state_eq(LineState a, LineState b) {
    return a.raw == b.raw;
}

typedef struct {
    uint32_t off;
    uint32_t len;
    uint32_t hash;
} StateEntry;

/* Handle h >= 1 names entries[h - 1]; slots is an open-addressing index of handles. */
typedef struct {
    HeapBuf entries;
    HeapBuf bytes;
    HeapBuf slots;
} StateTable;

void state_table_init(StateTable* table);
void state_table_destroy(StateTable* table);
void state_table_clear(StateTable* table);

uint32_t state_table_count(const StateTable* table);

/*
 * STATUS_ERR_OVERFLOW means the record is longer than STATE_RECORD_MAX or the table holds
 * STATE_TABLE_MAX_RECORDS records; *out is then LINE_STATE_DEFAULT.
 */
[[nodiscard]] ExecStatus state_table_intern(StateTable* table, ByteSlice record, LineState* out);
ByteSlice state_table_get(const StateTable* table, LineState state);
