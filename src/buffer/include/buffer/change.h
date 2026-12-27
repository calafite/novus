/*
 * author: Walter Linhares
 * created: 2026-09-10
 * modified: 2026-12-27
 */
#pragma once

#include "core/mem.h"
#include "core/types.h"

#include <stdint.h>

typedef enum : uint8_t {
    ASSOC_BEFORE = 0,
    ASSOC_AFTER = 1,
} PosAssoc;

typedef struct {
    uint64_t pos;
    uint64_t deleted_len;
    uint64_t inserted_len;
} Change;

typedef struct ChangeSet {
    HeapBuf buf;
    HeapBuf prefix_new_pos;
} ChangeSet;

void change_set_init(ChangeSet* cs);
void change_set_clear(ChangeSet* cs);
void change_set_destroy(ChangeSet* cs);
uint64_t change_set_count(const ChangeSet* cs);
const Change* change_set_items(const ChangeSet* cs);
[[nodiscard]] ExecStatus change_set_clone(const ChangeSet* src, ChangeSet* dst);
[[nodiscard]] ExecStatus change_set_record_open(
    ChangeSet* cs,
    uint64_t cur_pos,
    uint64_t deleted_len,
    uint64_t inserted_len
);
[[nodiscard]] ExecStatus change_set_invert(const ChangeSet* cs, ChangeSet* out_inv);
uint64_t change_map_pos(const ChangeSet* cs, uint64_t pos, PosAssoc assoc);
uint64_t change_map_pos_inverse(const ChangeSet* cs, uint64_t pos, PosAssoc assoc);
void change_map_positions(const ChangeSet* cs, uint64_t* positions, uint64_t count, PosAssoc assoc);

typedef struct {
    const ChangeSet* cs;
    uint64_t idx;
    uint64_t last_pos;
    bool inverse;
} ChangeCursor;

void change_cursor_init(ChangeCursor* cur, const ChangeSet* cs, bool inverse);
uint64_t change_cursor_map(ChangeCursor* cur, uint64_t pos, PosAssoc assoc);
