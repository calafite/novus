/*
 * author: Walter Linhares
 * created: 2026-10-04
 * modified: 2026-12-28
 */
#include "../unit/test_harness.h"
#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer_test_internal.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "selection/cursor.h"
#include "selection/edit.h"
#include "selection/selection.h"
#include "text/grapheme.h"

#include <stdint.h>

constexpr uint32_t FUZZ_SEEDS = 6;
constexpr uint32_t FUZZ_OPS_PER_SEED = 2500;
constexpr uint32_t NORMALIZE_ROUNDS = 6000;
constexpr uint32_t MAP_ROUNDS = 3000;
constexpr uint32_t BLOB_ROUNDS = 3000;
constexpr uint64_t MAX_SELS = 10;
constexpr uint64_t TEXT_SOFT_CAP = 1500;
constexpr uint64_t UNIVERSE = 48;

typedef struct {
    Selection items[MAX_SELS];
    uint64_t count;
    uint64_t primary;
} RefSet;

typedef struct {
    UndoId id;
    ByteBuffer* text;
    RefSet pre;
    RefSet post;
} Snapshot;

static uint64_t splitmix64(uint64_t* state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static uint64_t rng_range(uint64_t* rng, uint64_t bound) {
    return bound == 0 ? 0 : splitmix64(rng) % bound;
}

static void ref_to_set(const RefSet* ref, SelectionSet** out_set) {
    SelectionSet* set = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &set) == STATUS_OK);
    for (uint64_t i = 0; i < ref->count; i += 1) {
        TEST_ASSERT(sel_set_push(set, ref->items[i]) == STATUS_OK);
    }
    if (ref->count > 0) {
        sel_set_set_primary(set, ref->primary);
    }
    *out_set = set;
}

static void set_to_ref(const SelectionSet* set, RefSet* ref) {
    TEST_ASSERT(sel_set_count(set) <= MAX_SELS);
    ref->count = sel_set_count(set);
    ref->primary = sel_set_primary_index(set);
    for (uint64_t i = 0; i < ref->count; i += 1) {
        ref->items[i] = sel_set_items(set)[i];
    }
}

static bool ref_equal(const RefSet* a, const RefSet* b) {
    if (a->count != b->count || a->primary != b->primary) {
        return false;
    }
    for (uint64_t i = 0; i < a->count; i += 1) {
        if (a->items[i].anchor != b->items[i].anchor || a->items[i].head != b->items[i].head) {
            return false;
        }
    }
    return true;
}

static bool set_matches_ref(const SelectionSet* set, const RefSet* ref) {
    RefSet got = { 0 };
    if (sel_set_count(set) > MAX_SELS) {
        return false;
    }
    set_to_ref(set, &got);
    return ref_equal(&got, ref);
}

static void ref_replace(ByteBuffer* ref, uint64_t pos, uint64_t del_len, ByteSlice ins) {
    uint64_t old_len = byte_buffer_length(ref);
    uint64_t tail_len = old_len - (pos + del_len);
    uint64_t new_len = old_len - del_len + ins.len;
    if (ins.len > del_len) {
        TEST_ASSERT(byte_buffer_resize(ref, new_len) == STATUS_OK);
    }
    u8* data = byte_buffer_mutable_data(ref);
    if (tail_len > 0) {
        core_memmove(data + pos + ins.len, data + pos + del_len, tail_len);
    }
    if (ins.len > 0) {
        core_memcpy(data + pos, ins.ptr, ins.len);
    }
    if (ins.len < del_len) {
        TEST_ASSERT(byte_buffer_resize(ref, new_len) == STATUS_OK);
    }
}

static bool is_boundary(const ByteBuffer* text, uint64_t pos) {
    return pos == 0 || pos >= byte_buffer_length(text)
           || (byte_buffer_data(text)[pos] & 0xC0U) != 0x80U;
}

static uint64_t snap_down(const ByteBuffer* text, uint64_t pos) {
    while (!is_boundary(text, pos)) {
        pos -= 1;
    }
    return pos;
}

static void sort_u64(uint64_t* values, uint64_t count) {
    for (uint64_t i = 1; i < count; i += 1) {
        uint64_t v = values[i];
        uint64_t j = i;
        while (j > 0 && values[j - 1] > v) {
            values[j] = values[j - 1];
            j -= 1;
        }
        values[j] = v;
    }
}

static void gen_set(uint64_t* rng, const ByteBuffer* text, SelectionSet** out_set) {
    uint64_t k = 1 + rng_range(rng, MAX_SELS);
    uint64_t bounds[2 * MAX_SELS];
    uint64_t len = byte_buffer_length(text);
    for (uint64_t i = 0; i < 2 * k; i += 1) {
        bounds[i] = snap_down(text, rng_range(rng, len + 1U));
    }
    sort_u64(bounds, 2 * k);
    SelectionSet* out = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &out) == STATUS_OK);
    for (uint64_t i = 0; i < k; i += 1) {
        uint64_t start = bounds[2 * i];
        uint64_t end = rng_range(rng, 4) == 0 ? start : bounds[2 * i + 1];
        bool forward = rng_range(rng, 2) == 0;
        TEST_ASSERT(sel_set_push(out, sel_from_range(start, end, forward)) == STATUS_OK);
    }
    sel_set_set_primary(out, rng_range(rng, k));
    TEST_ASSERT(sel_set_normalize(out) == STATUS_OK);
    *out_set = out;
}

static ByteSlice pick_payload(uint64_t* rng) {
    static const char* const SAMPLES[] = {
        "a",
        "hello",
        "",
        "\n",
        "ab\ncd",
        "\xE2\x82\xAC",
        "\xF0\x9F\x98\x80",
        "e\xCC\x81",
        "\xE6\x97\xA5\xE6\x9C\xAC",
        "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7",
        "\xF0\x9F\x87\xAF\xF0\x9F\x87\xB5",
    };
    return slice_from_cstr(SAMPLES[rng_range(rng, sizeof(SAMPLES) / sizeof(SAMPLES[0]))]);
}

static void expected_edit(
    const RefSet* in,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count,
    RefSet* out
) {
    Selection raw[MAX_SELS];
    uint64_t base_ins = 0;
    uint64_t base_del = 0;
    for (uint64_t i = 0; i < in->count; i += 1) {
        Selection old = in->items[i];
        ByteSlice text = text_count == 0 ? slice_empty() : texts[text_count == 1 ? 0 : i];
        uint64_t s = sel_start(old);
        uint64_t e = sel_end(old);
        uint64_t del = spec.kind == SEL_EDIT_REPLACE ? e - s : 0;
        uint64_t pre_pos = spec.kind == SEL_EDIT_INSERT_AFTER ? e : s;
        uint64_t post_pos = pre_pos + base_ins - base_del;
        bool fwd = sel_is_forward(old);
        switch (spec.landing) {
        case SEL_LAND_COVER:
            raw[i] = sel_from_range(post_pos, post_pos + text.len, fwd);
            break;
        case SEL_LAND_BEFORE:
            raw[i] = sel_point(post_pos);
            break;
        case SEL_LAND_AFTER:
            raw[i] = sel_point(post_pos + text.len);
            break;
        case SEL_LAND_KEEP:
            if (spec.kind == SEL_EDIT_REPLACE) {
                raw[i] = sel_from_range(post_pos, post_pos + text.len, fwd);
            } else {
                uint64_t shift =
                    base_ins - base_del + (spec.kind == SEL_EDIT_INSERT_BEFORE ? text.len : 0);
                raw[i] = sel_from_range(s + shift, e + shift, fwd);
            }
            break;
        }
        base_ins += text.len;
        base_del += del;
    }
    out->count = 0;
    out->primary = 0;
    for (uint64_t i = 0; i < in->count; i += 1) {
        bool dup = out->count > 0 && sel_is_empty(raw[i])
                   && sel_is_empty(out->items[out->count - 1])
                   && raw[i].head == out->items[out->count - 1].head;
        if (!dup) {
            out->items[out->count] = raw[i];
            out->count += 1;
        }
        if (i == in->primary) {
            out->primary = out->count - 1;
        }
    }
}

static void expected_text(
    ByteBuffer* text,
    const RefSet* in,
    SelEditSpec spec,
    const ByteSlice* texts,
    uint64_t text_count
) {
    uint64_t i = in->count;
    while (i > 0) {
        i -= 1;
        Selection old = in->items[i];
        ByteSlice t = text_count == 0 ? slice_empty() : texts[text_count == 1 ? 0 : i];
        uint64_t pos = spec.kind == SEL_EDIT_INSERT_AFTER ? sel_end(old) : sel_start(old);
        uint64_t del = spec.kind == SEL_EDIT_REPLACE ? sel_len(old) : 0;
        ref_replace(text, pos, del, t);
    }
}

static void verify_text(const Buffer* buf, const ByteBuffer* ref) {
    buffer_verify_invariants(buf);
    uint64_t ref_len = byte_buffer_length(ref);
    TEST_ASSERT(buffer_total_bytes(buf) == ref_len);
    ByteBuffer* got = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &got) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(got, ref_len) == STATUS_OK);
    if (ref_len > 0) {
        TEST_ASSERT(buffer_read(buf, 0, ref_len, byte_buffer_mutable_data(got)) == STATUS_OK);
    }
    TEST_ASSERT(ref_len == 0 || slice_eq(byte_buffer_slice(got), byte_buffer_slice(ref)));
    byte_buffer_destroy(got);
}

static PosAssoc point_assoc_for(uint64_t pick) {
    return pick % 2U == 0U ? ASSOC_AFTER : ASSOC_BEFORE;
}

static bool ref_expected_map(
    const RefSet* in,
    const ChangeSet* cs,
    bool inverse,
    PosAssoc point_assoc,
    RefSet* out
) {
    out->count = in->count;
    out->primary = in->primary;
    for (uint64_t i = 0; i < in->count; i += 1) {
        Selection sel = in->items[i];
        if (sel_is_empty(sel)) {
            uint64_t p = inverse ? change_map_inverse(cs, sel.head, point_assoc)
                                 : change_map_pos(cs, sel.head, point_assoc);
            out->items[i] = sel_point(p);
            continue;
        }
        uint64_t s = inverse ? change_map_inverse(cs, sel_start(sel), ASSOC_AFTER)
                             : change_map_pos(cs, sel_start(sel), ASSOC_AFTER);
        uint64_t e = inverse ? change_map_inverse(cs, sel_end(sel), ASSOC_BEFORE)
                             : change_map_pos(cs, sel_end(sel), ASSOC_BEFORE);
        out->items[i] = sel_from_range(min_u64(s, e), max_u64(s, e), sel_is_forward(sel));
    }
    SelectionSet* probe = nullptr;
    ref_to_set(out, &probe);
    bool normalized = sel_set_is_normalized(probe);
    sel_set_destroy(probe);
    return normalized;
}

static void check_other_view_mapping(
    uint64_t* rng,
    const ByteBuffer* text_before,
    const ChangeSet* cs,
    bool inverse,
    uint64_t text_after_len
) {
    SelectionSet* other = nullptr;
    gen_set(rng, text_before, &other);
    RefSet before = { 0 };
    set_to_ref(other, &before);
    PosAssoc assoc = point_assoc_for(rng_range(rng, 2));
    RefSet expected = { 0 };
    bool exact = ref_expected_map(&before, cs, inverse, assoc, &expected);
    TEST_ASSERT(
        sel_set_map(other, cs, inverse ? SEL_MAP_INVERSE : SEL_MAP_FORWARD, assoc) == STATUS_OK
    );
    TEST_ASSERT(sel_set_is_normalized(other));
    if (exact) {
        TEST_ASSERT(set_matches_ref(other, &expected));
    }
    const Selection* items = sel_set_items(other);
    for (uint64_t i = 0; i < sel_set_count(other); i += 1) {
        TEST_ASSERT(sel_end(items[i]) <= text_after_len);
    }
    sel_set_destroy(other);
}

static void verify_cursor_cells(
    uint64_t* rng,
    const Buffer* buf,
    const ByteBuffer* text,
    Arena* arena
) {
    ByteSlice all = byte_buffer_slice(text);
    for (uint32_t q = 0; q < 3; q += 1) {
        uint64_t pos = rng_range(rng, all.len + 1U);
        uint64_t floor_b = grapheme_snap_floor(all, pos);
        uint64_t snapped = 0;
        TEST_ASSERT(sel_snap_grapheme(buf, arena, pos, &snapped) == STATUS_OK);
        TEST_ASSERT(snapped == floor_b);
        CursorCell cell = { 0 };
        Selection fwd = sel_from_range(0, pos, true);
        if (pos > 0) {
            TEST_ASSERT(sel_cursor_cell(buf, arena, fwd, &cell) == STATUS_OK);
            TEST_ASSERT(cell.end == floor_b);
            TEST_ASSERT(cell.start == grapheme_prev_break(all, floor_b));
            TEST_ASSERT(!cell.is_eof);
        }
        Selection back = sel_from_range(pos, all.len, false);
        TEST_ASSERT(sel_cursor_cell(buf, arena, back, &cell) == STATUS_OK);
        if (floor_b >= all.len) {
            TEST_ASSERT(cell.is_eof && cell.start == all.len && cell.end == all.len);
        } else {
            TEST_ASSERT(!cell.is_eof);
            TEST_ASSERT(cell.start == floor_b);
            TEST_ASSERT(cell.end == grapheme_next_break(all, floor_b));
        }
    }
}

static void snapshot_add(
    ByteBuffer* snaps,
    UndoId id,
    const ByteBuffer* text,
    const RefSet* pre,
    const RefSet* post
) {
    Snapshot s = { .id = id, .pre = *pre, .post = *post };
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &s.text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(s.text, byte_buffer_slice(text)) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_append(snaps, slice_from_parts((const u8*)&s, (uint64_t)sizeof(Snapshot)))
        == STATUS_OK
    );
}

static const Snapshot* snapshot_find(const ByteBuffer* snaps, UndoId id) {
    uint64_t count = byte_buffer_length(snaps) / (uint64_t)sizeof(Snapshot);
    const Snapshot* all = (const Snapshot*)byte_buffer_data(snaps);
    for (uint64_t i = 0; i < count; i += 1) {
        if (undo_id_eq(all[i].id, id)) {
            return &all[i];
        }
    }
    return nullptr;
}

static void verify_navigation(
    Buffer* buf,
    const ByteBuffer* snaps,
    const ByteBuffer* steps,
    ByteBuffer* ref_text,
    RefSet* live
) {
    const Snapshot* snap = snapshot_find(snaps, undo_tree_current(buffer_undo_tree(buf)));
    if (snap != nullptr) {
        byte_buffer_clear(ref_text);
        TEST_ASSERT(byte_buffer_append(ref_text, byte_buffer_slice(snap->text)) == STATUS_OK);
    } else {
        TEST_ASSERT(undo_id_eq(
            undo_tree_current(buffer_undo_tree(buf)), undo_tree_root(buffer_undo_tree(buf))
        ));
        byte_buffer_clear(ref_text);
    }
    verify_text(buf, ref_text);
    uint64_t count = byte_buffer_length(steps) / (uint64_t)sizeof(UndoStep);
    if (count == 0) {
        return;
    }
    const UndoStep* last = &((const UndoStep*)byte_buffer_data(steps))[count - 1];
    const Snapshot* node_snap = snapshot_find(snaps, last->node_id);
    TEST_ASSERT(node_snap != nullptr);
    const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buf), last->node_id);
    ByteSlice blob =
        last->is_inverse ? undo_node_pre_selection(node) : undo_node_post_selection(node);
    SelectionSet* restored = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &restored) == STATUS_OK);
    TEST_ASSERT(sel_set_decode(restored, blob) == STATUS_OK);
    const RefSet* want = last->is_inverse ? &node_snap->pre : &node_snap->post;
    TEST_ASSERT(set_matches_ref(restored, want));
    set_to_ref(restored, live);
    sel_set_destroy(restored);
}

static void run_edit(
    uint64_t* rng,
    Buffer* buf,
    ByteBuffer* snaps,
    ByteBuffer* ref_text,
    RefSet* live,
    Arena* arena
) {
    SelectionSet* set = nullptr;
    gen_set(rng, ref_text, &set);
    RefSet pre = { 0 };
    set_to_ref(set, &pre);

    uint64_t kind_raw = rng_range(rng, 3);
    uint64_t landing_raw = rng_range(rng, 4);
    SelEditSpec spec = {
        .kind = (SelEditKind)kind_raw,
        .landing = (SelLanding)landing_raw,
    };
    ByteSlice texts[MAX_SELS];
    uint64_t text_count = 0;
    uint64_t mode = rng_range(rng, 4);
    if (byte_buffer_length(ref_text) > TEXT_SOFT_CAP) {
        spec.kind = SEL_EDIT_REPLACE;
        mode = 0;
    }
    if (mode == 1) {
        text_count = 1;
        texts[0] = pick_payload(rng);
    } else if (mode >= 2) {
        text_count = pre.count;
        for (uint64_t i = 0; i < pre.count; i += 1) {
            texts[i] = pick_payload(rng);
        }
    }

    ByteBuffer* text_before = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text_before) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(text_before, byte_buffer_slice(ref_text)) == STATUS_OK);
    RefSet expected = { 0 };
    expected_edit(&pre, spec, texts, text_count, &expected);
    expected_text(ref_text, &pre, spec, texts, text_count);

    UndoId before_id = undo_tree_current(buffer_undo_tree(buf));
    UndoId id = UNDO_NULL;
    ChangeSet* sweep_changes = nullptr;
    TEST_ASSERT(change_set_create(allocator_heap(), &sweep_changes) == STATUS_OK);
    bool manual = rng_range(rng, 2) == 0;
    if (manual) {
        ByteBuffer* pre_blob = nullptr;
        ByteBuffer* post_blob = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &pre_blob) == STATUS_OK);
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &post_blob) == STATUS_OK);
        TEST_ASSERT(sel_set_encode(set, pre_blob) == STATUS_OK);
        TEST_ASSERT(buffer_begin_edit(buf, byte_buffer_slice(pre_blob)) == STATUS_OK);
        TEST_ASSERT(
            sel_edit_sweep(buf, set, spec, (SelEditTexts){ texts, text_count }, sweep_changes)
            == STATUS_OK
        );
        TEST_ASSERT(sel_set_encode(set, post_blob) == STATUS_OK);
        TEST_ASSERT(buffer_commit_edit(buf, byte_buffer_slice(post_blob), &id) == STATUS_OK);
        byte_buffer_destroy(pre_blob);
        byte_buffer_destroy(post_blob);
    } else {
        TEST_ASSERT(
            sel_edit_apply(buf, set, spec, (SelEditTexts){ texts, text_count }, &id) == STATUS_OK
        );
    }

    verify_text(buf, ref_text);
    TEST_ASSERT(sel_set_is_normalized(set));
    TEST_ASSERT(set_matches_ref(set, &expected));
    set_to_ref(set, live);

    bool changed = !undo_id_eq(id, before_id);
    uint64_t ref_len = byte_buffer_length(ref_text);
    uint64_t before_len = byte_buffer_length(text_before);
    if (changed) {
        const ChangeSet* node_changes =
            undo_node_changes(undo_tree_get_const(buffer_undo_tree(buf), id));
        if (manual) {
            TEST_ASSERT(change_set_count(node_changes) == change_set_count(sweep_changes));
            for (uint64_t i = 0; i < change_set_count(node_changes); i += 1) {
                Change a = change_set_items(node_changes)[i];
                Change b = change_set_items(sweep_changes)[i];
                TEST_ASSERT(a.pos == b.pos && a.deleted_len == b.deleted_len);
                TEST_ASSERT(a.inserted_len == b.inserted_len);
            }
        }
        check_other_view_mapping(rng, text_before, node_changes, false, ref_len);
        check_other_view_mapping(rng, ref_text, node_changes, true, before_len);
        snapshot_add(snaps, id, ref_text, &pre, &expected);
    } else {
        TEST_ASSERT(before_len == ref_len);
    }
    verify_cursor_cells(rng, buf, ref_text, arena);
    change_set_destroy(sweep_changes);
    byte_buffer_destroy(text_before);
    sel_set_destroy(set);
}

static void run_seed(uint64_t seed) {
    uint64_t rng = seed;
    Buffer* buf = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &buf) == STATUS_OK);
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(1ULL << 16, &arena) == STATUS_OK);
    ByteBuffer* ref_text = nullptr;
    ByteBuffer* snaps = nullptr;
    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &ref_text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &snaps) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &steps) == STATUS_OK);
    RefSet live = { .count = 1, .primary = 0 };
    live.items[0] = sel_point(0);

    for (uint32_t op = 0; op < FUZZ_OPS_PER_SEED; op += 1) {
        uint64_t action = rng_range(&rng, 100);
        if (action < 62 || byte_buffer_length(ref_text) == 0) {
            run_edit(&rng, buf, snaps, ref_text, &live, arena);
        } else if (action < 76) {
            ExecStatus st = buffer_undo(buf, steps);
            if (st == STATUS_OK) {
                verify_navigation(buf, snaps, steps, ref_text, &live);
            } else {
                TEST_ASSERT(st == STATUS_ERR_NOT_FOUND);
            }
        } else if (action < 88) {
            uint32_t children = undo_tree_child_count(
                buffer_undo_tree(buf), undo_tree_current(buffer_undo_tree(buf))
            );
            if (children > 1U) {
                uint32_t branch = u32_from_u64(rng_range(&rng, children));
                TEST_ASSERT(buffer_select_branch(buf, branch) == STATUS_OK);
            }
            ExecStatus st = buffer_redo(buf, steps);
            if (st == STATUS_OK) {
                verify_navigation(buf, snaps, steps, ref_text, &live);
            } else {
                TEST_ASSERT(st == STATUS_ERR_NOT_FOUND);
            }
        } else {
            uint64_t count = byte_buffer_length(snaps) / (uint64_t)sizeof(Snapshot);
            if (count > 0) {
                const Snapshot* all = (const Snapshot*)byte_buffer_data(snaps);
                UndoId target = all[rng_range(&rng, count)].id;
                TEST_ASSERT(buffer_checkout_undo(buf, target, steps) == STATUS_OK);
                verify_navigation(buf, snaps, steps, ref_text, &live);
            }
        }
    }

    uint64_t count = byte_buffer_length(snaps) / (uint64_t)sizeof(Snapshot);
    Snapshot* all = (Snapshot*)byte_buffer_mutable_data(snaps);
    for (uint64_t i = 0; i < count; i += 1) {
        byte_buffer_destroy(all[i].text);
        all[i].text = nullptr;
    }
    byte_buffer_destroy(steps);
    byte_buffer_destroy(snaps);
    byte_buffer_destroy(ref_text);
    arena_destroy(arena);
    buffer_destroy(buf);
}

static void test_fuzz_selection_edits_and_undo(void) {
    for (uint32_t i = 0; i < FUZZ_SEEDS; i += 1) {
        run_seed(0x5E1EC7ULL + (uint64_t)i * 104729ULL);
    }
}

static void gen_raw_set(uint64_t* rng, SelectionSet** out_set) {
    uint64_t k = 1 + rng_range(rng, MAX_SELS);
    SelectionSet* set = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &set) == STATUS_OK);
    for (uint64_t i = 0; i < k; i += 1) {
        uint64_t a = rng_range(rng, UNIVERSE);
        uint64_t b = rng_range(rng, 3) == 0 ? a : rng_range(rng, UNIVERSE);
        TEST_ASSERT(sel_set_push(set, (Selection){ .anchor = a, .head = b }) == STATUS_OK);
    }
    sel_set_set_primary(set, rng_range(rng, k));
    *out_set = set;
}

static void coverage(const SelectionSet* set, uint8_t* bytes) {
    for (uint64_t i = 0; i < UNIVERSE + 1U; i += 1) {
        bytes[i] = 0;
    }
    const Selection* items = sel_set_items(set);
    for (uint64_t i = 0; i < sel_set_count(set); i += 1) {
        for (uint64_t p = sel_start(items[i]); p < sel_end(items[i]); p += 1) {
            bytes[p] = 1;
        }
    }
}

static void test_fuzz_normalize(void) {
    uint64_t rng = 0xA11CE5ULL;
    for (uint32_t round = 0; round < NORMALIZE_ROUNDS; round += 1) {
        SelectionSet* set = nullptr;
        gen_raw_set(&rng, &set);
        SelectionSet* original = nullptr;
        TEST_ASSERT(sel_set_clone(allocator_heap(), set, &original) == STATUS_OK);
        Selection primary_before = sel_set_primary(set);

        TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
        TEST_ASSERT(sel_set_is_normalized(set));
        TEST_ASSERT(sel_set_count(set) >= 1);
        TEST_ASSERT(sel_set_count(set) <= sel_set_count(original));

        uint8_t cov_before[UNIVERSE + 1U];
        uint8_t cov_after[UNIVERSE + 1U];
        coverage(original, cov_before);
        coverage(set, cov_after);
        for (uint64_t p = 0; p < UNIVERSE + 1U; p += 1) {
            TEST_ASSERT(cov_before[p] == cov_after[p]);
        }

        Selection primary_after = sel_set_primary(set);
        TEST_ASSERT(sel_start(primary_after) <= sel_start(primary_before));
        TEST_ASSERT(sel_end(primary_after) >= sel_end(primary_before));
        if (sel_is_empty(primary_before) && sel_is_empty(primary_after)) {
            TEST_ASSERT(primary_after.head == primary_before.head);
        }

        const Selection* orig_items = sel_set_items(original);
        const Selection* items = sel_set_items(set);
        for (uint64_t i = 0; i < sel_set_count(original); i += 1) {
            bool contained = false;
            for (uint64_t j = 0; j < sel_set_count(set); j += 1) {
                bool inside = sel_start(items[j]) <= sel_start(orig_items[i])
                              && sel_end(items[j]) >= sel_end(orig_items[i]);
                contained = contained || inside;
            }
            TEST_ASSERT(contained);
        }
        if (sel_set_count(set) == sel_set_count(original)) {
            SelectionSet* again = nullptr;
            TEST_ASSERT(sel_set_clone(allocator_heap(), set, &again) == STATUS_OK);
            TEST_ASSERT(sel_set_normalize(again) == STATUS_OK);
            TEST_ASSERT(sel_set_equal(set, again));
            sel_set_destroy(again);
        }

        ByteBuffer* blob = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &blob) == STATUS_OK);
        TEST_ASSERT(sel_set_encode(set, blob) == STATUS_OK);
        SelectionSet* back = nullptr;
        TEST_ASSERT(sel_set_create(allocator_heap(), &back) == STATUS_OK);
        TEST_ASSERT(sel_set_decode(back, byte_buffer_slice(blob)) == STATUS_OK);
        TEST_ASSERT(sel_set_equal(set, back));
        byte_buffer_destroy(blob);
        sel_set_destroy(back);
        sel_set_destroy(original);
        sel_set_destroy(set);
    }
}

static void test_fuzz_map_random_change_sets(void) {
    uint64_t rng = 0xBEEF5ULL;
    for (uint32_t round = 0; round < MAP_ROUNDS; round += 1) {
        ChangeSet* cs = nullptr;
        TEST_ASSERT(change_set_create(allocator_heap(), &cs) == STATUS_OK);
        uint64_t len = UNIVERSE;
        uint64_t edits = 1 + rng_range(&rng, 5);
        for (uint64_t e = 0; e < edits; e += 1) {
            uint64_t pos = rng_range(&rng, len + 1U);
            uint64_t max_del = min_u64(6, len - pos);
            uint64_t del = rng_range(&rng, 3) == 0 ? rng_range(&rng, max_del + 1U) : 0;
            uint64_t ins = rng_range(&rng, 3) == 0 ? 0 : rng_range(&rng, 5);
            TEST_ASSERT(change_set_record_open(cs, pos, del, ins) == STATUS_OK);
            len = len - del + ins;
        }
        SelectionSet* set = nullptr;
        gen_raw_set(&rng, &set);
        TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
        RefSet before = { 0 };
        set_to_ref(set, &before);
        bool inverse = rng_range(&rng, 2) == 0;
        PosAssoc assoc = point_assoc_for(rng_range(&rng, 2));
        RefSet expected = { 0 };
        bool exact = ref_expected_map(&before, cs, inverse, assoc, &expected);
        TEST_ASSERT(
            sel_set_map(set, cs, inverse ? SEL_MAP_INVERSE : SEL_MAP_FORWARD, assoc) == STATUS_OK
        );
        TEST_ASSERT(sel_set_is_normalized(set));
        if (exact) {
            TEST_ASSERT(set_matches_ref(set, &expected));
        }
        sel_set_destroy(set);
        change_set_destroy(cs);
    }
}

static void test_fuzz_decode_garbage(void) {
    uint64_t rng = 0xDEC0DEULL;
    for (uint32_t round = 0; round < BLOB_ROUNDS; round += 1) {
        SelectionSet* set = nullptr;
        gen_raw_set(&rng, &set);
        TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
        ByteBuffer* blob = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &blob) == STATUS_OK);
        TEST_ASSERT(sel_set_encode(set, blob) == STATUS_OK);
        u64 blob_len = byte_buffer_length(blob);
        u8* blob_data = byte_buffer_mutable_data(blob);
        uint64_t flips = rng_range(&rng, 4);
        for (uint64_t f = 0; f < flips; f += 1) {
            blob_data[rng_range(&rng, blob_len)] = u8_from_u64(rng_range(&rng, 256));
        }
        if (rng_range(&rng, 4) == 0) {
            blob_len = rng_range(&rng, blob_len + 1U);
        }
        SelectionSet* out = nullptr;
        TEST_ASSERT(sel_set_create(allocator_heap(), &out) == STATUS_OK);
        ExecStatus st = sel_set_decode(out, slice_from_parts(blob_data, blob_len));
        if (st == STATUS_OK) {
            TEST_ASSERT(sel_set_is_normalized(out));
        } else {
            TEST_ASSERT(st == STATUS_ERR_INVALID);
            TEST_ASSERT(sel_set_count(out) == 0);
        }
        sel_set_destroy(out);
        byte_buffer_destroy(blob);
        sel_set_destroy(set);
    }
}

int main(void) {
    const TestCase cases[] = {
        { "fuzz_normalize", test_fuzz_normalize },
        { "fuzz_map_random_change_sets", test_fuzz_map_random_change_sets },
        { "fuzz_decode_garbage", test_fuzz_decode_garbage },
        { "fuzz_selection_edits_and_undo", test_fuzz_selection_edits_and_undo },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
