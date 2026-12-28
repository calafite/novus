/*
 * author: Walter Linhares
 * created: 2026-09-12
 * modified: 2026-12-28
 */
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

#include <stdint.h>

static void assert_tree_matches_slice(const PieceTree* tree, NodeId root, ByteSlice expected) {
    piece_tree_verify_invariants(tree, root);
    uint64_t total = piece_tree_total_bytes(tree, root);
    TEST_ASSERT(total == expected.len);
    if (total == 0) {
        return;
    }
    ByteBuffer* buf = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &buf) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(buf, total) == STATUS_OK);
    TEST_ASSERT(piece_tree_read(tree, root, 0, total, byte_buffer_mutable_data(buf)) == STATUS_OK);
    TEST_ASSERT(slice_eq(slice_from_parts(byte_buffer_data(buf), total), expected));
    byte_buffer_destroy(buf);
}

static void test_empty_tree_and_queries(void) {
    OrigStore orig = { 0 };
    AddStore add = { 0 };
    PieceTree tree = { 0 };
    orig_store_init_empty(&orig, allocator_heap());
    add_store_init(&add, allocator_heap());
    TEST_ASSERT(piece_tree_init(&tree, allocator_heap(), &orig, &add, 16) == STATUS_OK);

    NodeId root = NODE_NULL;
    TEST_ASSERT(piece_tree_build_orig(&tree, &root) == STATUS_OK);
    TEST_ASSERT(node_id_is_null(root));
    assert_tree_matches_slice(&tree, root, slice_empty());
    TEST_ASSERT(piece_tree_line_count(&tree, root) == 1);

    uint64_t off = 99;
    TEST_ASSERT(piece_tree_line_start(&tree, root, 0, &off) == STATUS_OK);
    TEST_ASSERT(off == 0);
    TEST_ASSERT(piece_tree_line_start(&tree, root, 1, &off) == STATUS_ERR_INVALID);

    uint64_t lstart = 99;
    uint64_t lend = 99;
    TEST_ASSERT(piece_tree_line_range(&tree, root, 0, &lstart, &lend) == STATUS_OK);
    TEST_ASSERT(lstart == 0 && lend == 0);

    uint64_t line_idx = 99;
    uint64_t line_start = 99;
    TEST_ASSERT(piece_tree_byte_to_line(&tree, root, 0, &line_idx, &line_start) == STATUS_OK);
    TEST_ASSERT(line_idx == 0 && line_start == 0);
    TEST_ASSERT(
        piece_tree_byte_to_line(&tree, root, 1, &line_idx, &line_start) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(piece_tree_read(&tree, root, 0, 0, nullptr) == STATUS_OK);

    piece_tree_destroy(&tree);
    add_store_destroy(&add);
    orig_store_destroy(&orig);
}

static void test_large_orig_and_paste_splits(void) {
    constexpr uint64_t ORIG_SIZE = 200000ULL;
    ByteBuffer* orig_buf = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &orig_buf) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(orig_buf, ORIG_SIZE) == STATUS_OK);
    u8* orig_data = byte_buffer_mutable_data(orig_buf);
    for (uint64_t i = 0; i < ORIG_SIZE; i += 1) {
        if ((i % 73ULL) == 72ULL) {
            orig_data[i] = '\n';
        } else {
            orig_data[i] = (uint8_t)('a' + (i % 26ULL));
        }
    }
    uint64_t pos_mid = 65534ULL;
    orig_data[pos_mid] = 0xE2U;
    orig_data[pos_mid + 1ULL] = 0x82U;
    orig_data[pos_mid + 2ULL] = 0xACU;
    for (uint64_t i = 61000ULL; i < 66000ULL; i += 1) {
        if (orig_data[i] == '\n') {
            orig_data[i] = 'z';
        }
    }

    OrigStore orig = { 0 };
    AddStore add = { 0 };
    PieceTree tree = { 0 };
    orig_store_init_empty(&orig, allocator_heap());
    TEST_ASSERT(
        orig_store_from_slice(&orig, slice_from_parts(byte_buffer_data(orig_buf), ORIG_SIZE))
        == STATUS_OK
    );
    add_store_init(&add, allocator_heap());
    TEST_ASSERT(piece_tree_init(&tree, allocator_heap(), &orig, &add, 16) == STATUS_OK);

    NodeId root0 = NODE_NULL;
    TEST_ASSERT(piece_tree_build_orig(&tree, &root0) == STATUS_OK);
    assert_tree_matches_slice(
        &tree, root0, slice_from_parts(byte_buffer_data(orig_buf), ORIG_SIZE)
    );
    TEST_ASSERT(slab_live_count(tree.nodes) >= 4);

    constexpr uint64_t PASTE_SIZE = 150000ULL;
    ByteBuffer* paste_buf = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &paste_buf) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(paste_buf, PASTE_SIZE) == STATUS_OK);
    u8* paste_data = byte_buffer_mutable_data(paste_buf);
    for (uint64_t i = 0; i < PASTE_SIZE; i += 1) {
        paste_data[i] = (i % 120ULL == 119ULL) ? '\n' : 'X';
    }

    NodeId root1 = root0;
    uint64_t actual_pos = 0;
    PieceInsertSpec paste_spec = {
        .generation = 1,
        .offset = pos_mid + 1ULL,
        .text = slice_from_parts(byte_buffer_data(paste_buf), PASTE_SIZE),
    };
    TEST_ASSERT(piece_tree_insert(&tree, &root1, paste_spec, &actual_pos) == STATUS_OK);
    TEST_ASSERT(actual_pos == pos_mid);

    ByteBuffer* expected1 = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &expected1) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_append(expected1, slice_from_parts(byte_buffer_data(orig_buf), pos_mid))
        == STATUS_OK
    );
    TEST_ASSERT(
        byte_buffer_append(expected1, slice_from_parts(byte_buffer_data(paste_buf), PASTE_SIZE))
        == STATUS_OK
    );
    TEST_ASSERT(
        byte_buffer_append(
            expected1, slice_from_parts(byte_buffer_data(orig_buf) + pos_mid, ORIG_SIZE - pos_mid)
        )
        == STATUS_OK
    );
    assert_tree_matches_slice(&tree, root1, byte_buffer_slice(expected1));
    assert_tree_matches_slice(
        &tree, root0, slice_from_parts(byte_buffer_data(orig_buf), ORIG_SIZE)
    );

    byte_buffer_destroy(expected1);
    byte_buffer_destroy(paste_buf);
    byte_buffer_destroy(orig_buf);
    piece_tree_destroy(&tree);
    add_store_destroy(&add);
    orig_store_destroy(&orig);
}

static void test_utf8_snapping_persistence_and_compact(void) {
    ByteSlice init_s = slice_from_cstr(
        "a\xE2\x82\xAC\xF0\x9F\x98\x80"
        "b\nline2\nline3"
    );
    OrigStore orig = { 0 };
    AddStore add = { 0 };
    PieceTree tree = { 0 };
    orig_store_init_empty(&orig, allocator_heap());
    TEST_ASSERT(orig_store_from_slice(&orig, init_s) == STATUS_OK);
    add_store_init(&add, allocator_heap());
    TEST_ASSERT(piece_tree_init(&tree, allocator_heap(), &orig, &add, 8) == STATUS_OK);

    NodeId gen0 = NODE_NULL;
    TEST_ASSERT(piece_tree_build_orig(&tree, &gen0) == STATUS_OK);
    assert_tree_matches_slice(&tree, gen0, init_s);

    NodeId gen1 = gen0;
    uint64_t ins_pos = 0;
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
    uint64_t del_pos = del_span.offset;
    uint64_t del_len = del_span.length;
    TEST_ASSERT(del_pos == 4);
    TEST_ASSERT(del_len == 7);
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
    del_pos = del_span.offset;
    del_len = del_span.length;
    TEST_ASSERT(del_pos == 6);
    TEST_ASSERT(del_len == 5);
    ByteSlice gen3_expected = slice_from_cstr("a!@#b\nMIDDLE\nNEW\nline3");
    assert_tree_matches_slice(&tree, gen3, gen3_expected);

    NodeId gen4 = gen3;
    uint32_t live_before_open = slab_live_count(tree.nodes);
    PieceInsertSpec ins4 = { .generation = 4, .offset = 0, .text = slice_from_cstr("TEMP") };
    PieceDeleteSpec del4 = { .generation = 4, .offset = 0, .length = 4 };
    TEST_ASSERT(piece_tree_insert(&tree, &gen4, ins4, &ins_pos) == STATUS_OK);
    TEST_ASSERT(piece_tree_delete(&tree, &gen4, del4, &del_span) == STATUS_OK);
    uint32_t live_before_compact = slab_live_count(tree.nodes);
    TEST_ASSERT(live_before_compact >= live_before_open);
    assert_tree_matches_slice(&tree, gen4, gen3_expected);

    NodeId roots[4] = { gen0, gen1, gen2, gen3 };
    TEST_ASSERT(piece_tree_compact(&tree, roots, 4) == STATUS_OK);
    TEST_ASSERT(slab_live_count(tree.nodes) <= live_before_compact);
    TEST_ASSERT(slab_live_count(tree.nodes) <= slab_capacity(tree.nodes));
    assert_tree_matches_slice(&tree, roots[0], init_s);
    assert_tree_matches_slice(&tree, roots[1], gen1_expected);
    assert_tree_matches_slice(&tree, roots[2], gen2_expected);
    assert_tree_matches_slice(&tree, roots[3], gen3_expected);

    NodeId emptied = roots[3];
    PieceDeleteSpec del5 = { .generation = 5, .offset = 0, .length = gen3_expected.len };
    TEST_ASSERT(piece_tree_delete(&tree, &emptied, del5, &del_span) == STATUS_OK);
    TEST_ASSERT(node_id_is_null(emptied));
    assert_tree_matches_slice(&tree, emptied, slice_empty());

    piece_tree_destroy(&tree);
    add_store_destroy(&add);
    orig_store_destroy(&orig);
}

static void test_lines_and_streaming_cursor(void) {
    OrigStore orig = { 0 };
    AddStore add = { 0 };
    PieceTree tree = { 0 };
    orig_store_init_empty(&orig, allocator_heap());
    add_store_init(&add, allocator_heap());
    TEST_ASSERT(orig_store_from_slice(&orig, slice_from_cstr("alpha\nbeta\n\ngamma")) == STATUS_OK);
    TEST_ASSERT(piece_tree_init(&tree, allocator_heap(), &orig, &add, 16) == STATUS_OK);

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

    uint64_t expected_starts[4] = { 0, 6, 25, 26 };
    uint64_t expected_ends[4] = { 5, 24, 25, 31 };
    for (uint64_t i = 0; i < 4; i += 1) {
        uint64_t s = 0;
        uint64_t e = 0;
        TEST_ASSERT(piece_tree_line_start(&tree, root, i, &s) == STATUS_OK);
        TEST_ASSERT(s == expected_starts[i]);
        TEST_ASSERT(piece_tree_line_range(&tree, root, i, &s, &e) == STATUS_OK);
        TEST_ASSERT(s == expected_starts[i] && e == expected_ends[i]);
    }
    uint64_t l_idx = 0;
    uint64_t l_start = 0;
    TEST_ASSERT(piece_tree_byte_to_line(&tree, root, 24, &l_idx, &l_start) == STATUS_OK);
    TEST_ASSERT(l_idx == 1 && l_start == 6);
    TEST_ASSERT(piece_tree_byte_to_line(&tree, root, 25, &l_idx, &l_start) == STATUS_OK);
    TEST_ASSERT(l_idx == 2 && l_start == 25);
    TEST_ASSERT(piece_tree_byte_to_line(&tree, root, 31, &l_idx, &l_start) == STATUS_OK);
    TEST_ASSERT(l_idx == 3 && l_start == 26);

    PieceCursor cur = { 0 };
    piece_cursor_seek(&cur, &tree, root, 0);
    Utf8StreamDecoder dec = { 0 };
    utf8_stream_init(&dec);
    GraphemeState gs = { 0 };
    grapheme_state_init(&gs);

    uint64_t stream_breaks[64] = { 0 };
    uint32_t stream_break_count = 0;
    uint64_t emitted = 0;
    ByteSlice chunk = slice_empty();
    while (piece_cursor_next_chunk(&cur, &chunk)) {
        TextToken tok = { 0 };
        while (utf8_stream_next(&dec, &chunk, cur.pos >= cur.total_bytes, &tok)) {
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

    uint64_t flat_pos = 0;
    uint32_t flat_idx = 0;
    while (flat_pos < full.len) {
        TEST_ASSERT(flat_idx < stream_break_count);
        TEST_ASSERT(stream_breaks[flat_idx] == flat_pos);
        flat_idx += 1;
        flat_pos = grapheme_next_break(full, flat_pos);
    }
    TEST_ASSERT(flat_idx == stream_break_count);

    ByteBuffer* rev_buf = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &rev_buf) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(rev_buf, full.len) == STATUS_OK);
    u8* rev_data = byte_buffer_mutable_data(rev_buf);
    uint64_t rev_write = full.len;
    piece_cursor_seek(&cur, &tree, root, full.len);
    while (piece_cursor_prev_chunk(&cur, &chunk)) {
        TEST_ASSERT(chunk.len <= rev_write);
        rev_write -= chunk.len;
        core_memcpy(rev_data + rev_write, chunk.ptr, chunk.len);
    }
    TEST_ASSERT(rev_write == 0);
    TEST_ASSERT(slice_eq(slice_from_parts(byte_buffer_data(rev_buf), full.len), full));

    byte_buffer_destroy(rev_buf);
    piece_tree_destroy(&tree);
    add_store_destroy(&add);
    orig_store_destroy(&orig);
}

int main(void) {
    const TestCase cases[] = {
        { "empty_tree_and_queries", test_empty_tree_and_queries },
        { "large_orig_and_paste_splits", test_large_orig_and_paste_splits },
        { "utf8_snapping_persistence_and_compact", test_utf8_snapping_persistence_and_compact },
        { "lines_and_streaming_cursor", test_lines_and_streaming_cursor },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
