/*
 * author: Walter Linhares
 * created: 2026-10-04
 * modified: 2026-12-29
 */
#include "../unit/test_harness.h"
#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "buffer_test_internal.h"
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

constexpr u32 FUZZ_SEEDS = 6;
constexpr u32 FUZZ_OPS_PER_SEED = 2500;
constexpr u32 NORMALIZE_ROUNDS = 6000;
constexpr u32 MAP_ROUNDS = 3000;
constexpr u32 BLOB_ROUNDS = 3000;
constexpr u64 MAX_SELS = 10;
constexpr u64 TEXT_SOFT_CAP = 1500;
constexpr u64 UNIVERSE = 48;

typedef struct {
    Selection items[MAX_SELS];
    u64 count;
    u64 primary;
} RefSet;

typedef struct {
    UndoId id;
    ByteBuffer* text;
    RefSet pre;
    RefSet post;
} Snapshot;

/**
 * advance a splitmix64 PRNG state and return the next pseudo-random word.
 *
 * @param state non-null generator state
 * @return next 64-bit pseudo-random value
 */
static u64 splitmix64(u64* state) {
    u64 value = (*state += 0x9E3779B97F4A7C15ULL);
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31);
}

/**
 * sample a uniform pseudo-random integer strictly below bound.
 *
 * @param rng non-null generator state
 * @param bound exclusive upper bound, or zero to return zero
 * @return sampled integer in [0, bound)
 */
static u64 rng_range(u64* rng, u64 bound) {
    if (bound == 0U) {
        return 0U;
    }
    return splitmix64(rng) % bound;
}

/**
 * allocate a SelectionSet populated from a flat reference selection set.
 *
 * @param ref reference selection set to copy
 * @param out_set output receiving the newly allocated set
 */
static void ref_to_set(const RefSet* ref, SelectionSet** out_set) {
    SelectionSet* set = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &set) == STATUS_OK);
    for (u64 index = 0U; index < ref->count; index += 1U) {
        TEST_ASSERT(sel_set_push(set, ref->items[index]) == STATUS_OK);
    }
    if (ref->count > 0U) {
        sel_set_set_primary(set, ref->primary);
    }
    *out_set = set;
}

/**
 * copy a SelectionSet into a flat reference selection set.
 *
 * @param set source selection set
 * @param ref destination reference set
 */
static void set_to_ref(const SelectionSet* set, RefSet* ref) {
    TEST_ASSERT(sel_set_count(set) <= MAX_SELS);
    ref->count = sel_set_count(set);
    ref->primary = sel_set_primary_index(set);
    for (u64 index = 0U; index < ref->count; index += 1U) {
        ref->items[index] = sel_set_items(set)[index];
    }
}

/**
 * compare two reference selection sets for exact item and primary equality.
 *
 * @param first left reference set
 * @param second right reference set
 * @return true when count, primary index, and every anchor/head match
 */
static bool ref_equal(const RefSet* first, const RefSet* second) {
    if (first->count != second->count || first->primary != second->primary) {
        return false;
    }
    for (u64 index = 0U; index < first->count; index += 1U) {
        if (first->items[index].anchor != second->items[index].anchor) {
            return false;
        }
        if (first->items[index].head != second->items[index].head) {
            return false;
        }
    }
    return true;
}

/**
 * report whether a SelectionSet matches a flat reference selection set.
 *
 * @param set selection set under check
 * @param ref expected reference selection set
 * @return true when equal
 */
static bool set_matches_ref(const SelectionSet* set, const RefSet* ref) {
    RefSet got = { 0 };
    if (sel_set_count(set) > MAX_SELS) {
        return false;
    }
    set_to_ref(set, &got);
    return ref_equal(&got, ref);
}

/**
 * apply a single replacement edit directly to the flat reference byte buffer.
 *
 * @param ref flat ground-truth byte buffer
 * @param offset starting byte offset of replacement
 * @param del_len deleted byte count
 * @param ins inserted byte slice
 */
static void ref_replace(ByteBuffer* ref, u64 offset, u64 del_len, ByteSlice ins) {
    u64 old_len = byte_buffer_length(ref);
    u64 tail_len = old_len - (offset + del_len);
    u64 new_len = old_len - del_len + ins.len;
    if (ins.len > del_len) {
        TEST_ASSERT(byte_buffer_resize(ref, new_len) == STATUS_OK);
    }
    u8* data = byte_buffer_mutable_data(ref);
    if (tail_len > 0U) {
        core_memmove(data + offset + ins.len, data + offset + del_len, tail_len);
    }
    if (ins.len > 0U) {
        core_memcpy(data + offset, ins.ptr, ins.len);
    }
    if (ins.len < del_len) {
        TEST_ASSERT(byte_buffer_resize(ref, new_len) == STATUS_OK);
    }
}

/**
 * report whether offset sits on a UTF-8 codepoint boundary or buffer edge.
 *
 * @param text byte buffer holding UTF-8 bytes
 * @param offset byte offset to test
 * @return true when not pointing at a continuation byte
 */
static bool is_boundary(const ByteBuffer* text, u64 offset) {
    if (offset == 0U || offset >= byte_buffer_length(text)) {
        return true;
    }
    return (byte_buffer_data(text)[offset] & 0xC0U) != 0x80U;
}

/**
 * snap offset backward to the nearest UTF-8 codepoint boundary.
 *
 * @param text byte buffer holding UTF-8 bytes
 * @param offset starting byte offset
 * @return snapped byte offset
 */
static u64 snap_down(const ByteBuffer* text, u64 offset) {
    while (!is_boundary(text, offset)) {
        offset -= 1U;
    }
    return offset;
}

/**
 * sort an array of u64 values in ascending order via insertion sort.
 *
 * @param values array to sort in place
 * @param count number of elements in values
 */
static void sort_u64(u64* values, u64 count) {
    for (u64 index = 1U; index < count; index += 1U) {
        u64 value = values[index];
        u64 cursor = index;
        while (cursor > 0U && values[cursor - 1U] > value) {
            values[cursor] = values[cursor - 1U];
            cursor -= 1U;
        }
        values[cursor] = value;
    }
}

/**
 * generate a normalized random selection set aligned to UTF-8 boundaries in text.
 *
 * @param rng non-null generator state
 * @param text byte buffer supplying valid boundary offsets
 * @param out_set output receiving the allocated selection set
 */
static void gen_set(u64* rng, const ByteBuffer* text, SelectionSet** out_set) {
    u64 count = 1U + rng_range(rng, MAX_SELS);
    u64 bounds[2U * MAX_SELS];
    u64 length = byte_buffer_length(text);
    for (u64 index = 0U; index < 2U * count; index += 1U) {
        bounds[index] = snap_down(text, rng_range(rng, length + 1U));
    }
    sort_u64(bounds, 2U * count);
    SelectionSet* out = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &out) == STATUS_OK);
    for (u64 index = 0U; index < count; index += 1U) {
        u64 start = bounds[2U * index];
        u64 end = bounds[2U * index + 1U];
        if (rng_range(rng, 4U) == 0U) {
            end = start;
        }
        bool forward = rng_range(rng, 2U) == 0U;
        TEST_ASSERT(sel_set_push(out, sel_from_range(start, end, forward)) == STATUS_OK);
    }
    sel_set_set_primary(out, rng_range(rng, count));
    TEST_ASSERT(sel_set_normalize(out) == STATUS_OK);
    *out_set = out;
}

/**
 * select a random ASCII or multi-byte grapheme payload slice.
 *
 * @param rng non-null generator state
 * @return chosen byte slice
 */
static ByteSlice pick_payload(u64* rng) {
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

/**
 * return the replacement text slice applying to selection index under broadcasting rules.
 *
 * @param texts array of replacement slices
 * @param text_count number of entries in texts
 * @param index selection index
 * @return matching slice or empty slice
 */
static ByteSlice select_text(const ByteSlice* texts, u64 text_count, u64 index) {
    if (text_count == 0U) {
        return slice_empty();
    }
    if (text_count == 1U) {
        return texts[0];
    }
    return texts[index];
}

/**
 * compute the expected post-edit reference selection set for a multi-selection edit.
 *
 * @param input pre-edit reference selection set
 * @param spec edit kind and landing policy
 * @param texts replacement slice array
 * @param text_count number of slices in texts
 * @param out output receiving the expected post-edit reference set
 */
static void expected_edit(
    const RefSet* input,
    SelEditSpec spec,
    const ByteSlice* texts,
    u64 text_count,
    RefSet* out
) {
    Selection raw[MAX_SELS];
    u64 base_ins = 0U;
    u64 base_del = 0U;
    for (u64 index = 0U; index < input->count; index += 1U) {
        Selection old = input->items[index];
        ByteSlice text = select_text(texts, text_count, index);
        u64 start = sel_start(old);
        u64 end = sel_end(old);
        u64 del = 0U;
        if (spec.kind == SEL_EDIT_REPLACE) {
            del = end - start;
        }
        u64 pre_pos = start;
        if (spec.kind == SEL_EDIT_INSERT_AFTER) {
            pre_pos = end;
        }
        u64 post_pos = pre_pos + base_ins - base_del;
        bool forward = sel_is_forward(old);
        switch (spec.landing) {
        case SEL_LAND_COVER:
            raw[index] = sel_from_range(post_pos, post_pos + text.len, forward);
            break;
        case SEL_LAND_BEFORE:
            raw[index] = sel_point(post_pos);
            break;
        case SEL_LAND_AFTER:
            raw[index] = sel_point(post_pos + text.len);
            break;
        case SEL_LAND_KEEP:
            if (spec.kind == SEL_EDIT_REPLACE) {
                raw[index] = sel_from_range(post_pos, post_pos + text.len, forward);
            } else {
                u64 shift = base_ins - base_del;
                if (spec.kind == SEL_EDIT_INSERT_BEFORE) {
                    shift += text.len;
                }
                raw[index] = sel_from_range(start + shift, end + shift, forward);
            }
            break;
        }
        base_ins += text.len;
        base_del += del;
    }
    out->count = 0U;
    out->primary = 0U;
    for (u64 index = 0U; index < input->count; index += 1U) {
        bool dup = out->count > 0U && sel_is_empty(raw[index]);
        if (dup) {
            Selection prev = out->items[out->count - 1U];
            dup = sel_is_empty(prev) && raw[index].head == prev.head;
        }
        if (!dup) {
            out->items[out->count] = raw[index];
            out->count += 1U;
        }
        if (index == input->primary) {
            out->primary = out->count - 1U;
        }
    }
}

/**
 * apply a multi-selection edit in reverse order directly to the flat reference text.
 *
 * @param text flat reference buffer mutated in place
 * @param input pre-edit reference selection set
 * @param spec edit kind and landing policy
 * @param texts replacement slice array
 * @param text_count number of slices in texts
 */
static void expected_text(
    ByteBuffer* text,
    const RefSet* input,
    SelEditSpec spec,
    const ByteSlice* texts,
    u64 text_count
) {
    u64 index = input->count;
    while (index > 0U) {
        index -= 1U;
        Selection old = input->items[index];
        ByteSlice piece = select_text(texts, text_count, index);
        u64 offset = sel_start(old);
        if (spec.kind == SEL_EDIT_INSERT_AFTER) {
            offset = sel_end(old);
        }
        u64 del = 0U;
        if (spec.kind == SEL_EDIT_REPLACE) {
            del = sel_len(old);
        }
        ref_replace(text, offset, del, piece);
    }
}

/**
 * assert buffer invariants and exact byte equality with the flat reference text.
 *
 * @param buffer target text buffer
 * @param ref expected reference byte buffer
 */
static void verify_text(const Buffer* buffer, const ByteBuffer* ref) {
    buffer_verify_invariants(buffer);
    u64 ref_len = byte_buffer_length(ref);
    TEST_ASSERT(buffer_total_bytes(buffer) == ref_len);
    ByteBuffer* got = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &got) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(got, ref_len) == STATUS_OK);
    if (ref_len > 0U) {
        TEST_ASSERT(buffer_read(buffer, 0U, ref_len, byte_buffer_mutable_data(got)) == STATUS_OK);
    }
    TEST_ASSERT(ref_len == 0U || slice_eq(byte_buffer_slice(got), byte_buffer_slice(ref)));
    byte_buffer_destroy(got);
}

/**
 * map a random bit into a point affinity mode.
 *
 * @param pick sampled integer selector
 * @return after-affinity for even picks, before-affinity for odd picks
 */
static PosAssoc point_assoc_for(u64 pick) {
    if (pick % 2U == 0U) {
        return ASSOC_AFTER;
    }
    return ASSOC_BEFORE;
}

/**
 * compute expected forward or inverse selection mapping and report whether it stays normalized.
 *
 * @param input source reference selection set
 * @param changes change set to map through
 * @param inverse true for inverse mapping, false for forward mapping
 * @param point_assoc affinity for empty caret selections
 * @param out output receiving mapped reference selections
 * @return true when the raw mapped set is already normalized
 */
static bool ref_expected_map(
    const RefSet* input,
    const ChangeSet* changes,
    bool inverse,
    PosAssoc point_assoc,
    RefSet* out
) {
    out->count = input->count;
    out->primary = input->primary;
    for (u64 index = 0U; index < input->count; index += 1U) {
        Selection selection = input->items[index];
        if (sel_is_empty(selection)) {
            u64 mapped = change_map_pos(changes, selection.head, point_assoc);
            if (inverse) {
                mapped = change_map_inverse(changes, selection.head, point_assoc);
            }
            out->items[index] = sel_point(mapped);
            continue;
        }
        u64 start = change_map_pos(changes, sel_start(selection), ASSOC_AFTER);
        u64 end = change_map_pos(changes, sel_end(selection), ASSOC_BEFORE);
        if (inverse) {
            start = change_map_inverse(changes, sel_start(selection), ASSOC_AFTER);
            end = change_map_inverse(changes, sel_end(selection), ASSOC_BEFORE);
        }
        out->items[index] =
            sel_from_range(min_u64(start, end), max_u64(start, end), sel_is_forward(selection));
    }
    SelectionSet* probe = nullptr;
    ref_to_set(out, &probe);
    bool normalized = sel_set_is_normalized(probe);
    sel_set_destroy(probe);
    return normalized;
}

/**
 * verify that mapping an independent view's selections through changes matches expectation.
 *
 * @param rng non-null generator state
 * @param text_before text corresponding to the unmapped selections
 * @param changes change set to map through
 * @param inverse true for inverse mapping, false for forward mapping
 * @param text_after_len document length after mapping
 */
static void check_other_view_mapping(
    u64* rng,
    const ByteBuffer* text_before,
    const ChangeSet* changes,
    bool inverse,
    u64 text_after_len
) {
    SelectionSet* other = nullptr;
    gen_set(rng, text_before, &other);
    RefSet before = { 0 };
    set_to_ref(other, &before);
    PosAssoc assoc = point_assoc_for(rng_range(rng, 2U));
    RefSet expected = { 0 };
    bool exact = ref_expected_map(&before, changes, inverse, assoc, &expected);
    SelMapDir direction = SEL_MAP_FORWARD;
    if (inverse) {
        direction = SEL_MAP_INVERSE;
    }
    TEST_ASSERT(sel_set_map(other, changes, direction, assoc) == STATUS_OK);
    TEST_ASSERT(sel_set_is_normalized(other));
    if (exact) {
        TEST_ASSERT(set_matches_ref(other, &expected));
    }
    const Selection* items = sel_set_items(other);
    for (u64 index = 0U; index < sel_set_count(other); index += 1U) {
        TEST_ASSERT(sel_end(items[index]) <= text_after_len);
    }
    sel_set_destroy(other);
}

/**
 * cross-check grapheme snapping and cursor cell computation at random offsets.
 *
 * @param rng non-null generator state
 * @param buffer target text buffer
 * @param text flat reference contents
 * @param arena scratch arena
 */
static void verify_cursor_cells(
    u64* rng,
    const Buffer* buffer,
    const ByteBuffer* text,
    Arena* arena
) {
    ByteSlice all = byte_buffer_slice(text);
    for (u32 query = 0U; query < 3U; query += 1U) {
        u64 offset = rng_range(rng, all.len + 1U);
        u64 floor_b = grapheme_snap_floor(all, offset);
        u64 snapped = 0U;
        TEST_ASSERT(sel_snap_grapheme(buffer, arena, offset, &snapped) == STATUS_OK);
        TEST_ASSERT(snapped == floor_b);
        CursorCell cell = { 0 };
        Selection forward = sel_from_range(0U, offset, true);
        if (offset > 0U) {
            TEST_ASSERT(sel_cursor_cell(buffer, arena, forward, &cell) == STATUS_OK);
            TEST_ASSERT(cell.end == floor_b);
            TEST_ASSERT(cell.start == grapheme_prev_break(all, floor_b));
            TEST_ASSERT(!cell.is_eof);
        }
        Selection backward = sel_from_range(offset, all.len, false);
        TEST_ASSERT(sel_cursor_cell(buffer, arena, backward, &cell) == STATUS_OK);
        if (floor_b >= all.len) {
            TEST_ASSERT(cell.is_eof && cell.start == all.len && cell.end == all.len);
        } else {
            TEST_ASSERT(!cell.is_eof);
            TEST_ASSERT(cell.start == floor_b);
            TEST_ASSERT(cell.end == grapheme_next_break(all, floor_b));
        }
    }
}

/**
 * append a snapshot record storing text and pre/post selections for an undo node.
 *
 * @param snaps byte buffer holding Snapshot entries
 * @param id undo node identifier
 * @param text flat reference buffer to clone
 * @param pre pre-edit reference selection set
 * @param post post-edit reference selection set
 */
static void snapshot_add(
    ByteBuffer* snaps,
    UndoId id,
    const ByteBuffer* text,
    const RefSet* pre,
    const RefSet* post
) {
    Snapshot snap = { .id = id, .pre = *pre, .post = *post };
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &snap.text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(snap.text, byte_buffer_slice(text)) == STATUS_OK);
    ByteSlice raw =
        slice_from_parts(reinterpret_cast(const u8*, &snap), static_cast(u64, sizeof(Snapshot)));
    TEST_ASSERT(byte_buffer_append(snaps, raw) == STATUS_OK);
}

/**
 * look up the snapshot associated with undo node id.
 *
 * @param snaps byte buffer holding Snapshot entries
 * @param id undo node identifier to find
 * @return matching snapshot pointer, or null if absent
 */
static const Snapshot* snapshot_find(const ByteBuffer* snaps, UndoId id) {
    u64 count = byte_buffer_length(snaps) / static_cast(u64, sizeof(Snapshot));
    const Snapshot* all = reinterpret_cast(const Snapshot*, byte_buffer_data(snaps));
    for (u64 index = 0U; index < count; index += 1U) {
        if (undo_id_eq(all[index].id, id)) {
            return &all[index];
        }
    }
    return nullptr;
}

/**
 * verify buffer text and decoded selection snapshot after an undo, redo, or checkout.
 *
 * @param buffer target text buffer
 * @param snaps byte buffer holding Snapshot entries
 * @param steps undo steps emitted by the navigation call
 * @param ref_text flat reference buffer updated to the restored snapshot
 * @param live live reference selection set updated from decoded blob
 */
static void verify_navigation(
    Buffer* buffer,
    const ByteBuffer* snaps,
    const ByteBuffer* steps,
    ByteBuffer* ref_text,
    RefSet* live
) {
    const Snapshot* snap = snapshot_find(snaps, undo_tree_current(buffer_undo_tree(buffer)));
    if (snap != nullptr) {
        byte_buffer_clear(ref_text);
        TEST_ASSERT(byte_buffer_append(ref_text, byte_buffer_slice(snap->text)) == STATUS_OK);
    } else {
        TEST_ASSERT(undo_id_eq(
            undo_tree_current(buffer_undo_tree(buffer)), undo_tree_root(buffer_undo_tree(buffer))
        ));
        byte_buffer_clear(ref_text);
    }
    verify_text(buffer, ref_text);
    u64 count = byte_buffer_length(steps) / static_cast(u64, sizeof(UndoStep));
    if (count == 0U) {
        return;
    }
    const UndoStep* all_steps = reinterpret_cast(const UndoStep*, byte_buffer_data(steps));
    const UndoStep* last = &all_steps[count - 1U];
    const Snapshot* node_snap = snapshot_find(snaps, last->node_id);
    TEST_ASSERT(node_snap != nullptr);
    const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buffer), last->node_id);
    ByteSlice blob = undo_node_post_selection(node);
    const RefSet* want = &node_snap->post;
    if (last->is_inverse) {
        blob = undo_node_pre_selection(node);
        want = &node_snap->pre;
    }
    SelectionSet* restored = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &restored) == STATUS_OK);
    TEST_ASSERT(sel_set_decode(restored, blob) == STATUS_OK);
    TEST_ASSERT(set_matches_ref(restored, want));
    set_to_ref(restored, live);
    sel_set_destroy(restored);
}

typedef struct {
    u64* rng;
    Buffer* buffer;
    ByteBuffer* snaps;
    ByteBuffer* ref_text;
    RefSet* live;
    Arena* arena;
} SelFuzzCtx;

typedef struct {
    SelectionSet* set;
    SelEditSpec spec;
    SelEditTexts texts;
    bool manual;
    ChangeSet* sweep_changes;
    UndoId* out_id;
} FuzzEditCall;

/**
 * apply a multi-selection edit using either sel_edit_apply or manual begin/sweep/commit.
 *
 * @param context selection fuzzing context
 * @param call edit parameters and outputs
 */
static void apply_fuzz_edit(SelFuzzCtx* context, FuzzEditCall* call) {
    if (!call->manual) {
        TEST_ASSERT(
            sel_edit_apply(context->buffer, call->set, call->spec, call->texts, call->out_id)
            == STATUS_OK
        );
        return;
    }
    ByteBuffer* pre_blob = nullptr;
    ByteBuffer* post_blob = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &pre_blob) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &post_blob) == STATUS_OK);
    TEST_ASSERT(sel_set_encode(call->set, pre_blob) == STATUS_OK);
    TEST_ASSERT(buffer_begin_edit(context->buffer, byte_buffer_slice(pre_blob)) == STATUS_OK);
    TEST_ASSERT(
        sel_edit_sweep(context->buffer, call->set, call->spec, call->texts, call->sweep_changes)
        == STATUS_OK
    );
    TEST_ASSERT(sel_set_encode(call->set, post_blob) == STATUS_OK);
    TEST_ASSERT(
        buffer_commit_edit(context->buffer, byte_buffer_slice(post_blob), call->out_id) == STATUS_OK
    );
    byte_buffer_destroy(pre_blob);
    byte_buffer_destroy(post_blob);
}

/**
 * populate randomized replacement text slices for a selection edit.
 *
 * @param context selection fuzzing context
 * @param spec edit specification adjusted when text exceeds the soft cap
 * @param pre pre-edit reference selection set
 * @param texts output slice array of length MAX_SELS
 * @return number of populated text slices
 */
static u64 pick_edit_texts(
    SelFuzzCtx* context,
    SelEditSpec* spec,
    const RefSet* pre,
    ByteSlice* texts
) {
    u64 mode = rng_range(context->rng, 4U);
    if (byte_buffer_length(context->ref_text) > TEXT_SOFT_CAP) {
        spec->kind = SEL_EDIT_REPLACE;
        mode = 0U;
    }
    if (mode == 1U) {
        texts[0] = pick_payload(context->rng);
        return 1U;
    }
    if (mode >= 2U) {
        for (u64 index = 0U; index < pre->count; index += 1U) {
            texts[index] = pick_payload(context->rng);
        }
        return pre->count;
    }
    return 0U;
}

/**
 * execute one randomized multi-selection edit and verify text, mapping, and cursor cells.
 *
 * @param context selection fuzzing context
 */
static void run_edit(SelFuzzCtx* context) {
    SelectionSet* set = nullptr;
    gen_set(context->rng, context->ref_text, &set);
    RefSet pre = { 0 };
    set_to_ref(set, &pre);
    u64 kind_raw = rng_range(context->rng, 3U);
    u64 landing_raw = rng_range(context->rng, 4U);
    SelEditSpec spec = {
        .kind = static_cast(SelEditKind, kind_raw),
        .landing = static_cast(SelLanding, landing_raw),
    };
    ByteSlice texts[MAX_SELS];
    u64 text_count = pick_edit_texts(context, &spec, &pre, texts);
    ByteBuffer* text_before = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &text_before) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(text_before, byte_buffer_slice(context->ref_text)) == STATUS_OK);
    RefSet expected = { 0 };
    expected_edit(&pre, spec, texts, text_count, &expected);
    expected_text(context->ref_text, &pre, spec, texts, text_count);

    UndoId before_id = undo_tree_current(buffer_undo_tree(context->buffer));
    UndoId id = UNDO_NULL;
    ChangeSet* sweep_changes = nullptr;
    TEST_ASSERT(change_set_create(allocator_heap(), &sweep_changes) == STATUS_OK);
    bool manual = rng_range(context->rng, 2U) == 0U;
    FuzzEditCall call = {
        .set = set,
        .spec = spec,
        .texts = { texts, text_count },
        .manual = manual,
        .sweep_changes = sweep_changes,
        .out_id = &id,
    };
    apply_fuzz_edit(context, &call);
    verify_text(context->buffer, context->ref_text);
    TEST_ASSERT(sel_set_is_normalized(set));
    TEST_ASSERT(set_matches_ref(set, &expected));
    set_to_ref(set, context->live);

    u64 ref_len = byte_buffer_length(context->ref_text);
    u64 before_len = byte_buffer_length(text_before);
    if (!undo_id_eq(id, before_id)) {
        const ChangeSet* node_changes =
            undo_node_changes(undo_tree_get_const(buffer_undo_tree(context->buffer), id));
        if (manual) {
            TEST_ASSERT(change_set_count(node_changes) == change_set_count(sweep_changes));
            for (u64 index = 0U; index < change_set_count(node_changes); index += 1U) {
                Change first = change_set_items(node_changes)[index];
                Change second = change_set_items(sweep_changes)[index];
                TEST_ASSERT(first.pos == second.pos && first.deleted_len == second.deleted_len);
                TEST_ASSERT(first.inserted_len == second.inserted_len);
            }
        }
        check_other_view_mapping(context->rng, text_before, node_changes, false, ref_len);
        check_other_view_mapping(context->rng, context->ref_text, node_changes, true, before_len);
        snapshot_add(context->snaps, id, context->ref_text, &pre, &expected);
    } else {
        TEST_ASSERT(before_len == ref_len);
    }
    verify_cursor_cells(context->rng, context->buffer, context->ref_text, context->arena);
    change_set_destroy(sweep_changes);
    byte_buffer_destroy(text_before);
    sel_set_destroy(set);
}

/**
 * run one edit, undo, redo, or checkout step during a selection fuzzing seed.
 *
 * @param context selection fuzzing context
 * @param steps reusable byte buffer receiving undo navigation steps
 */
static void run_seed_step(SelFuzzCtx* context, ByteBuffer* steps) {
    u64 action = rng_range(context->rng, 100U);
    if (action < 62U || byte_buffer_length(context->ref_text) == 0U) {
        run_edit(context);
        return;
    }
    if (action < 76U) {
        ExecStatus status = buffer_undo(context->buffer, steps);
        if (status == STATUS_OK) {
            verify_navigation(
                context->buffer, context->snaps, steps, context->ref_text, context->live
            );
        } else {
            TEST_ASSERT(status == STATUS_ERR_NOT_FOUND);
        }
        return;
    }
    if (action < 88U) {
        u32 children = undo_tree_child_count(
            buffer_undo_tree(context->buffer), undo_tree_current(buffer_undo_tree(context->buffer))
        );
        if (children > 1U) {
            u32 branch = u32_from_u64(rng_range(context->rng, children));
            TEST_ASSERT(buffer_select_branch(context->buffer, branch) == STATUS_OK);
        }
        ExecStatus status = buffer_redo(context->buffer, steps);
        if (status == STATUS_OK) {
            verify_navigation(
                context->buffer, context->snaps, steps, context->ref_text, context->live
            );
        } else {
            TEST_ASSERT(status == STATUS_ERR_NOT_FOUND);
        }
        return;
    }
    u64 count = byte_buffer_length(context->snaps) / static_cast(u64, sizeof(Snapshot));
    if (count > 0U) {
        const Snapshot* all = reinterpret_cast(const Snapshot*, byte_buffer_data(context->snaps));
        UndoId target = all[rng_range(context->rng, count)].id;
        TEST_ASSERT(buffer_checkout_undo(context->buffer, target, steps) == STATUS_OK);
        verify_navigation(context->buffer, context->snaps, steps, context->ref_text, context->live);
    }
}

/**
 * run a randomized selection edit, undo, redo, and checkout sequence for one seed.
 *
 * @param seed initial PRNG seed
 */
static void run_seed(u64 seed) {
    u64 rng = seed;
    Buffer* buffer = nullptr;
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &buffer) == STATUS_OK);
    Arena* arena = nullptr;
    TEST_ASSERT(arena_create(1ULL << 16, &arena) == STATUS_OK);
    ByteBuffer* ref_text = nullptr;
    ByteBuffer* snaps = nullptr;
    ByteBuffer* steps = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &ref_text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &snaps) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &steps) == STATUS_OK);
    RefSet live = { .count = 1U, .primary = 0U };
    live.items[0] = sel_point(0U);
    SelFuzzCtx context = {
        .rng = &rng,
        .buffer = buffer,
        .snaps = snaps,
        .ref_text = ref_text,
        .live = &live,
        .arena = arena,
    };

    for (u32 op = 0U; op < FUZZ_OPS_PER_SEED; op += 1U) {
        run_seed_step(&context, steps);
    }

    u64 count = byte_buffer_length(snaps) / static_cast(u64, sizeof(Snapshot));
    Snapshot* all = reinterpret_cast(Snapshot*, byte_buffer_mutable_data(snaps));
    for (u64 index = 0U; index < count; index += 1U) {
        byte_buffer_destroy(all[index].text);
        all[index].text = nullptr;
    }
    byte_buffer_destroy(steps);
    byte_buffer_destroy(snaps);
    byte_buffer_destroy(ref_text);
    arena_destroy(arena);
    buffer_destroy(buffer);
}

/**
 * execute multi-selection edit and undo fuzzing across all configured seeds.
 */
static void test_selection_edits(void) {
    for (u32 index = 0U; index < FUZZ_SEEDS; index += 1U) {
        run_seed(0x5E1EC7ULL + static_cast(u64, index) * 104729ULL);
    }
}

/**
 * generate an unnormalized random selection set within the fixed universe.
 *
 * @param rng non-null generator state
 * @param out_set output receiving the newly allocated set
 */
static void gen_raw_set(u64* rng, SelectionSet** out_set) {
    u64 count = 1U + rng_range(rng, MAX_SELS);
    SelectionSet* set = nullptr;
    TEST_ASSERT(sel_set_create(allocator_heap(), &set) == STATUS_OK);
    for (u64 index = 0U; index < count; index += 1U) {
        u64 anchor = rng_range(rng, UNIVERSE);
        u64 head = anchor;
        if (rng_range(rng, 3U) != 0U) {
            head = rng_range(rng, UNIVERSE);
        }
        TEST_ASSERT(sel_set_push(set, (Selection){ .anchor = anchor, .head = head }) == STATUS_OK);
    }
    sel_set_set_primary(set, rng_range(rng, count));
    *out_set = set;
}

/**
 * mark every byte offset covered by selections in set inside the bytes bitmap.
 *
 * @param set selection set to rasterize
 * @param bytes bitmap of length UNIVERSE + 1
 */
static void coverage(const SelectionSet* set, u8* bytes) {
    for (u64 index = 0U; index < UNIVERSE + 1U; index += 1U) {
        bytes[index] = 0U;
    }
    const Selection* items = sel_set_items(set);
    for (u64 index = 0U; index < sel_set_count(set); index += 1U) {
        for (u64 offset = sel_start(items[index]); offset < sel_end(items[index]); offset += 1U) {
            bytes[offset] = 1U;
        }
    }
}

/**
 * verify normalization invariants, coverage preservation, and encode/decode roundtrips.
 */
static void test_fuzz_normalize(void) {
    u64 rng = 0xA11CE5ULL;
    for (u32 round = 0U; round < NORMALIZE_ROUNDS; round += 1U) {
        SelectionSet* set = nullptr;
        gen_raw_set(&rng, &set);
        SelectionSet* original = nullptr;
        TEST_ASSERT(sel_set_clone(allocator_heap(), set, &original) == STATUS_OK);
        Selection primary_before = sel_set_primary(set);

        TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
        TEST_ASSERT(sel_set_is_normalized(set));
        TEST_ASSERT(sel_set_count(set) >= 1U);
        TEST_ASSERT(sel_set_count(set) <= sel_set_count(original));

        u8 cov_before[UNIVERSE + 1U];
        u8 cov_after[UNIVERSE + 1U];
        coverage(original, cov_before);
        coverage(set, cov_after);
        for (u64 offset = 0U; offset < UNIVERSE + 1U; offset += 1U) {
            TEST_ASSERT(cov_before[offset] == cov_after[offset]);
        }

        Selection primary_after = sel_set_primary(set);
        TEST_ASSERT(sel_start(primary_after) <= sel_start(primary_before));
        TEST_ASSERT(sel_end(primary_after) >= sel_end(primary_before));
        if (sel_is_empty(primary_before) && sel_is_empty(primary_after)) {
            TEST_ASSERT(primary_after.head == primary_before.head);
        }

        const Selection* orig_items = sel_set_items(original);
        const Selection* items = sel_set_items(set);
        for (u64 outer = 0U; outer < sel_set_count(original); outer += 1U) {
            bool contained = false;
            for (u64 inner = 0U; inner < sel_set_count(set); inner += 1U) {
                bool inside = sel_start(items[inner]) <= sel_start(orig_items[outer])
                              && sel_end(items[inner]) >= sel_end(orig_items[outer]);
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
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &blob) == STATUS_OK);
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

/**
 * cross-check selection mapping against the reference mapper over random change sets.
 */
static void test_map_change_sets(void) {
    u64 rng = 0xBEEF5ULL;
    for (u32 round = 0U; round < MAP_ROUNDS; round += 1U) {
        ChangeSet* changes = nullptr;
        TEST_ASSERT(change_set_create(allocator_heap(), &changes) == STATUS_OK);
        u64 length = UNIVERSE;
        u64 edits = 1U + rng_range(&rng, 5U);
        for (u64 edit_idx = 0U; edit_idx < edits; edit_idx += 1U) {
            u64 offset = rng_range(&rng, length + 1U);
            u64 max_del = min_u64(6U, length - offset);
            u64 del = 0U;
            if (rng_range(&rng, 3U) == 0U) {
                del = rng_range(&rng, max_del + 1U);
            }
            u64 ins = rng_range(&rng, 5U);
            if (rng_range(&rng, 3U) == 0U) {
                ins = 0U;
            }
            TEST_ASSERT(change_set_record_open(changes, offset, del, ins) == STATUS_OK);
            length = length - del + ins;
        }
        SelectionSet* set = nullptr;
        gen_raw_set(&rng, &set);
        TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
        RefSet before = { 0 };
        set_to_ref(set, &before);
        bool inverse = rng_range(&rng, 2U) == 0U;
        PosAssoc assoc = point_assoc_for(rng_range(&rng, 2U));
        RefSet expected = { 0 };
        bool exact = ref_expected_map(&before, changes, inverse, assoc, &expected);
        SelMapDir direction = SEL_MAP_FORWARD;
        if (inverse) {
            direction = SEL_MAP_INVERSE;
        }
        TEST_ASSERT(sel_set_map(set, changes, direction, assoc) == STATUS_OK);
        TEST_ASSERT(sel_set_is_normalized(set));
        if (exact) {
            TEST_ASSERT(set_matches_ref(set, &expected));
        }
        sel_set_destroy(set);
        change_set_destroy(changes);
    }
}

/**
 * verify that decoding corrupted or truncated selection blobs fails cleanly or normalizes.
 */
static void test_fuzz_decode_garbage(void) {
    u64 rng = 0xDEC0DEULL;
    for (u32 round = 0U; round < BLOB_ROUNDS; round += 1U) {
        SelectionSet* set = nullptr;
        gen_raw_set(&rng, &set);
        TEST_ASSERT(sel_set_normalize(set) == STATUS_OK);
        ByteBuffer* blob = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &blob) == STATUS_OK);
        TEST_ASSERT(sel_set_encode(set, blob) == STATUS_OK);
        u64 blob_len = byte_buffer_length(blob);
        u8* blob_data = byte_buffer_mutable_data(blob);
        u64 flips = rng_range(&rng, 4U);
        for (u64 flip = 0U; flip < flips; flip += 1U) {
            blob_data[rng_range(&rng, blob_len)] = u8_from_u64(rng_range(&rng, 256U));
        }
        if (rng_range(&rng, 4U) == 0U) {
            blob_len = rng_range(&rng, blob_len + 1U);
        }
        SelectionSet* out = nullptr;
        TEST_ASSERT(sel_set_create(allocator_heap(), &out) == STATUS_OK);
        ExecStatus status = sel_set_decode(out, slice_from_parts(blob_data, blob_len));
        if (status == STATUS_OK) {
            TEST_ASSERT(sel_set_is_normalized(out));
        } else {
            TEST_ASSERT(status == STATUS_ERR_INVALID);
            TEST_ASSERT(sel_set_count(out) == 0U);
        }
        sel_set_destroy(out);
        byte_buffer_destroy(blob);
        sel_set_destroy(set);
    }
}

/**
 * run the selection fuzz test suite.
 *
 * @return exit status code
 */
int main(void) {
    const TestCase cases[] = {
        { "fuzz_normalize", test_fuzz_normalize },
        { "fuzz_map_random_change_sets", test_map_change_sets },
        { "fuzz_decode_garbage", test_fuzz_decode_garbage },
        { "fuzz_selection_edits_and_undo", test_selection_edits },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
