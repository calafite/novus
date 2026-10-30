#include "buffer/change.h"

#include "core/mem.h"
#include "core/types.h"

#include <assert.h>

static ExecStatus rebuild_prefix_new_pos_from(ChangeSet* cs, uint64_t start_idx) {
    uint64_t count = change_set_count(cs);
    ExecStatus st = heap_buf_resize(&cs->prefix_new_pos, count * (uint64_t)sizeof(uint64_t));
    if (st != STATUS_OK) {
        return st;
    }
    if (start_idx >= count) {
        return STATUS_OK;
    }
    const Change* items = change_set_items(cs);
    uint64_t* new_starts = (uint64_t*)cs->prefix_new_pos.data;
    uint64_t i = start_idx;
    if (i == 0) {
        new_starts[0] = items[0].pos;
        i = 1;
    }
    for (; i < count; i += 1) {
        uint64_t prev_old_end = items[i - 1].pos + items[i - 1].deleted_len;
        assert(items[i].pos >= prev_old_end);
        new_starts[i] = new_starts[i - 1]
            + items[i - 1].inserted_len
            + (items[i].pos - prev_old_end);
    }
    return STATUS_OK;
}

static ExecStatus rebuild_prefix_new_pos(ChangeSet* cs) {
    return rebuild_prefix_new_pos_from(cs, 0);
}

static uint64_t map_at_index(
    const Change* items,
    const uint64_t* new_starts,
    uint64_t idx,
    uint64_t pos,
    PosAssoc assoc
) {
    Change c = items[idx];
    uint64_t new_start = new_starts[idx];
    uint64_t c_end = c.pos + c.deleted_len;
    if (c.deleted_len == 0 && pos == c.pos) {
        return assoc == ASSOC_BEFORE ? new_start : new_start + c.inserted_len;
    }
    if (pos >= c_end) {
        return new_start + c.inserted_len + (pos - c_end);
    }
    if (pos == c.pos) {
        return new_start;
    }
    return assoc == ASSOC_BEFORE ? new_start : new_start + c.inserted_len;
}

static uint64_t map_inverse_at(
    const Change* items,
    const uint64_t* new_starts,
    uint64_t idx,
    uint64_t pos,
    PosAssoc assoc
) {
    Change inv_c = {
        .pos = new_starts[idx],
        .deleted_len = items[idx].inserted_len,
        .inserted_len = items[idx].deleted_len,
    };
    uint64_t inv_new_start = items[idx].pos;
    return map_at_index(&inv_c, &inv_new_start, 0, pos, assoc);
}

static ExecStatus record_at_tail(
    ChangeSet* cs,
    uint64_t e_start,
    uint64_t deleted_len,
    uint64_t inserted_len
) {
    uint64_t count = change_set_count(cs);
    Change* items = (Change*)cs->buf.data;
    uint64_t* new_starts = (uint64_t*)cs->prefix_new_pos.data;
    Change last = items[count - 1];
    uint64_t last_new_start = new_starts[count - 1];
    uint64_t last_cur_end = last_new_start + last.inserted_len;

    if (e_start > last_cur_end) {
        uint64_t shift_after = (last_new_start - last.pos) + last.inserted_len - last.deleted_len;
        ExecStatus st = heap_buf_resize(&cs->buf, (count + 1) * (uint64_t)sizeof(Change));
        if (st != STATUS_OK) {
            return st;
        }
        st = heap_buf_resize(&cs->prefix_new_pos, (count + 1) * (uint64_t)sizeof(uint64_t));
        if (st != STATUS_OK) {
            cs->buf.len = count * (uint64_t)sizeof(Change);
            return st;
        }
        ((Change*)cs->buf.data)[count] = (Change){
            .pos = e_start - shift_after,
            .deleted_len = deleted_len,
            .inserted_len = inserted_len,
        };
        ((uint64_t*)cs->prefix_new_pos.data)[count] = e_start;
        return STATUS_OK;
    }

    uint64_t e_end = e_start + deleted_len;
    uint64_t orig_after = e_end > last_cur_end ? e_end - last_cur_end : 0;
    uint64_t span_cur_len = max_u64(last_cur_end, e_end) - last_new_start;
    uint64_t merged_del = last.deleted_len + orig_after;
    uint64_t merged_ins = (span_cur_len - deleted_len) + inserted_len;
    if (merged_del == 0 && merged_ins == 0) {
        cs->buf.len = (count - 1) * (uint64_t)sizeof(Change);
        cs->prefix_new_pos.len = (count - 1) * (uint64_t)sizeof(uint64_t);
        return STATUS_OK;
    }
    items[count - 1].deleted_len = merged_del;
    items[count - 1].inserted_len = merged_ins;
    return STATUS_OK;
}

void change_set_init(ChangeSet* cs) {
    assert(cs != nullptr);
    heap_buf_init(&cs->buf);
    heap_buf_init(&cs->prefix_new_pos);
}

void change_set_clear(ChangeSet* cs) {
    assert(cs != nullptr);
    cs->buf.len = 0;
    cs->prefix_new_pos.len = 0;
}

void change_set_destroy(ChangeSet* cs) {
    assert(cs != nullptr);
    heap_buf_destroy(&cs->buf);
    heap_buf_destroy(&cs->prefix_new_pos);
}

uint64_t change_set_count(const ChangeSet* cs) {
    assert(cs != nullptr);
    return cs->buf.len / (uint64_t)sizeof(Change);
}

const Change* change_set_items(const ChangeSet* cs) {
    assert(cs != nullptr);
    return (const Change*)cs->buf.data;
}

[[nodiscard]] ExecStatus change_set_clone(const ChangeSet* src, ChangeSet* dst) {
    assert(src != nullptr);
    assert(dst != nullptr);
    change_set_clear(dst);
    ExecStatus st = heap_buf_append(&dst->buf, src->buf.data, src->buf.len);
    if (st != STATUS_OK) {
        return st;
    }
    st = heap_buf_append(&dst->prefix_new_pos, src->prefix_new_pos.data, src->prefix_new_pos.len);
    if (st != STATUS_OK) {
        change_set_clear(dst);
        return st;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus change_set_record_open(
    ChangeSet* cs,
    uint64_t cur_pos,
    uint64_t deleted_len,
    uint64_t inserted_len
) {
    assert(cs != nullptr);
    if (deleted_len == 0 && inserted_len == 0) {
        return STATUS_OK;
    }
    uint64_t count = change_set_count(cs);
    const Change* items = change_set_items(cs);
    const uint64_t* new_starts = (const uint64_t*)cs->prefix_new_pos.data;
    uint64_t e_start = cur_pos;
    uint64_t e_end = cur_pos + deleted_len;
    if (count > 0 && e_start >= new_starts[count - 1]) {
        return record_at_tail(cs, e_start, deleted_len, inserted_len);
    }

    uint64_t left = 0;
    uint64_t right = count;
    while (left < right) {
        uint64_t mid = left + (right - left) / 2;
        if (new_starts[mid] + items[mid].inserted_len < e_start) {
            left = mid + 1;
        } else {
            right = mid;
        }
    }

    bool has_overlap = left < count && new_starts[left] <= e_end;
    if (!has_overlap) {
        uint64_t insert_idx = left;
        uint64_t pre_pos = e_start;
        if (insert_idx > 0) {
            uint64_t prev = insert_idx - 1;
            uint64_t prev_new_end = new_starts[prev] + items[prev].inserted_len;
            uint64_t prev_old_end = items[prev].pos + items[prev].deleted_len;
            assert(e_start >= prev_new_end);
            pre_pos = prev_old_end + (e_start - prev_new_end);
        }
        Change added = {
            .pos = pre_pos,
            .deleted_len = deleted_len,
            .inserted_len = inserted_len,
        };
        ExecStatus st = heap_buf_resize(&cs->buf, (count + 1) * (uint64_t)sizeof(Change));
        if (st != STATUS_OK) {
            return st;
        }
        Change* mut = (Change*)cs->buf.data;
        if (insert_idx < count) {
            core_memmove(
                mut + insert_idx + 1,
                mut + insert_idx,
                (count - insert_idx) * (uint64_t)sizeof(Change)
            );
        }
        mut[insert_idx] = added;
        return rebuild_prefix_new_pos_from(cs, insert_idx);
    }

    uint64_t lo = left;
    uint64_t hi_lo = lo;
    uint64_t hi_hi = count;
    while (hi_lo + 1 < hi_hi) {
        uint64_t mid = hi_lo + (hi_hi - hi_lo) / 2;
        if (new_starts[mid] <= e_end) {
            hi_lo = mid;
        } else {
            hi_hi = mid;
        }
    }
    uint64_t hi = hi_lo;

    uint64_t lo_start = new_starts[lo];
    uint64_t hi_end = new_starts[hi] + items[hi].inserted_len;
    uint64_t orig_before = e_start < lo_start ? lo_start - e_start : 0;
    uint64_t orig_after = e_end > hi_end ? e_end - hi_end : 0;
    uint64_t merged_pos = items[lo].pos - orig_before;
    uint64_t merged_del = orig_before
        + ((items[hi].pos + items[hi].deleted_len) - items[lo].pos)
        + orig_after;
    uint64_t span_lo = min_u64(lo_start, e_start);
    uint64_t span_hi = max_u64(hi_end, e_end);
    uint64_t span_cur_len = span_hi - span_lo;
    uint64_t merged_ins = (span_cur_len - deleted_len) + inserted_len;

    uint64_t span_count = (hi - lo) + 1;
    Change* mut = (Change*)cs->buf.data;
    if (merged_del == 0 && merged_ins == 0) {
        if (hi + 1 < count) {
            core_memmove(
                mut + lo,
                mut + hi + 1,
                (count - (hi + 1)) * (uint64_t)sizeof(Change)
            );
        }
        cs->buf.len = (count - span_count) * (uint64_t)sizeof(Change);
        return rebuild_prefix_new_pos_from(cs, lo);
    }

    mut[lo] = (Change){
        .pos = merged_pos,
        .deleted_len = merged_del,
        .inserted_len = merged_ins,
    };
    if (span_count > 1) {
        if (hi + 1 < count) {
            core_memmove(
                mut + lo + 1,
                mut + hi + 1,
                (count - (hi + 1)) * (uint64_t)sizeof(Change)
            );
        }
        cs->buf.len = (count - (span_count - 1)) * (uint64_t)sizeof(Change);
    }
    return rebuild_prefix_new_pos_from(cs, lo);
}

[[nodiscard]] ExecStatus change_set_invert(const ChangeSet* cs, ChangeSet* out_inv) {
    assert(cs != nullptr);
    assert(out_inv != nullptr);
    uint64_t count = change_set_count(cs);
    ExecStatus st = heap_buf_resize(&out_inv->buf, count * (uint64_t)sizeof(Change));
    if (st != STATUS_OK) {
        return st;
    }
    const Change* src = change_set_items(cs);
    const uint64_t* new_starts = (const uint64_t*)cs->prefix_new_pos.data;
    Change* dst = (Change*)out_inv->buf.data;
    for (uint64_t i = 0; i < count; i += 1) {
        dst[i] = (Change){
            .pos = new_starts[i],
            .deleted_len = src[i].inserted_len,
            .inserted_len = src[i].deleted_len,
        };
    }
    return rebuild_prefix_new_pos(out_inv);
}

uint64_t change_map_pos(const ChangeSet* cs, uint64_t pos, PosAssoc assoc) {
    assert(cs != nullptr);
    uint64_t count = change_set_count(cs);
    if (count == 0) {
        return pos;
    }
    const Change* items = change_set_items(cs);
    if (pos < items[0].pos) {
        return pos;
    }
    uint64_t lo = 0;
    uint64_t hi = count;
    while (lo + 1 < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (items[mid].pos <= pos) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    const uint64_t* new_starts = (const uint64_t*)cs->prefix_new_pos.data;
    return map_at_index(items, new_starts, lo, pos, assoc);
}

uint64_t change_map_pos_inverse(const ChangeSet* cs, uint64_t pos, PosAssoc assoc) {
    assert(cs != nullptr);
    uint64_t count = change_set_count(cs);
    if (count == 0) {
        return pos;
    }
    const Change* items = change_set_items(cs);
    const uint64_t* new_starts = (const uint64_t*)cs->prefix_new_pos.data;
    if (pos < new_starts[0]) {
        return pos;
    }
    uint64_t lo = 0;
    uint64_t hi = count;
    while (lo + 1 < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (new_starts[mid] <= pos) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return map_inverse_at(items, new_starts, lo, pos, assoc);
}

void change_map_positions(
    const ChangeSet* cs,
    uint64_t* positions,
    uint64_t count,
    PosAssoc assoc
) {
    assert(cs != nullptr);
    assert(positions != nullptr || count == 0);
    uint64_t change_count = change_set_count(cs);
    if (change_count == 0 || count == 0) {
        return;
    }
    const Change* items = change_set_items(cs);
    const uint64_t* new_starts = (const uint64_t*)cs->prefix_new_pos.data;
    uint64_t c_idx = 0;
    uint64_t prev_input = 0;
    (void)prev_input;
    for (uint64_t i = 0; i < count; i += 1) {
        uint64_t p = positions[i];
        if (i > 0) {
            assert(p >= prev_input);
        }
        prev_input = p;
        while (c_idx + 1 < change_count && items[c_idx + 1].pos <= p) {
            c_idx += 1;
        }
        uint64_t mapped = p < items[0].pos
            ? p
            : map_at_index(items, new_starts, c_idx, p, assoc);
        assert(mapped == change_map_pos(cs, p, assoc));
        positions[i] = mapped;
    }
}

void change_cursor_init(ChangeCursor* cur, const ChangeSet* cs, bool inverse) {
    assert(cur != nullptr);
    assert(cs != nullptr);
    *cur = (ChangeCursor){ .cs = cs, .idx = 0, .last_pos = 0, .inverse = inverse };
}

uint64_t change_cursor_map(ChangeCursor* cur, uint64_t pos, PosAssoc assoc) {
    assert(cur != nullptr);
    assert(pos >= cur->last_pos);
    cur->last_pos = pos;
    const ChangeSet* cs = cur->cs;
    uint64_t count = change_set_count(cs);
    if (count == 0) {
        return pos;
    }
    const Change* items = change_set_items(cs);
    const uint64_t* new_starts = (const uint64_t*)cs->prefix_new_pos.data;
    if (cur->inverse) {
        if (pos < new_starts[0]) {
            return pos;
        }
        while (cur->idx + 1 < count && new_starts[cur->idx + 1] <= pos) {
            cur->idx += 1;
        }
        return map_inverse_at(items, new_starts, cur->idx, pos, assoc);
    }
    if (pos < items[0].pos) {
        return pos;
    }
    while (cur->idx + 1 < count && items[cur->idx + 1].pos <= pos) {
        cur->idx += 1;
    }
    return map_at_index(items, new_starts, cur->idx, pos, assoc);
}
