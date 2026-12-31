/*
 * author: Walter Linhares
 * created: 2026-09-12
 * modified: 2026-12-31
 */
#include "piece_tree_batch.h"
#include "piece_tree_internal.h"
#include "store_internal.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "test_harness.h"
#include "text/grapheme.h"
#include "text/utf8.h"

/**
 * verify piece tree invariants and confirm its full contents match expected.
 *
 * @param tree piece tree owning the root node
 * @param root root node identifier to inspect
 * @param expected expected byte contents
 */
static void assert_tree_matches_slice(const PieceTree* tree, NodeId root, ByteSlice expected) {
    piece_tree_verify_invariants(tree, root);
    u64 total = piece_tree_total_bytes(tree, root);
    TEST_ASSERT(total == expected.len);
    if (total == 0) {
        return;
    }
    ByteBuffer* buf = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &buf) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(buf, total) == STATUS_OK);
    TEST_ASSERT(piece_tree_read(tree, root, 0, total, byte_buffer_mutable_data(buf)) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(byte_buffer_data(buf), total), expected));
    byte_buffer_destroy(buf);
}

/**
 * verify empty piece tree line queries, range lookups, and zero-byte reads.
 */
static void test_empty_tree(void) {
    OrigStore orig = { 0 };
    AddStore add = { 0 };
    PieceTree tree = { 0 };
    orig_store_init_empty(&orig, test_allocator());
    add_store_init(&add, test_allocator());
    TEST_ASSERT(piece_tree_init(&tree, test_allocator(), &orig, &add, 16) == STATUS_OK);

    NodeId root = NODE_NULL;
    TEST_ASSERT(piece_tree_build_orig(&tree, &root) == STATUS_OK);
    TEST_ASSERT(node_id_is_null(root));
    assert_tree_matches_slice(&tree, root, slice_empty());
    TEST_ASSERT(piece_tree_line_count(&tree, root) == 1);

    u64 off = 99;
    TEST_ASSERT(piece_tree_line_start(&tree, root, 0, &off) == STATUS_OK);
    TEST_ASSERT(off == 0);
    TEST_ASSERT(piece_tree_line_start(&tree, root, 1, &off) == STATUS_ERR_INVALID);

    u64 lstart = 99;
    u64 lend = 99;
    TEST_ASSERT(piece_tree_line_range(&tree, root, 0, &lstart, &lend) == STATUS_OK);
    TEST_ASSERT(lstart == 0 && lend == 0);

    u64 line_idx = 99;
    u64 line_start = 99;
    TEST_ASSERT(piece_tree_line_of(&tree, root, 0, &line_idx, &line_start) == STATUS_OK);
    TEST_ASSERT(line_idx == 0 && line_start == 0);
    TEST_ASSERT(piece_tree_line_of(&tree, root, 1, &line_idx, &line_start) == STATUS_ERR_INVALID);
    TEST_ASSERT(piece_tree_read(&tree, root, 0, 0, nullptr) == STATUS_OK);

    piece_tree_destroy(&tree);
    add_store_destroy(&add);
    orig_store_destroy(&orig);
}

/**
 * populate a large original buffer with periodic newlines and a multibyte euro sequence.
 *
 * @param orig_buf output receiving the allocated original buffer
 * @param size total byte count to generate
 * @param mid_offset byte offset where the euro sequence begins
 */
static void build_large_orig(ByteBuffer** orig_buf, u64 size, u64 mid_offset) {
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, orig_buf) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(*orig_buf, size) == STATUS_OK);
    u8* orig_data = byte_buffer_mutable_data(*orig_buf);
    for (u64 index = 0; index < size; index += 1) {
        if ((index % 73ULL) == 72ULL) {
            orig_data[index] = '\n';
        } else {
            orig_data[index] = static_cast(u8, 'a' + (index % 26ULL));
        }
    }
    orig_data[mid_offset] = 0xE2U;
    orig_data[mid_offset + 1ULL] = 0x82U;
    orig_data[mid_offset + 2ULL] = 0xACU;
    for (u64 index = 61000ULL; index < 66000ULL; index += 1) {
        if (orig_data[index] == '\n') {
            orig_data[index] = 'z';
        }
    }
}

/**
 * construct the expected buffer after inserting paste_buf at mid_offset in orig_buf.
 *
 * @param orig_buf original buffer prior to paste
 * @param paste_buf inserted paste buffer
 * @param mid_offset insertion byte offset
 * @param out output receiving the concatenated expected buffer
 */
static void build_expected_paste(
    const ByteBuffer* orig_buf,
    const ByteBuffer* paste_buf,
    u64 mid_offset,
    ByteBuffer** out
) {
    ByteSlice orig_slice = byte_buffer_slice(orig_buf);
    ByteSlice paste_slice = byte_buffer_slice(paste_buf);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, out) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(*out, slice_sub(orig_slice, 0, mid_offset)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(*out, paste_slice) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_append(*out, slice_sub(orig_slice, mid_offset, orig_slice.len)) == STATUS_OK
    );
}

/**
 * verify large original chunking and mid-codepoint paste splitting preserve persistence.
 */
static void test_large_paste_splits(void) {
    constexpr u64 ORIG_SIZE = 200000ULL;
    constexpr u64 PASTE_SIZE = 150000ULL;
    u64 pos_mid = 65534ULL;
    ByteBuffer* orig_buf = nullptr;
    build_large_orig(&orig_buf, ORIG_SIZE, pos_mid);

    OrigStore orig = { 0 };
    AddStore add = { 0 };
    PieceTree tree = { 0 };
    orig_store_init_empty(&orig, test_allocator());
    TEST_ASSERT(orig_store_from_slice(&orig, byte_buffer_slice(orig_buf)) == STATUS_OK);
    add_store_init(&add, test_allocator());
    TEST_ASSERT(piece_tree_init(&tree, test_allocator(), &orig, &add, 16) == STATUS_OK);

    NodeId root0 = NODE_NULL;
    TEST_ASSERT(piece_tree_build_orig(&tree, &root0) == STATUS_OK);
    assert_tree_matches_slice(&tree, root0, byte_buffer_slice(orig_buf));
    TEST_ASSERT(slab_live_count(tree.nodes) >= 4);

    ByteBuffer* paste_buf = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &paste_buf) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(paste_buf, PASTE_SIZE) == STATUS_OK);
    u8* paste_data = byte_buffer_mutable_data(paste_buf);
    for (u64 index = 0; index < PASTE_SIZE; index += 1) {
        if (index % 120ULL == 119ULL) {
            paste_data[index] = '\n';
        } else {
            paste_data[index] = 'X';
        }
    }

    NodeId root1 = root0;
    u64 actual_pos = 0;
    PieceInsertSpec paste_spec = {
        .generation = 1,
        .offset = pos_mid + 1ULL,
        .text = byte_buffer_slice(paste_buf),
    };
    TEST_ASSERT(piece_tree_insert(&tree, &root1, paste_spec, &actual_pos) == STATUS_OK);
    TEST_ASSERT(actual_pos == pos_mid);

    ByteBuffer* expected1 = nullptr;
    build_expected_paste(orig_buf, paste_buf, pos_mid, &expected1);
    assert_tree_matches_slice(&tree, root1, byte_buffer_slice(expected1));
    assert_tree_matches_slice(&tree, root0, byte_buffer_slice(orig_buf));

    byte_buffer_destroy(expected1);
    byte_buffer_destroy(paste_buf);
    byte_buffer_destroy(orig_buf);
    piece_tree_destroy(&tree);
    add_store_destroy(&add);
    orig_store_destroy(&orig);
}

/**
 * exercise compaction across retained roots and deletion down to an empty tree.
 *
 * @param tree piece tree under test
 * @param roots array of four live root snapshots to compact and verify
 * @param expected matching expected byte slices for each snapshot in roots
 */
static void check_compact_and_empty(PieceTree* tree, NodeId roots[4], ByteSlice expected[4]) {
    NodeId temp_root = roots[3];
    u64 ins_pos = 0;
    PieceSpan del_span = { 0 };
    u32 live_before_open = slab_live_count(tree->nodes);
    PieceInsertSpec ins4 = { .generation = 4, .offset = 0, .text = slice_from_cstr("TEMP") };
    PieceDeleteSpec del4 = { .generation = 4, .offset = 0, .length = 4 };
    TEST_ASSERT(piece_tree_insert(tree, &temp_root, ins4, &ins_pos) == STATUS_OK);
    TEST_ASSERT(piece_tree_delete(tree, &temp_root, del4, &del_span) == STATUS_OK);
    u32 live_before_compact = slab_live_count(tree->nodes);
    TEST_ASSERT(live_before_compact >= live_before_open);
    assert_tree_matches_slice(tree, temp_root, expected[3]);

    TEST_ASSERT(piece_tree_compact(tree, roots, 4) == STATUS_OK);
    TEST_ASSERT(slab_live_count(tree->nodes) <= live_before_compact);
    TEST_ASSERT(slab_live_count(tree->nodes) <= slab_capacity(tree->nodes));
    for (u32 index = 0; index < 4; index += 1) {
        assert_tree_matches_slice(tree, roots[index], expected[index]);
    }

    NodeId emptied = roots[3];
    PieceDeleteSpec del5 = { .generation = 5, .offset = 0, .length = expected[3].len };
    TEST_ASSERT(piece_tree_delete(tree, &emptied, del5, &del_span) == STATUS_OK);
    TEST_ASSERT(node_id_is_null(emptied));
    assert_tree_matches_slice(tree, emptied, slice_empty());
}

/**
 * verify UTF-8 boundary snapping, persistent root generations, and node compaction.
 */
static void test_utf8_compact(void) {
    ByteSlice init_s = slice_from_cstr(
        "a\xE2\x82\xAC\xF0\x9F\x98\x80"
        "b\nline2\nline3"
    );
    OrigStore orig = { 0 };
    AddStore add = { 0 };
    PieceTree tree = { 0 };
    orig_store_init_empty(&orig, test_allocator());
    TEST_ASSERT(orig_store_from_slice(&orig, init_s) == STATUS_OK);
    add_store_init(&add, test_allocator());
    TEST_ASSERT(piece_tree_init(&tree, test_allocator(), &orig, &add, 8) == STATUS_OK);

    NodeId gen0 = NODE_NULL;
    TEST_ASSERT(piece_tree_build_orig(&tree, &gen0) == STATUS_OK);
    assert_tree_matches_slice(&tree, gen0, init_s);

    NodeId gen1 = gen0;
    u64 ins_pos = 0;
    PieceInsertSpec ins1 = { .generation = 1, .offset = 2, .text = slice_from_cstr("!") };
    PieceInsertSpec ins2 = { .generation = 1, .offset = 2, .text = slice_from_cstr("@") };
    PieceInsertSpec ins3 = { .generation = 1, .offset = 3, .text = slice_from_cstr("#") };
    TEST_ASSERT(piece_tree_insert(&tree, &gen1, ins1, &ins_pos) == STATUS_OK);
    TEST_ASSERT(ins_pos == 1);
    TEST_ASSERT(piece_tree_insert(&tree, &gen1, ins2, &ins_pos) == STATUS_OK);
    TEST_ASSERT(ins_pos == 2);
    TEST_ASSERT(piece_tree_insert(&tree, &gen1, ins3, &ins_pos) == STATUS_OK);
    TEST_ASSERT(ins_pos == 3);
    ByteSlice gen1_expected = slice_from_cstr(
        "a!@#\xE2\x82\xAC\xF0\x9F\x98\x80"
        "b\nline2\nline3"
    );
    assert_tree_matches_slice(&tree, gen1, gen1_expected);
    assert_tree_matches_slice(&tree, gen0, init_s);

    NodeId gen2 = gen1;
    PieceSpan del_span = { 0 };
    PieceDeleteSpec del2 = { .generation = 2, .offset = 5, .length = 4 };
    TEST_ASSERT(piece_tree_delete(&tree, &gen2, del2, &del_span) == STATUS_OK);
    TEST_ASSERT(del_span.offset == 4);
    TEST_ASSERT(del_span.length == 7);
    ByteSlice gen2_expected = slice_from_cstr("a!@#b\nline2\nline3");
    assert_tree_matches_slice(&tree, gen2, gen2_expected);
    assert_tree_matches_slice(&tree, gen1, gen1_expected);
    assert_tree_matches_slice(&tree, gen0, init_s);

    NodeId gen3 = gen2;
    PieceReplaceSpec rep3 = {
        .generation = 3,
        .offset = 6,
        .delete_length = 5,
        .text = slice_from_cstr("MIDDLE\nNEW"),
    };
    TEST_ASSERT(piece_tree_replace(&tree, &gen3, rep3, &del_span) == STATUS_OK);
    TEST_ASSERT(del_span.offset == 6);
    TEST_ASSERT(del_span.length == 5);
    ByteSlice gen3_expected = slice_from_cstr("a!@#b\nMIDDLE\nNEW\nline3");
    assert_tree_matches_slice(&tree, gen3, gen3_expected);

    NodeId roots[4] = { gen0, gen1, gen2, gen3 };
    ByteSlice expected[4] = { init_s, gen1_expected, gen2_expected, gen3_expected };
    check_compact_and_empty(&tree, roots, expected);

    piece_tree_destroy(&tree);
    add_store_destroy(&add);
    orig_store_destroy(&orig);
}

/**
 * stream chunks forward from tree and assert grapheme break positions match full.
 *
 * @param tree piece tree containing the fragmented text
 * @param root root node snapshot to scan
 * @param full flattened expected text for comparison
 */
static void verify_stream_breaks(const PieceTree* tree, NodeId root, ByteSlice full) {
    PieceCursor cursor = { 0 };
    piece_cursor_seek(&cursor, tree, root, 0);
    Utf8StreamDecoder dec = { 0 };
    utf8_stream_init(&dec);
    GraphemeState gs = { 0 };
    grapheme_state_init(&gs);

    u64 stream_breaks[64] = { 0 };
    u32 stream_break_count = 0;
    u64 emitted = 0;
    ByteSlice chunk = slice_empty();
    while (piece_cursor_next_chunk(&cursor, &chunk)) {
        TextToken tok = { 0 };
        while (utf8_stream_next(&dec, &chunk, cursor.pos >= cursor.total_bytes, &tok)) {
            if (grapheme_step(&gs, tok)) {
                stream_breaks[stream_break_count] = emitted;
                stream_break_count += 1;
            }
            emitted += tok.byte_len;
        }
    }
    ByteSlice tail = slice_empty();
    TextToken tok = { 0 };
    while (utf8_stream_next(&dec, &tail, true, &tok)) {
        if (grapheme_step(&gs, tok)) {
            stream_breaks[stream_break_count] = emitted;
            stream_break_count += 1;
        }
        emitted += tok.byte_len;
    }
    TEST_ASSERT(emitted == full.len);

    u64 flat_pos = 0;
    u32 flat_idx = 0;
    while (flat_pos < full.len) {
        TEST_ASSERT(flat_idx < stream_break_count);
        TEST_ASSERT(stream_breaks[flat_idx] == flat_pos);
        flat_idx += 1;
        flat_pos = grapheme_next_break(full, flat_pos);
    }
    TEST_ASSERT(flat_idx == stream_break_count);
}

/**
 * walk chunks backward from end of tree and verify the reconstructed bytes match full.
 *
 * @param tree piece tree containing the fragmented text
 * @param root root node snapshot to scan
 * @param full flattened expected text for comparison
 */
static void verify_reverse_chunks(const PieceTree* tree, NodeId root, ByteSlice full) {
    ByteBuffer* rev_buf = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &rev_buf) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(rev_buf, full.len) == STATUS_OK);
    u8* rev_data = byte_buffer_mutable_data(rev_buf);
    u64 rev_write = full.len;
    PieceCursor cursor = { 0 };
    ByteSlice chunk = slice_empty();
    piece_cursor_seek(&cursor, tree, root, full.len);
    while (piece_cursor_prev_chunk(&cursor, &chunk)) {
        TEST_ASSERT(chunk.len <= rev_write);
        rev_write -= chunk.len;
        core_memcpy(rev_data + rev_write, chunk.ptr, chunk.len);
    }
    TEST_ASSERT(rev_write == 0);
    TEST_ASSERT(slice_eq(byte_buffer_slice(rev_buf), full));
    byte_buffer_destroy(rev_buf);
}

/**
 * verify line index queries and forward/backward streaming cursor behavior across ZWJ pieces.
 */
static void test_lines_stream_cursor(void) {
    OrigStore orig = { 0 };
    AddStore add = { 0 };
    PieceTree tree = { 0 };
    orig_store_init_empty(&orig, test_allocator());
    add_store_init(&add, test_allocator());
    TEST_ASSERT(orig_store_from_slice(&orig, slice_from_cstr("alpha\nbeta\n\ngamma")) == STATUS_OK);
    TEST_ASSERT(piece_tree_init(&tree, test_allocator(), &orig, &add, 16) == STATUS_OK);

    NodeId root = NODE_NULL;
    TEST_ASSERT(piece_tree_build_orig(&tree, &root) == STATUS_OK);
    PieceInsertSpec ins_num = { .generation = 1, .offset = 7, .text = slice_from_cstr("123") };
    PieceInsertSpec ins_man = {
        .generation = 2,
        .offset = 10,
        .text = slice_from_cstr("\xF0\x9F\x91\xA8\xE2\x80\x8D"),
    };
    PieceInsertSpec ins_woman = {
        .generation = 3,
        .offset = 17,
        .text = slice_from_cstr("\xF0\x9F\x91\xA9"),
    };
    TEST_ASSERT(piece_tree_insert(&tree, &root, ins_num, nullptr) == STATUS_OK);
    TEST_ASSERT(piece_tree_insert(&tree, &root, ins_man, nullptr) == STATUS_OK);
    TEST_ASSERT(piece_tree_insert(&tree, &root, ins_woman, nullptr) == STATUS_OK);

    ByteSlice full = slice_from_cstr(
        "alpha\nb123\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9"
        "eta\n\ngamma"
    );
    assert_tree_matches_slice(&tree, root, full);
    TEST_ASSERT(piece_tree_line_count(&tree, root) == 4);

    u64 expected_starts[4] = { 0, 6, 25, 26 };
    u64 expected_ends[4] = { 5, 24, 25, 31 };
    for (u64 index = 0; index < 4; index += 1) {
        u64 start = 0;
        u64 end = 0;
        TEST_ASSERT(piece_tree_line_start(&tree, root, index, &start) == STATUS_OK);
        TEST_ASSERT(start == expected_starts[index]);
        TEST_ASSERT(piece_tree_line_range(&tree, root, index, &start, &end) == STATUS_OK);
        TEST_ASSERT(start == expected_starts[index] && end == expected_ends[index]);
    }
    u64 l_idx = 0;
    u64 l_start = 0;
    TEST_ASSERT(piece_tree_line_of(&tree, root, 24, &l_idx, &l_start) == STATUS_OK);
    TEST_ASSERT(l_idx == 1 && l_start == 6);
    TEST_ASSERT(piece_tree_line_of(&tree, root, 25, &l_idx, &l_start) == STATUS_OK);
    TEST_ASSERT(l_idx == 2 && l_start == 25);
    TEST_ASSERT(piece_tree_line_of(&tree, root, 31, &l_idx, &l_start) == STATUS_OK);
    TEST_ASSERT(l_idx == 3 && l_start == 26);

    verify_stream_breaks(&tree, root, full);
    verify_reverse_chunks(&tree, root, full);

    piece_tree_destroy(&tree);
    add_store_destroy(&add);
    orig_store_destroy(&orig);
}

/**
 * verify that splitting a small prefix off a full piece does not rescan the whole piece.
 *
 * every byte is a line feed, the slowest input for line counting, and each of the many splits
 * leaves a long remainder, so rescanning both halves needs minutes under the sanitizers.
 */
static void test_split_cost(void) {
    constexpr u64 ORIG_SIZE = 1ULL << 20U;
    constexpr u64 STRIDE = 8ULL;
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(text, ORIG_SIZE) == STATUS_OK);
    core_memset(byte_buffer_mutable_data(text), '\n', ORIG_SIZE);

    OrigStore orig = { 0 };
    AddStore add = { 0 };
    PieceTree tree = { 0 };
    orig_store_init_empty(&orig, test_allocator());
    TEST_ASSERT(orig_store_from_slice(&orig, byte_buffer_slice(text)) == STATUS_OK);
    add_store_init(&add, test_allocator());
    TEST_ASSERT(piece_tree_init(&tree, test_allocator(), &orig, &add, 16) == STATUS_OK);
    NodeId root = NODE_NULL;
    TEST_ASSERT(piece_tree_build_orig(&tree, &root) == STATUS_OK);

    u64 inserted = 0;
    for (u64 offset = STRIDE; offset < ORIG_SIZE; offset += STRIDE) {
        PieceInsertSpec spec = {
            .generation = 1,
            .offset = offset + inserted,
            .text = slice_from_cstr("x"),
        };
        u64 actual = 0;
        TEST_ASSERT(piece_tree_insert(&tree, &root, spec, &actual) == STATUS_OK);
        inserted += 1U;
    }
    piece_tree_verify_invariants(&tree, root);
    TEST_ASSERT(piece_tree_total_bytes(&tree, root) == ORIG_SIZE + inserted);
    TEST_ASSERT(piece_tree_line_count(&tree, root) == ORIG_SIZE + 1U);

    piece_tree_destroy(&tree);
    add_store_destroy(&add);
    orig_store_destroy(&orig);
    byte_buffer_destroy(text);
}

typedef struct {
    OrigStore orig;
    AddStore add;
    PieceTree tree;
    NodeId root;
} TreeFixture;

/**
 * build a tree over a copy of the given bytes.
 *
 * @param fixture storage initialized in place
 * @param text original contents
 */
static void fixture_open(TreeFixture* fixture, ByteSlice text) {
    *fixture = (TreeFixture){ 0 };
    orig_store_init_empty(&fixture->orig, test_allocator());
    TEST_ASSERT(orig_store_from_slice(&fixture->orig, text) == STATUS_OK);
    add_store_init(&fixture->add, test_allocator());
    TEST_ASSERT(
        piece_tree_init(&fixture->tree, test_allocator(), &fixture->orig, &fixture->add, 16)
        == STATUS_OK
    );
    TEST_ASSERT(piece_tree_build_orig(&fixture->tree, &fixture->root) == STATUS_OK);
}

/**
 * release a tree fixture.
 *
 * @param fixture storage to release
 */
static void fixture_close(TreeFixture* fixture) {
    piece_tree_destroy(&fixture->tree);
    add_store_destroy(&fixture->add);
    orig_store_destroy(&fixture->orig);
}

/**
 * offer a batch to the rebuild and report whether it was applied.
 *
 * @param fixture tree under test
 * @param edits ordered disjoint edits
 * @param count number of edits
 * @return true when the rebuild applied them, false when it declined
 */
static bool offer_batch(TreeFixture* fixture, const BufferReplaceSpec* edits, u64 count) {
    PieceBatch batch = { .edits = edits, .count = count, .generation = 1 };
    bool applied = false;
    TEST_ASSERT(piece_tree_rebuild(&fixture->tree, &fixture->root, batch, &applied) == STATUS_OK);
    piece_tree_verify_invariants(&fixture->tree, fixture->root);
    return applied;
}

/**
 * count the bytes appended to an add store so far.
 *
 * @param add store to measure
 * @return total length of its pages
 */
static u64 add_store_bytes(const AddStore* add) {
    if (add->pages == nullptr) {
        return 0;
    }
    ByteBuffer* const* pages = reinterpret_cast(ByteBuffer* const*, byte_buffer_data(add->pages));
    u64 count = byte_buffer_length(add->pages) / static_cast(u64, sizeof(ByteBuffer*));
    u64 total = 0;
    for (u64 index = 0; index < count; index += 1U) {
        total += byte_buffer_length(pages[index]);
    }
    return total;
}

/**
 * verify which batches the rebuild takes, and that a declined batch changes nothing.
 */
static void test_rebuild_choice(void) {
    TreeFixture fixture;
    ByteSlice text = SLICE_LIT("ab\xE2\x82\xAC\ncd\n");
    fixture_open(&fixture, text);
    NodeId before = fixture.root;
    BufferReplaceSpec one[] = { { .offset = 0, .text = SLICE_LIT("x") } };
    TEST_ASSERT(!offer_batch(&fixture, one, 1));
    BufferReplaceSpec inside[] = { { .offset = 0, .text = SLICE_LIT("x") }, { .offset = 3 } };
    inside[1].text = SLICE_LIT("y");
    TEST_ASSERT(!offer_batch(&fixture, inside, 2));
    BufferReplaceSpec past[] = { { .offset = 0 }, { .offset = 8, .delete_length = 9 } };
    TEST_ASSERT(!offer_batch(&fixture, past, 2));
    static u8 oversized[PIECE_MAX_BYTES + 1U];
    BufferReplaceSpec large[] = { { .offset = 0, .text = SLICE_LIT("x") }, { .offset = 2 } };
    large[1].text = slice_from_parts(oversized, sizeof(oversized));
    u64 appended = add_store_bytes(&fixture.add);
    TEST_ASSERT(!offer_batch(&fixture, large, 2));
    TEST_ASSERT(add_store_bytes(&fixture.add) == appended);
    TEST_ASSERT(node_id_eq(fixture.root, before));
    assert_tree_matches_slice(&fixture.tree, fixture.root, text);

    BufferReplaceSpec clean[] = {
        { .offset = 0, .delete_length = 1, .text = SLICE_LIT("X") },
        { .offset = 1, .delete_length = 1 },
        { .offset = 9, .text = SLICE_LIT("!") },
    };
    TEST_ASSERT(offer_batch(&fixture, clean, 3));
    assert_tree_matches_slice(&fixture.tree, fixture.root, SLICE_LIT("X\xE2\x82\xAC\ncd\n!"));
    fixture_close(&fixture);
}

typedef struct {
    u64 paste;
    u64 again;
    u64 keys;
} Burst;

/**
 * assert that every line holds the two pastes, then the typed letters, then the original text.
 *
 * @param fixture tree after the burst
 * @param burst pasted and typed lengths per line
 * @param lines number of lines
 */
static void assert_burst_text(const TreeFixture* fixture, Burst burst, u64 lines) {
    u64 width = burst.paste + burst.again + burst.keys;
    u64 total = lines * (width + 2U);
    u8* expected = nullptr;
    TEST_ASSERT(allocator_array(test_allocator(), u8, total, &expected) == STATUS_OK);
    core_memset(expected, 'x', total);
    for (u64 index = 0; index < lines; index += 1U) {
        u8* line = expected + (index * (width + 2U));
        core_memset(line, 'p', burst.paste);
        core_memset(line + burst.paste, 'q', burst.again);
        line[width] = 'a';
        line[width + 1U] = '\n';
    }
    assert_tree_matches_slice(&fixture->tree, fixture->root, slice_from_parts(expected, total));
    allocator_free(test_allocator(), expected, total);
}

/**
 * paste up to two runs at many cursors, then type at them one letter at a time, and check the
 * text, the add-store bytes and the live pieces.
 *
 * each recopied byte joins a run at least twice as long, so a typed byte is written only a few
 * times over, and a paste longer than the typing that follows is never written again.
 *
 * @param burst pasted bytes per cursor, then number of single letters typed
 */
static void check_burst(Burst burst) {
    constexpr u64 CURSORS = 100;
    constexpr u64 PASTE_CAP = 900;
    u8 lines[CURSORS * 2U];
    u8 first[PASTE_CAP];
    u8 second[PASTE_CAP];
    BufferReplaceSpec edits[CURSORS];
    core_memset(first, 'p', sizeof(first));
    core_memset(second, 'q', sizeof(second));
    for (u64 index = 0; index < CURSORS; index += 1U) {
        lines[index * 2U] = 'a';
        lines[(index * 2U) + 1U] = '\n';
    }
    TreeFixture fixture;
    fixture_open(&fixture, slice_from_parts(lines, sizeof(lines)));
    u64 width = 0;
    for (u64 key = 0; key < burst.keys + 2U; key += 1U) {
        ByteSlice text = SLICE_LIT("x");
        if (key == 0) {
            text = slice_from_parts(first, burst.paste);
        }
        if (key == 1U) {
            text = slice_from_parts(second, burst.again);
        }
        for (u64 index = 0; index < CURSORS; index += 1U) {
            edits[index] = (BufferReplaceSpec){
                .offset = (index * (2U + width)) + width,
                .text = text,
            };
        }
        if (text.len > 0) {
            TEST_ASSERT(offer_batch(&fixture, edits, CURSORS));
        }
        width += text.len;
    }
    assert_burst_text(&fixture, burst, CURSORS);
    u64 pasted = burst.paste + burst.again;
    TEST_ASSERT(add_store_bytes(&fixture.add) <= CURSORS * (pasted + (burst.keys * 7U)));
    TEST_ASSERT(slab_live_count(fixture.tree.nodes) <= CURSORS * (14U + (width / 1024U)));
    fixture_close(&fixture);
}

/**
 * verify a long burst of letters, letters typed after a paste, and two pastes whose joined
 * length would pass the run cap.
 */
static void test_rebuild_runs(void) {
    check_burst((Burst){ .keys = 1500 });
    check_burst((Burst){ .paste = 900, .keys = 100 });
    check_burst((Burst){ .paste = 600, .again = 700 });
}

/**
 * run all piece tree unit tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "empty_tree_and_queries", test_empty_tree },
        { "large_orig_and_paste_splits", test_large_paste_splits },
        { "utf8_snapping_persistence_and_compact", test_utf8_compact },
        { "lines_and_streaming_cursor", test_lines_stream_cursor },
        { "split_line_count_cost", test_split_cost },
        { "rebuild_choice", test_rebuild_choice },
        { "rebuild_keeps_runs", test_rebuild_runs },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
