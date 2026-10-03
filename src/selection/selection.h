#pragma once

#include "buffer/change.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

typedef struct {
    uint64_t anchor;
    uint64_t head;
} Selection;

typedef struct {
    HeapBuf items;
    uint64_t primary;
} SelectionSet;

typedef enum : uint8_t {
    SEL_MAP_FORWARD = 0,
    SEL_MAP_INVERSE = 1,
} SelMapDir;

constexpr uint8_t SEL_BLOB_VERSION = 1;

static inline uint64_t sel_start(Selection s) {
    return s.anchor < s.head ? s.anchor : s.head;
}

static inline uint64_t sel_end(Selection s) {
    return s.anchor < s.head ? s.head : s.anchor;
}

static inline uint64_t sel_len(Selection s) {
    return sel_end(s) - sel_start(s);
}

static inline bool sel_is_empty(Selection s) {
    return s.anchor == s.head;
}

static inline bool sel_is_forward(Selection s) {
    return s.head >= s.anchor;
}

static inline Selection sel_point(uint64_t pos) {
    return (Selection){ .anchor = pos, .head = pos };
}

static inline Selection sel_from_range(uint64_t start, uint64_t end, bool forward) {
    return forward ? (Selection){ .anchor = start, .head = end }
                   : (Selection){ .anchor = end, .head = start };
}

void sel_set_init(SelectionSet* set);
void sel_set_clear(SelectionSet* set);
void sel_set_destroy(SelectionSet* set);
uint64_t sel_set_count(const SelectionSet* set);
const Selection* sel_set_items(const SelectionSet* set);
Selection* sel_set_items_mut(SelectionSet* set);
Selection sel_set_primary(const SelectionSet* set);
void sel_set_set_primary(SelectionSet* set, uint64_t index);
[[nodiscard]] ExecStatus sel_set_push(SelectionSet* set, Selection sel);
[[nodiscard]] ExecStatus sel_set_assign_single(SelectionSet* set, Selection sel);
[[nodiscard]] ExecStatus sel_set_clone(const SelectionSet* src, SelectionSet* dst);
bool sel_set_equal(const SelectionSet* a, const SelectionSet* b);

bool sel_set_is_normalized(const SelectionSet* set);
/*
 * Sorts by (start, end), then merges. Two selections merge when the later one starts before the
 * earlier one ends, or when both are identical zero-width points. A zero-width point strictly
 * inside a range is absorbed; a point touching a range end or start stays separate, as do
 * adjacent ranges. The merged selection keeps the primary's direction when the primary is in the
 * group and non-empty, otherwise the direction of the constituent reaching furthest right (later
 * one on ties). The primary index follows the group containing the old primary.
 */
[[nodiscard]] ExecStatus sel_set_normalize(SelectionSet* set);
[[nodiscard]] ExecStatus sel_set_clamp(SelectionSet* set, uint64_t limit);

/*
 * Non-empty selections map their start with ASSOC_AFTER and their end with ASSOC_BEFORE, so text
 * inserted at either boundary stays outside; if both ends land inside one replaced region the
 * selection covers its replacement. Zero-width selections use point_assoc. Direction is kept.
 * Runs in O(k + c) via a monotone change cursor, then re-normalizes.
 */
[[nodiscard]] ExecStatus sel_set_map(
    SelectionSet* set,
    const ChangeSet* changes,
    SelMapDir dir,
    PosAssoc point_assoc
);

/*
 * Blob: version byte, varint count, varint primary, then per selection varint gap from the
 * previous end and varint (len << 1 | backward). The set must be normalized.
 */
[[nodiscard]] ExecStatus sel_set_encode(const SelectionSet* set, HeapBuf* out);
[[nodiscard]] ExecStatus sel_set_decode(SelectionSet* set, ByteSlice blob);
