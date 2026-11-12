#include "selection/selection.h"

#include "buffer/change.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t VARINT_MAX_BYTES = 10;
constexpr uint64_t BLOB_MIN_SEL_BYTES = 2;
constexpr uint64_t POSITION_LIMIT = UINT64_MAX >> 1;

typedef struct {
    Selection sel;
    uint64_t order;
} SortEntry;

typedef struct {
    uint64_t start;
    uint64_t end;
    uint64_t dir_end;
    bool dir_set;
    bool dir_forward;
    bool has_primary;
    bool primary_directed;
    bool primary_forward;
} Group;

void sel_set_init(SelectionSet* set) {
    assert(set != nullptr);
    heap_buf_init(&set->items);
    set->primary = 0;
}

void sel_set_clear(SelectionSet* set) {
    assert(set != nullptr);
    set->items.len = 0;
    set->primary = 0;
}

void sel_set_destroy(SelectionSet* set) {
    assert(set != nullptr);
    heap_buf_destroy(&set->items);
    set->primary = 0;
}

uint64_t sel_set_count(const SelectionSet* set) {
    assert(set != nullptr);
    return set->items.len / (uint64_t)sizeof(Selection);
}

const Selection* sel_set_items(const SelectionSet* set) {
    assert(set != nullptr);
    return (const Selection*)set->items.data;
}

Selection* sel_set_items_mut(SelectionSet* set) {
    assert(set != nullptr);
    return (Selection*)set->items.data;
}

Selection sel_set_primary(const SelectionSet* set) {
    assert(sel_set_count(set) > 0);
    assert(set->primary < sel_set_count(set));
    return sel_set_items(set)[set->primary];
}

void sel_set_set_primary(SelectionSet* set, uint64_t index) {
    assert(index < sel_set_count(set));
    set->primary = index;
}

[[nodiscard]] ExecStatus sel_set_push(SelectionSet* set, Selection sel) {
    assert(set != nullptr);
    return heap_buf_append(&set->items, &sel, (uint64_t)sizeof(Selection));
}

[[nodiscard]] ExecStatus sel_set_assign_single(SelectionSet* set, Selection sel) {
    assert(set != nullptr);
    sel_set_clear(set);
    return sel_set_push(set, sel);
}

[[nodiscard]] ExecStatus sel_set_clone(const SelectionSet* src, SelectionSet* dst) {
    assert(src != nullptr);
    assert(dst != nullptr);
    sel_set_clear(dst);
    ExecStatus st = heap_buf_append(&dst->items, src->items.data, src->items.len);
    if (st != STATUS_OK) {
        return st;
    }
    dst->primary = src->primary;
    return STATUS_OK;
}

bool sel_set_equal(const SelectionSet* a, const SelectionSet* b) {
    assert(a != nullptr);
    assert(b != nullptr);
    uint64_t count = sel_set_count(a);
    if (count != sel_set_count(b) || a->primary != b->primary) {
        return false;
    }
    const Selection* ia = sel_set_items(a);
    const Selection* ib = sel_set_items(b);
    for (uint64_t i = 0; i < count; i += 1) {
        if (ia[i].anchor != ib[i].anchor || ia[i].head != ib[i].head) {
            return false;
        }
    }
    return true;
}

static bool entry_precedes(Selection a, Selection b) {
    uint64_t sa = sel_start(a);
    uint64_t sb = sel_start(b);
    return sa < sb || (sa == sb && sel_end(a) < sel_end(b));
}

bool sel_set_is_normalized(const SelectionSet* set) {
    assert(set != nullptr);
    uint64_t count = sel_set_count(set);
    if (count == 0) {
        return set->primary == 0;
    }
    if (set->primary >= count) {
        return false;
    }
    const Selection* items = sel_set_items(set);
    for (uint64_t i = 1; i < count; i += 1) {
        uint64_t prev_end = sel_end(items[i - 1]);
        uint64_t start = sel_start(items[i]);
        if (start < prev_end) {
            return false;
        }
        if (start == prev_end && sel_is_empty(items[i]) && sel_is_empty(items[i - 1])) {
            return false;
        }
    }
    return true;
}

static bool is_sorted(const Selection* items, uint64_t count) {
    for (uint64_t i = 1; i < count; i += 1) {
        if (entry_precedes(items[i], items[i - 1])) {
            return false;
        }
    }
    return true;
}

static ExecStatus stable_sort(SelectionSet* set) {
    uint64_t count = sel_set_count(set);
    constexpr uint64_t INLINE_COUNT = 32;
    SortEntry inline_buf[INLINE_COUNT * 2] = { 0 };
    HeapBuf scratch = { 0 };
    heap_buf_init(&scratch);
    SortEntry* src = inline_buf;
    SortEntry* dst = nullptr;
    if (count <= INLINE_COUNT) {
        dst = inline_buf + count;
    } else {
        ExecStatus st = heap_buf_resize(&scratch, 2 * count * (uint64_t)sizeof(SortEntry));
        if (st != STATUS_OK) {
            heap_buf_destroy(&scratch);
            return st;
        }
        src = (SortEntry*)scratch.data;
        dst = src + count;
    }
    Selection* items = sel_set_items_mut(set);
    for (uint64_t i = 0; i < count; i += 1) {
        src[i] = (SortEntry){ .sel = items[i], .order = i };
    }
    for (uint64_t width = 1; width < count; width *= 2) {
        for (uint64_t lo = 0; lo < count; lo += 2 * width) {
            uint64_t mid = min_u64(lo + width, count);
            uint64_t hi = min_u64(lo + 2 * width, count);
            uint64_t l = lo;
            uint64_t r = mid;
            uint64_t out = lo;
            while (l < mid && r < hi) {
                if (entry_precedes(src[r].sel, src[l].sel)) {
                    dst[out] = src[r];
                    r += 1;
                } else {
                    dst[out] = src[l];
                    l += 1;
                }
                out += 1;
            }
            while (l < mid) {
                dst[out] = src[l];
                l += 1;
                out += 1;
            }
            while (r < hi) {
                dst[out] = src[r];
                r += 1;
                out += 1;
            }
        }
        SortEntry* swap = src;
        src = dst;
        dst = swap;
    }
    for (uint64_t i = 0; i < count; i += 1) {
        items[i] = src[i].sel;
    }
    for (uint64_t i = 0; i < count; i += 1) {
        if (src[i].order == set->primary) {
            set->primary = i;
            break;
        }
    }
    heap_buf_destroy(&scratch);
    return STATUS_OK;
}

static Group group_open(Selection sel, bool is_primary) {
    bool directed = !sel_is_empty(sel);
    return (Group){
        .start = sel_start(sel),
        .end = sel_end(sel),
        .dir_end = sel_end(sel),
        .dir_set = directed,
        .dir_forward = sel_is_forward(sel),
        .has_primary = is_primary,
        .primary_directed = is_primary && directed,
        .primary_forward = sel_is_forward(sel),
    };
}

static bool group_accepts(const Group* g, Selection sel) {
    uint64_t start = sel_start(sel);
    if (start < g->end) {
        return true;
    }
    return start == g->end && sel_is_empty(sel) && g->start == g->end;
}

static void group_absorb(Group* g, Selection sel, bool is_primary) {
    uint64_t end = sel_end(sel);
    bool directed = !sel_is_empty(sel);
    if (directed && (!g->dir_set || end >= g->dir_end)) {
        g->dir_set = true;
        g->dir_end = end;
        g->dir_forward = sel_is_forward(sel);
    }
    if (is_primary) {
        g->has_primary = true;
        g->primary_directed = directed;
        g->primary_forward = sel_is_forward(sel);
    }
    g->end = max_u64(g->end, end);
}

static Selection group_close(const Group* g) {
    bool forward = true;
    if (g->primary_directed) {
        forward = g->primary_forward;
    } else if (g->dir_set) {
        forward = g->dir_forward;
    }
    return sel_from_range(g->start, g->end, forward);
}

[[nodiscard]] ExecStatus sel_set_normalize(SelectionSet* set) {
    assert(set != nullptr);
    uint64_t count = sel_set_count(set);
    if (count == 0) {
        set->primary = 0;
        return STATUS_OK;
    }
    assert(set->primary < count);
    Selection* items = sel_set_items_mut(set);
    if (!is_sorted(items, count)) {
        ExecStatus st = stable_sort(set);
        if (st != STATUS_OK) {
            return st;
        }
    }

    uint64_t old_primary = set->primary;
    uint64_t new_primary = 0;
    uint64_t write = 0;
    Group group = group_open(items[0], old_primary == 0);
    bool group_has_primary = old_primary == 0;
    for (uint64_t read = 1; read < count; read += 1) {
        Selection sel = items[read];
        bool is_primary = read == old_primary;
        if (group_accepts(&group, sel)) {
            group_absorb(&group, sel, is_primary);
            group_has_primary = group_has_primary || is_primary;
            continue;
        }
        if (group_has_primary) {
            new_primary = write;
        }
        items[write] = group_close(&group);
        write += 1;
        group = group_open(sel, is_primary);
        group_has_primary = is_primary;
    }
    if (group_has_primary) {
        new_primary = write;
    }
    items[write] = group_close(&group);
    write += 1;
    set->items.len = write * (uint64_t)sizeof(Selection);
    set->primary = new_primary;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus sel_set_clamp(SelectionSet* set, uint64_t limit) {
    assert(set != nullptr);
    uint64_t count = sel_set_count(set);
    Selection* items = sel_set_items_mut(set);
    for (uint64_t i = 0; i < count; i += 1) {
        items[i].anchor = min_u64(items[i].anchor, limit);
        items[i].head = min_u64(items[i].head, limit);
    }
    return sel_set_normalize(set);
}

[[nodiscard]] ExecStatus sel_set_map(
    SelectionSet* set,
    const ChangeSet* changes,
    SelMapDir dir,
    PosAssoc point_assoc
) {
    assert(set != nullptr);
    assert(changes != nullptr);
    assert(sel_set_is_normalized(set));
    uint64_t count = sel_set_count(set);
    if (count == 0 || change_set_count(changes) == 0) {
        return STATUS_OK;
    }
    ChangeCursor cursor = { 0 };
    change_cursor_init(&cursor, changes, dir == SEL_MAP_INVERSE);
    Selection* items = sel_set_items_mut(set);
    for (uint64_t i = 0; i < count; i += 1) {
        Selection sel = items[i];
        if (sel_is_empty(sel)) {
            items[i] = sel_point(change_cursor_map(&cursor, sel.head, point_assoc));
            continue;
        }
        uint64_t start = change_cursor_map(&cursor, sel_start(sel), ASSOC_AFTER);
        uint64_t end = change_cursor_map(&cursor, sel_end(sel), ASSOC_BEFORE);
        items[i] = sel_from_range(
            min_u64(start, end),
            max_u64(start, end),
            sel_is_forward(sel)
        );
    }
    return sel_set_normalize(set);
}

static ExecStatus put_varint(HeapBuf* out, uint64_t value) {
    uint8_t bytes[VARINT_MAX_BYTES];
    uint64_t n = 0;
    while (value >= 0x80U) {
        bytes[n] = u8_from_u64((value & 0x7FU) | 0x80U);
        n += 1;
        value >>= 7U;
    }
    bytes[n] = u8_from_u64(value);
    n += 1;
    return heap_buf_append(out, bytes, n);
}

static bool get_varint(ByteSlice blob, uint64_t* cursor, uint64_t* out) {
    uint64_t value = 0;
    for (uint64_t i = 0; i < VARINT_MAX_BYTES; i += 1) {
        if (*cursor >= blob.len) {
            return false;
        }
        uint8_t byte = blob.ptr[*cursor];
        *cursor += 1;
        uint64_t payload = byte & 0x7FU;
        if (i == VARINT_MAX_BYTES - 1 && payload > 1U) {
            return false;
        }
        value |= payload << (7U * i);
        if ((byte & 0x80U) == 0) {
            if (byte == 0 && i > 0) {
                return false;
            }
            *out = value;
            return true;
        }
    }
    return false;
}

[[nodiscard]] ExecStatus sel_set_encode(const SelectionSet* set, HeapBuf* out) {
    assert(set != nullptr);
    assert(out != nullptr);
    assert(sel_set_is_normalized(set));
    uint64_t count = sel_set_count(set);
    const Selection* items = sel_set_items(set);
    uint8_t version = SEL_BLOB_VERSION;
    ExecStatus st = heap_buf_append(out, &version, 1);
    if (st == STATUS_OK) {
        st = put_varint(out, count);
    }
    if (st == STATUS_OK) {
        st = put_varint(out, set->primary);
    }
    uint64_t prev_end = 0;
    for (uint64_t i = 0; i < count && st == STATUS_OK; i += 1) {
        uint64_t start = sel_start(items[i]);
        uint64_t len = sel_len(items[i]);
        assert(sel_end(items[i]) <= POSITION_LIMIT);
        uint64_t backward = !sel_is_empty(items[i]) && !sel_is_forward(items[i]) ? 1U : 0U;
        st = put_varint(out, start - prev_end);
        if (st == STATUS_OK) {
            st = put_varint(out, (len << 1U) | backward);
        }
        prev_end = sel_end(items[i]);
    }
    return st;
}

[[nodiscard]] ExecStatus sel_set_decode(SelectionSet* set, ByteSlice blob) {
    assert(set != nullptr);
    sel_set_clear(set);
    if (blob.len == 0 || blob.ptr[0] != SEL_BLOB_VERSION) {
        return STATUS_ERR_INVALID;
    }
    uint64_t cursor = 1;
    uint64_t count = 0;
    uint64_t primary = 0;
    if (!get_varint(blob, &cursor, &count) || !get_varint(blob, &cursor, &primary)) {
        return STATUS_ERR_INVALID;
    }
    if (count > (blob.len - cursor) / BLOB_MIN_SEL_BYTES) {
        return STATUS_ERR_INVALID;
    }
    if (count == 0 ? primary != 0 : primary >= count) {
        return STATUS_ERR_INVALID;
    }
    ExecStatus st = heap_buf_reserve(&set->items, count * (uint64_t)sizeof(Selection));
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t prev_end = 0;
    for (uint64_t i = 0; i < count; i += 1) {
        uint64_t gap = 0;
        uint64_t packed = 0;
        if (!get_varint(blob, &cursor, &gap) || !get_varint(blob, &cursor, &packed)) {
            sel_set_clear(set);
            return STATUS_ERR_INVALID;
        }
        uint64_t len = packed >> 1U;
        if (gap > POSITION_LIMIT - prev_end || len > POSITION_LIMIT - prev_end - gap) {
            sel_set_clear(set);
            return STATUS_ERR_INVALID;
        }
        uint64_t start = prev_end + gap;
        st = sel_set_push(set, sel_from_range(start, start + len, (packed & 1U) == 0));
        if (st != STATUS_OK) {
            sel_set_clear(set);
            return st;
        }
        prev_end = start + len;
    }
    if (cursor != blob.len) {
        sel_set_clear(set);
        return STATUS_ERR_INVALID;
    }
    set->primary = primary;
    if (!sel_set_is_normalized(set)) {
        sel_set_clear(set);
        return STATUS_ERR_INVALID;
    }
    return STATUS_OK;
}
