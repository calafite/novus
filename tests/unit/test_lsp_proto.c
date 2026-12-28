/*
 * author: Walter Linhares
 * created: 2026-11-27
 * modified: 2026-12-28
 */
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/diag.h"
#include "lsp/encoding.h"
#include "lsp/frame.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp_test_internal.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <yyjson.h>

constexpr uint32_t RANDOM_ROUNDS = 400;

static PageList* list_of(const char* text) {
    PageList* list = nullptr;
    TEST_ASSERT(page_list_create(allocator_heap(), &list) == STATUS_OK);
    TEST_ASSERT(page_list_append(list, slice_from_cstr(text)) == STATUS_OK);
    return list;
}

static void test_frame_ready_and_split(void) {
    const char* wire = "Content-Length: 5\r\n\r\nhello";
    uint64_t total = strlen(wire);
    for (uint64_t cut = 0; cut < total; cut += 1U) {
        PageList* list = nullptr;
        TEST_ASSERT(page_list_create(allocator_heap(), &list) == STATUS_OK);
        TEST_ASSERT(page_list_append(list, slice_take(slice_from_cstr(wire), cut)) == STATUS_OK);
        LspFrame frame = { 0 };
        TEST_ASSERT(lsp_frame_parse(list, 0, &frame) == LSP_FRAME_NEED_MORE);
        TEST_ASSERT(page_list_append(list, slice_drop(slice_from_cstr(wire), cut)) == STATUS_OK);
        TEST_ASSERT(lsp_frame_parse(list, 0, &frame) == LSP_FRAME_READY);
        TEST_ASSERT(frame.body_len == 5U && frame.body_off == total - 5U);
        page_list_destroy(list);
    }
}

static void test_frame_coalesced(void) {
    PageList* list = list_of("Content-Length: 2\r\n\r\nabContent-Length: 3\r\n\r\nxyz");
    LspFrame frame = { 0 };
    TEST_ASSERT(lsp_frame_parse(list, 0, &frame) == LSP_FRAME_READY);
    TEST_ASSERT(frame.body_len == 2U);
    uint64_t next = frame.body_off + frame.body_len;
    TEST_ASSERT(lsp_frame_parse(list, next, &frame) == LSP_FRAME_READY);
    TEST_ASSERT(frame.body_len == 3U);
    TEST_ASSERT(frame.body_off + frame.body_len == page_list_length(list));
    page_list_destroy(list);
}

static void test_frame_headers(void) {
    LspFrame frame = { 0 };
    PageList* a = list_of("content-length: 1\r\nContent-Type: application/vscode-jsonrpc\r\n\r\nx");
    TEST_ASSERT(lsp_frame_parse(a, 0, &frame) == LSP_FRAME_READY);
    page_list_destroy(a);
    PageList* b = list_of("Content-Length:   4  \r\nX-Other: yes\r\n\r\nabcd");
    TEST_ASSERT(lsp_frame_parse(b, 0, &frame) == LSP_FRAME_READY && frame.body_len == 4U);
    page_list_destroy(b);
    PageList* c = list_of("Content-Length: 0\r\n\r\n");
    TEST_ASSERT(lsp_frame_parse(c, 0, &frame) == LSP_FRAME_READY && frame.body_len == 0);
    page_list_destroy(c);
}

static void test_frame_malformed(void) {
    static const char* const BAD[] = {
        "Content-Type: x\r\n\r\nbody",
        "Content-Length: abc\r\n\r\n",
        "Content-Length: -3\r\n\r\n",
        "Content-Length: 3\r\nContent-Length: 3\r\n\r\nabc",
        "Content-Length 3\r\n\r\nabc",
        "Content-Length: \r\n\r\n",
        "Content-Length: 99999999999999999999999\r\n\r\n",
    };
    for (uint32_t i = 0; i < sizeof(BAD) / sizeof(BAD[0]); i += 1U) {
        PageList* list = list_of(BAD[i]);
        LspFrame frame = { 0 };
        LspFrameStatus st = lsp_frame_parse(list, 0, &frame);
        TEST_ASSERT(st == LSP_FRAME_ERR_HEADER || st == LSP_FRAME_ERR_TOO_LARGE);
        page_list_destroy(list);
    }
}

static void test_frame_oversize(void) {
    PageList* big = list_of("Content-Length: 67108865\r\n\r\n");
    LspFrame frame = { 0 };
    TEST_ASSERT(lsp_frame_parse(big, 0, &frame) == LSP_FRAME_ERR_TOO_LARGE);
    page_list_destroy(big);
    PageList* edge = list_of("Content-Length: 67108864\r\n\r\n");
    TEST_ASSERT(lsp_frame_parse(edge, 0, &frame) == LSP_FRAME_NEED_MORE);
    page_list_destroy(edge);
    PageList* endless = nullptr;
    TEST_ASSERT(page_list_create(allocator_heap(), &endless) == STATUS_OK);
    for (uint32_t i = 0; i < 200U; i += 1U) {
        ByteSlice pad = slice_from_cstr("X-Pad: 0123456789\r\n");
        TEST_ASSERT(page_list_append(endless, pad) == STATUS_OK);
    }
    TEST_ASSERT(lsp_frame_parse(endless, 0, &frame) == LSP_FRAME_ERR_HEADER);
    page_list_destroy(endless);
    PageList* noise = list_of("garbage without any header terminator");
    TEST_ASSERT(lsp_frame_parse(noise, 0, &frame) == LSP_FRAME_NEED_MORE);
    page_list_destroy(noise);
}

static void test_frame_write_header(void) {
    PageList* out = nullptr;
    TEST_ASSERT(page_list_create(allocator_heap(), &out) == STATUS_OK);
    TEST_ASSERT(lsp_frame_write_header(out, 12345) == STATUS_OK);
    ByteBuffer* flat = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &flat) == STATUS_OK);
    TEST_ASSERT(page_list_flatten(out, flat) == STATUS_OK);
    TEST_ASSERT(
        slice_eq(byte_buffer_slice(flat), slice_from_cstr("Content-Length: 12345\r\n\r\n"))
    );
    byte_buffer_destroy(flat);
    page_list_destroy(out);
}

static void test_encoding_columns(void) {
    ByteSlice line = slice_from_cstr(
        "a\xC3\xA9"
        "\xF0\x9F\x98\x80"
        "z"
    );
    TEST_ASSERT(lsp_col_from_byte(line, 0, LSP_ENC_UTF16) == 0);
    TEST_ASSERT(lsp_col_from_byte(line, 1, LSP_ENC_UTF16) == 1);
    TEST_ASSERT(lsp_col_from_byte(line, 3, LSP_ENC_UTF16) == 2);
    TEST_ASSERT(lsp_col_from_byte(line, 7, LSP_ENC_UTF16) == 4);
    TEST_ASSERT(lsp_col_from_byte(line, 8, LSP_ENC_UTF16) == 5);
    TEST_ASSERT(lsp_col_from_byte(line, 7, LSP_ENC_UTF8) == 7);
    TEST_ASSERT(lsp_byte_from_col(line, 4, LSP_ENC_UTF16) == 7);
    TEST_ASSERT(lsp_byte_from_col(line, 3, LSP_ENC_UTF16) == 7);
    TEST_ASSERT(lsp_byte_from_col(line, 2, LSP_ENC_UTF16) == 3);
    TEST_ASSERT(lsp_byte_from_col(line, 5, LSP_ENC_UTF8) == 7);
    TEST_ASSERT(lsp_byte_from_col(line, 1000, LSP_ENC_UTF16) == line.len);
    TEST_ASSERT(lsp_byte_from_col(line, 1000, LSP_ENC_UTF8) == line.len);
}

static void test_encoding_invalid_bytes(void) {
    ByteSlice line = slice_from_parts(
        (const uint8_t*)"a\xFF"
                        "b",
        3
    );
    TEST_ASSERT(lsp_col_from_byte(line, 2, LSP_ENC_UTF16) == 2);
    TEST_ASSERT(lsp_col_from_byte(line, 2, LSP_ENC_UTF8) == 1U + LSP_RAW_BYTE_UTF8_UNITS);
    TEST_ASSERT(lsp_byte_from_col(line, 2, LSP_ENC_UTF16) == 2);
    TEST_ASSERT(lsp_byte_from_col(line, 4, LSP_ENC_UTF8) == 2);
    TEST_ASSERT(lsp_byte_from_col(line, 2, LSP_ENC_UTF8) == 2);
    TEST_ASSERT(lsp_byte_from_col(slice_empty(), 5, LSP_ENC_UTF16) == 0);
    TEST_ASSERT(lsp_col_from_byte(line, 99, LSP_ENC_UTF16) == 3);
}

static void test_encoding_names(void) {
    LspEncoding enc = LSP_ENC_UTF8;
    TEST_ASSERT(lsp_encoding_from_name(slice_from_cstr("utf-16"), &enc) && enc == LSP_ENC_UTF16);
    TEST_ASSERT(lsp_encoding_from_name(slice_from_cstr("utf-8"), &enc) && enc == LSP_ENC_UTF8);
    TEST_ASSERT(!lsp_encoding_from_name(slice_from_cstr("utf-32"), &enc));
    TEST_ASSERT(slice_eq(lsp_encoding_name(LSP_ENC_UTF8), slice_from_cstr("utf-8")));
}

static void test_mirror_lines_and_crlf(void) {
    LspMirror* m = nullptr;
    TEST_ASSERT(lsp_mirror_create(allocator_heap(), &m) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(m, slice_from_cstr("ab\r\ncd\nef")) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_line_count(m) == 3U);
    TEST_ASSERT(slice_eq(lsp_mirror_line(m, 0), slice_from_cstr("ab")));
    TEST_ASSERT(slice_eq(lsp_mirror_line(m, 1), slice_from_cstr("cd")));
    TEST_ASSERT(slice_eq(lsp_mirror_line(m, 2), slice_from_cstr("ef")));
    LspPos pos = { 0 };
    TEST_ASSERT(lsp_mirror_pos_from_byte(m, LSP_ENC_UTF16, 2, &pos));
    TEST_ASSERT(pos.line == 0 && pos.character == 2);
    TEST_ASSERT(!lsp_mirror_pos_from_byte(m, LSP_ENC_UTF16, 3, &pos));
    TEST_ASSERT(lsp_mirror_pos_from_byte(m, LSP_ENC_UTF16, 4, &pos));
    TEST_ASSERT(pos.line == 1 && pos.character == 0);
    TEST_ASSERT(lsp_mirror_pos_from_byte(m, LSP_ENC_UTF16, 9999, &pos));
    TEST_ASSERT(pos.line == 2 && pos.character == 2);
    TEST_ASSERT(lsp_mirror_byte_from_pos(m, LSP_ENC_UTF16, (LspPos){ 0, 99 }) == 2);
    TEST_ASSERT(lsp_mirror_byte_from_pos(m, LSP_ENC_UTF16, (LspPos){ 1, 1 }) == 5);
    TEST_ASSERT(lsp_mirror_byte_from_pos(m, LSP_ENC_UTF16, (LspPos){ 99, 0 }) == 9);
    TEST_ASSERT(lsp_mirror_byte_from_pos(m, LSP_ENC_UTF16, (LspPos){ 2, 99 }) == 9);
    lsp_mirror_destroy(m);
}

static void test_mirror_astral_positions(void) {
    LspMirror* m = nullptr;
    TEST_ASSERT(lsp_mirror_create(allocator_heap(), &m) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(m, slice_from_cstr("x\xF0\x9F\x98\x80y\nz")) == STATUS_OK);
    LspPos pos = { 0 };
    TEST_ASSERT(lsp_mirror_pos_from_byte(m, LSP_ENC_UTF16, 5, &pos) && pos.character == 3);
    TEST_ASSERT(lsp_mirror_pos_from_byte(m, LSP_ENC_UTF8, 5, &pos) && pos.character == 5);
    TEST_ASSERT(lsp_mirror_byte_from_pos(m, LSP_ENC_UTF16, (LspPos){ 0, 3 }) == 5);
    lsp_mirror_destroy(m);
}

/* The client side of the protocol, written independently of the library under test. */
static uint64_t ref_byte(ByteSlice text, uint32_t line, uint32_t col, LspEncoding enc) {
    uint64_t at = 0;
    for (uint32_t l = 0; l < line; l += 1U) {
        uint64_t nl = 0;
        if (!slice_find_byte(slice_drop(text, at), '\n', &nl)) {
            return text.len;
        }
        at += nl + 1U;
    }
    uint64_t end = at;
    while (end < text.len && text.ptr[end] != '\n') {
        end += 1U;
    }
    if (end > at && end < text.len && text.ptr[end - 1U] == '\r') {
        end -= 1U;
    }
    uint32_t units = 0;
    while (at < end && units < col) {
        uint8_t b = text.ptr[at];
        uint32_t n = b < 0x80U ? 1U : (b < 0xE0U ? 2U : (b < 0xF0U ? 3U : 4U));
        units += enc == LSP_ENC_UTF16 ? (n == 4U ? 2U : 1U) : n;
        at += n;
    }
    return at < end ? at : end;
}

static void ref_apply(ByteBuffer** text, yyjson_val* change, LspEncoding enc) {
    yyjson_val* range = yyjson_obj_get(change, "range");
    const char* ins = yyjson_get_str(yyjson_obj_get(change, "text"));
    uint64_t ins_len = yyjson_get_len(yyjson_obj_get(change, "text"));
    ByteSlice cur = byte_buffer_slice(*text);
    uint64_t from = 0;
    uint64_t to = cur.len;
    if (range != nullptr) {
        yyjson_val* a = yyjson_obj_get(range, "start");
        yyjson_val* b = yyjson_obj_get(range, "end");
        from = ref_byte(
            cur, (uint32_t)yyjson_get_uint(yyjson_obj_get(a, "line")),
            (uint32_t)yyjson_get_uint(yyjson_obj_get(a, "character")), enc
        );
        to = ref_byte(
            cur, (uint32_t)yyjson_get_uint(yyjson_obj_get(b, "line")),
            (uint32_t)yyjson_get_uint(yyjson_obj_get(b, "character")), enc
        );
    }
    ByteBuffer* next = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &next) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(next, slice_from_parts(cur.ptr, from)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(next, slice_from_parts((const u8*)ins, ins_len)) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_append(next, slice_from_parts(cur.ptr + to, cur.len - to)) == STATUS_OK
    );
    byte_buffer_destroy(*text);
    *text = next;
}

static uint64_t rng_next(uint64_t* state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static const char* const PIECES[] = {
    "a", "b", "x", " ", "\n", "\r\n", "\xC3\xA9", "\xF0\x9F\x98\x80", "foo",
};

static void random_text(uint64_t* rng, ByteBuffer* out, uint32_t pieces) {
    for (uint32_t i = 0; i < pieces; i += 1U) {
        const char* p = PIECES[rng_next(rng) % (sizeof(PIECES) / sizeof(PIECES[0]))];
        TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(p)) == STATUS_OK);
    }
}

static uint64_t boundary_at_or_after(ByteSlice text, uint64_t pos) {
    while (pos < text.len && (text.ptr[pos] & 0xC0U) == 0x80U) {
        pos += 1U;
    }
    return pos;
}

static void check_round(uint64_t* rng, LspEncoding enc, bool incremental) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    random_text(rng, text, 1U + (uint32_t)(rng_next(rng) % 24U));
    LspMirror* m = nullptr;
    TEST_ASSERT(lsp_mirror_create(allocator_heap(), &m) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(m, byte_buffer_slice(text)) == STATUS_OK);
    ByteBuffer* client = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &client) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(client, byte_buffer_slice(text)) == STATUS_OK);

    uint32_t want = 1U + (uint32_t)(rng_next(rng) % 5U);
    ByteBuffer* edits = nullptr;
    ByteBuffer* ins = nullptr;
    ByteBuffer* expect = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &edits) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &ins) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &expect) == STATUS_OK);
    uint64_t pos = 0;
    int64_t delta = 0;
    ByteSlice cur = byte_buffer_slice(text);
    for (uint32_t i = 0; i < want && pos <= cur.len; i += 1U) {
        uint64_t start = boundary_at_or_after(cur, pos + rng_next(rng) % 6U);
        if (start > cur.len) {
            break;
        }
        uint64_t stop = boundary_at_or_after(cur, start + rng_next(rng) % 5U);
        stop = stop > cur.len ? cur.len : stop;
        ByteBuffer* piece = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &piece) == STATUS_OK);
        if (rng_next(rng) % 3U != 0) {
            random_text(rng, piece, 1U + (uint32_t)(rng_next(rng) % 3U));
        }
        uint64_t piece_len = byte_buffer_length(piece);
        LspEdit e = {
            .pos = start,
            .del_len = stop - start,
            .ins_len = piece_len,
            .new_pos = (uint64_t)((int64_t)start + delta),
        };
        TEST_ASSERT(
            byte_buffer_append(edits, slice_from_parts((const u8*)&e, sizeof(e))) == STATUS_OK
        );
        TEST_ASSERT(byte_buffer_append(ins, byte_buffer_slice(piece)) == STATUS_OK);
        delta += (int64_t)piece_len - (int64_t)(stop - start);
        pos = stop;
        byte_buffer_destroy(piece);
    }
    uint64_t count = byte_buffer_length(edits) / sizeof(LspEdit);
    const LspEdit* list = (const LspEdit*)byte_buffer_data(edits);
    const u8* ins_data = byte_buffer_data(ins);
    uint64_t at = 0;
    uint64_t in_at = 0;
    byte_buffer_clear(expect);
    for (uint64_t i = 0; i < count; i += 1U) {
        TEST_ASSERT(
            byte_buffer_append(expect, slice_from_parts(cur.ptr + at, list[i].pos - at))
            == STATUS_OK
        );
        TEST_ASSERT(
            byte_buffer_append(expect, slice_from_parts(ins_data + in_at, list[i].ins_len))
            == STATUS_OK
        );
        in_at += list[i].ins_len;
        at = list[i].pos + list[i].del_len;
    }
    TEST_ASSERT(
        byte_buffer_append(expect, slice_from_parts(cur.ptr + at, cur.len - at)) == STATUS_OK
    );

    PageList* out = nullptr;
    TEST_ASSERT(page_list_create(allocator_heap(), &out) == STATUS_OK);
    bool need_full = false;
    ByteSlice ins_all = byte_buffer_slice(ins);
    LspMirrorApply apply = {
        .encoding = enc,
        .incremental = incremental,
        .edits = list,
        .count = count,
        .inserted = ins_all,
    };
    TEST_ASSERT(lsp_mirror_apply(m, &apply, out, &need_full) == STATUS_OK);
    TEST_ASSERT(slice_eq(lsp_mirror_text(m), byte_buffer_slice(expect)));
    TEST_ASSERT(lsp_mirror_line_count(m) > 0);
    if (incremental && !need_full && count > 0) {
        ByteBuffer* json = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &json) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(json, SLICE_LIT("[")) == STATUS_OK);
        TEST_ASSERT(page_list_flatten(out, json) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(json, SLICE_LIT("]")) == STATUS_OK);
        yyjson_doc* doc =
            yyjson_read((const char*)byte_buffer_data(json), byte_buffer_length(json), 0);
        TEST_ASSERT(doc != nullptr);
        yyjson_val* arr = yyjson_doc_get_root(doc);
        TEST_ASSERT(yyjson_arr_size(arr) == count);
        size_t idx = 0;
        size_t max = 0;
        yyjson_val* item = nullptr;
        yyjson_arr_foreach(arr, idx, max, item) {
            ref_apply(&client, item, enc);
        }
        TEST_ASSERT(slice_eq(byte_buffer_slice(client), byte_buffer_slice(expect)));
        yyjson_doc_free(doc);
        byte_buffer_destroy(json);
    }
    page_list_destroy(out);
    byte_buffer_destroy(edits);
    byte_buffer_destroy(ins);
    byte_buffer_destroy(expect);
    byte_buffer_destroy(client);
    byte_buffer_destroy(text);
    lsp_mirror_destroy(m);
}

static void test_mirror_random_edit_sets(void) {
    uint64_t rng = 0x9E3779B97F4A7C15ULL;
    for (uint32_t i = 0; i < RANDOM_ROUNDS; i += 1U) {
        check_round(&rng, LSP_ENC_UTF16, true);
        check_round(&rng, LSP_ENC_UTF8, true);
        check_round(&rng, LSP_ENC_UTF16, false);
    }
}

static void test_mirror_conflict_and_full(void) {
    LspMirror* m = nullptr;
    TEST_ASSERT(lsp_mirror_create(allocator_heap(), &m) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(m, slice_from_cstr("hello")) == STATUS_OK);
    PageList* out = nullptr;
    TEST_ASSERT(page_list_create(allocator_heap(), &out) == STATUS_OK);
    bool need_full = false;
    LspEdit past_end = { .pos = 4, .del_len = 5, .ins_len = 0, .new_pos = 4 };
    LspMirrorApply past_apply = {
        .encoding = LSP_ENC_UTF16,
        .incremental = true,
        .edits = &past_end,
        .count = 1,
        .inserted = slice_empty(),
    };
    TEST_ASSERT(lsp_mirror_apply(m, &past_apply, out, &need_full) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(slice_eq(lsp_mirror_text(m), slice_from_cstr("hello")));
    LspEdit wrong_ins = { .pos = 0, .del_len = 0, .ins_len = 3, .new_pos = 0 };
    LspMirrorApply wrong_apply = {
        .encoding = LSP_ENC_UTF16,
        .incremental = true,
        .edits = &wrong_ins,
        .count = 1,
        .inserted = slice_from_cstr("ab"),
    };
    TEST_ASSERT(lsp_mirror_apply(m, &wrong_apply, out, &need_full) == STATUS_ERR_CONFLICT);
    LspEdit overlap[2] = { { 0, 3, 0, 0 }, { 2, 1, 0, 0 } };
    LspMirrorApply overlap_apply = {
        .encoding = LSP_ENC_UTF16,
        .incremental = true,
        .edits = overlap,
        .count = 2,
        .inserted = slice_empty(),
    };
    TEST_ASSERT(lsp_mirror_apply(m, &overlap_apply, out, &need_full) == STATUS_ERR_CONFLICT);
    page_list_destroy(out);
    TEST_ASSERT(page_list_create(allocator_heap(), &out) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_emit_full(m, out) == STATUS_OK);
    ByteBuffer* flat = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &flat) == STATUS_OK);
    TEST_ASSERT(page_list_flatten(out, flat) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(flat), slice_from_cstr("{\"text\":\"hello\"}")));
    byte_buffer_destroy(flat);
    page_list_destroy(out);
    lsp_mirror_destroy(m);
}

static void test_mirror_crlf_split_needs_full(void) {
    LspMirror* m = nullptr;
    TEST_ASSERT(lsp_mirror_create(allocator_heap(), &m) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(m, slice_from_cstr("a\r\nb")) == STATUS_OK);
    PageList* out = nullptr;
    TEST_ASSERT(page_list_create(allocator_heap(), &out) == STATUS_OK);
    bool need_full = false;
    LspEdit e = { .pos = 2, .del_len = 0, .ins_len = 1, .new_pos = 2 };
    LspMirrorApply apply = {
        .encoding = LSP_ENC_UTF16,
        .incremental = true,
        .edits = &e,
        .count = 1,
        .inserted = slice_from_cstr("X"),
    };
    TEST_ASSERT(lsp_mirror_apply(m, &apply, out, &need_full) == STATUS_OK);
    TEST_ASSERT(need_full);
    TEST_ASSERT(slice_eq(lsp_mirror_text(m), slice_from_cstr("a\rX\nb")));
    page_list_destroy(out);
    lsp_mirror_destroy(m);
}

static void test_jsonw_escapes(void) {
    PageList* out = nullptr;
    TEST_ASSERT(page_list_create(allocator_heap(), &out) == STATUS_OK);
    ByteSlice text = slice_from_parts(
        (const uint8_t*)"a\"b\\c\n\t\x01\xFF"
                        "d",
        10
    );
    TEST_ASSERT(page_list_append(out, slice_empty()) == STATUS_OK);
    LspMirror* m = nullptr;
    TEST_ASSERT(lsp_mirror_create(allocator_heap(), &m) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(m, text) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_emit_full(m, out) == STATUS_OK);
    ByteBuffer* flat = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &flat) == STATUS_OK);
    TEST_ASSERT(page_list_flatten(out, flat) == STATUS_OK);
    yyjson_doc* doc = yyjson_read((const char*)byte_buffer_data(flat), byte_buffer_length(flat), 0);
    TEST_ASSERT(doc != nullptr);
    const char* got = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "text"));
    TEST_ASSERT(
        strncmp(
            got,
            "a\"b\\c\n\t\x01\xEF\xBF\xBD"
            "d",
            12
        )
        == 0
    );
    yyjson_doc_free(doc);
    byte_buffer_destroy(flat);
    page_list_destroy(out);
    lsp_mirror_destroy(m);
}

static void push_diag(
    LspDiagSet* set,
    uint64_t from,
    uint64_t to,
    LspSeverity sev,
    const char* msg
) {
    TEST_ASSERT(lsp_diags_push(set, from, to, sev, slice_from_cstr(msg)) == STATUS_OK);
}

static void test_diags_sorted_and_navigation(void) {
    LspDiagSet* set = nullptr;
    TEST_ASSERT(lsp_diags_create(allocator_heap(), &set) == STATUS_OK);
    push_diag(set, 30, 35, LSP_SEV_WARNING, "late");
    push_diag(set, 5, 9, LSP_SEV_ERROR, "early");
    push_diag(set, 5, 20, LSP_SEV_HINT, "wide");
    TEST_ASSERT(lsp_diags_finish(set) == STATUS_OK);
    TEST_ASSERT(lsp_diags_count(set) == 3U);
    const LspDiag* items = lsp_diags_items(set);
    TEST_ASSERT(items[0].start <= items[1].start && items[1].start <= items[2].start);
    TEST_ASSERT(
        lsp_diags_severity_count(set, LSP_SEV_ERROR) == 1U
        && lsp_diags_severity_count(set, LSP_SEV_WARNING) == 1U
    );
    TEST_ASSERT(
        lsp_diags_severity_count(set, LSP_SEV_HINT) == 1U
        && lsp_diags_severity_count(set, LSP_SEV_INFO) == 0
    );
    uint64_t at = lsp_diags_at(set, 6);
    TEST_ASSERT(at != UINT64_MAX && items[at].severity == LSP_SEV_ERROR);
    TEST_ASSERT(lsp_diags_at(set, 100) == UINT64_MAX);
    uint64_t next = lsp_diags_neighbor(set, 5, true);
    TEST_ASSERT(items[next].start == 30U);
    uint64_t wrap = lsp_diags_neighbor(set, 30, true);
    TEST_ASSERT(items[wrap].start == 5U);
    uint64_t prev = lsp_diags_neighbor(set, 30, false);
    TEST_ASSERT(items[prev].start == 5U);
    TEST_ASSERT(slice_eq(lsp_diag_message(set, &items[2]), slice_from_cstr("late")));
    lsp_diags_clear(set);
    TEST_ASSERT(lsp_diags_count(set) == 0 && lsp_diags_severity_count(set, LSP_SEV_ERROR) == 0);
    lsp_diags_destroy(set);
}

static void test_diags_limits(void) {
    LspDiagSet* set = nullptr;
    TEST_ASSERT(lsp_diags_create(allocator_heap(), &set) == STATUS_OK);
    for (uint32_t i = 0; i < LSP_DIAGS_MAX + 50U; i += 1U) {
        push_diag(set, i, i + 1U, LSP_SEV_INFO, "m");
    }
    TEST_ASSERT(lsp_diags_finish(set) == STATUS_OK);
    TEST_ASSERT(lsp_diags_count(set) == LSP_DIAGS_MAX);
    lsp_diags_clear(set);
    char big[LSP_DIAG_MESSAGE_MAX + 100U];
    memset(big, 'q', sizeof(big) - 1U);
    big[sizeof(big) - 1U] = 0;
    push_diag(set, 0, 1, LSP_SEV_ERROR, big);
    TEST_ASSERT(lsp_diags_finish(set) == STATUS_OK);
    TEST_ASSERT(lsp_diag_message(set, &lsp_diags_items(set)[0]).len <= LSP_DIAG_MESSAGE_MAX);
    lsp_diags_destroy(set);
}

static void test_server_fsm_transitions(void) {
    static const struct {
        LspServerState from;
        LspServerEvent event;
        ExecStatus status;
        LspServerState to;
    } TABLE[] = {
        { LSP_SRV_FREE, LSP_SRV_EVT_START, STATUS_OK, LSP_SRV_STARTING },
        { LSP_SRV_FREE, LSP_SRV_EVT_READY, STATUS_ERR_CONFLICT, LSP_SRV_FREE },
        { LSP_SRV_FREE, LSP_SRV_EVT_STOP, STATUS_ERR_CONFLICT, LSP_SRV_FREE },
        { LSP_SRV_FREE, LSP_SRV_EVT_EXITED, STATUS_ERR_CONFLICT, LSP_SRV_FREE },
        { LSP_SRV_FREE, LSP_SRV_EVT_RESET, STATUS_OK, LSP_SRV_FREE },
        { LSP_SRV_STARTING, LSP_SRV_EVT_START, STATUS_ERR_CONFLICT, LSP_SRV_STARTING },
        { LSP_SRV_STARTING, LSP_SRV_EVT_READY, STATUS_OK, LSP_SRV_RUNNING },
        { LSP_SRV_STARTING, LSP_SRV_EVT_STOP, STATUS_OK, LSP_SRV_STOPPING },
        { LSP_SRV_STARTING, LSP_SRV_EVT_EXITED, STATUS_OK, LSP_SRV_FREE },
        { LSP_SRV_STARTING, LSP_SRV_EVT_RESET, STATUS_OK, LSP_SRV_FREE },
        { LSP_SRV_RUNNING, LSP_SRV_EVT_START, STATUS_ERR_CONFLICT, LSP_SRV_RUNNING },
        { LSP_SRV_RUNNING, LSP_SRV_EVT_READY, STATUS_ERR_CONFLICT, LSP_SRV_RUNNING },
        { LSP_SRV_RUNNING, LSP_SRV_EVT_STOP, STATUS_OK, LSP_SRV_STOPPING },
        { LSP_SRV_RUNNING, LSP_SRV_EVT_EXITED, STATUS_OK, LSP_SRV_FREE },
        { LSP_SRV_RUNNING, LSP_SRV_EVT_RESET, STATUS_OK, LSP_SRV_FREE },
        { LSP_SRV_STOPPING, LSP_SRV_EVT_START, STATUS_ERR_CONFLICT, LSP_SRV_STOPPING },
        { LSP_SRV_STOPPING, LSP_SRV_EVT_READY, STATUS_ERR_CONFLICT, LSP_SRV_STOPPING },
        { LSP_SRV_STOPPING, LSP_SRV_EVT_STOP, STATUS_ERR_CONFLICT, LSP_SRV_STOPPING },
        { LSP_SRV_STOPPING, LSP_SRV_EVT_EXITED, STATUS_OK, LSP_SRV_FREE },
        { LSP_SRV_STOPPING, LSP_SRV_EVT_RESET, STATUS_OK, LSP_SRV_FREE },
    };
    TEST_ASSERT(lsp_server_transition(nullptr, LSP_SRV_EVT_START) == STATUS_ERR_INVALID);
    for (u32 index = 0; index < sizeof(TABLE) / sizeof(TABLE[0]); index += 1U) {
        LspServerState state = TABLE[index].from;
        ExecStatus got = lsp_server_transition(&state, TABLE[index].event);
        TEST_ASSERT(got == TABLE[index].status);
        TEST_ASSERT(state == TABLE[index].to);
    }
}

static void test_doc_fsm_transitions(void) {
    static const struct {
        LspDocState from;
        LspDocEvent event;
        ExecStatus status;
        LspDocState to;
    } TABLE[] = {
        { LSP_DOC_NONE, LSP_DOC_EVT_ATTACH, STATUS_OK, LSP_DOC_PENDING },
        { LSP_DOC_NONE, LSP_DOC_EVT_OPENED, STATUS_ERR_CONFLICT, LSP_DOC_NONE },
        { LSP_DOC_NONE, LSP_DOC_EVT_DETACH, STATUS_ERR_CONFLICT, LSP_DOC_NONE },
        { LSP_DOC_NONE, LSP_DOC_EVT_RESET, STATUS_OK, LSP_DOC_NONE },
        { LSP_DOC_PENDING, LSP_DOC_EVT_ATTACH, STATUS_ERR_CONFLICT, LSP_DOC_PENDING },
        { LSP_DOC_PENDING, LSP_DOC_EVT_OPENED, STATUS_OK, LSP_DOC_OPEN },
        { LSP_DOC_PENDING, LSP_DOC_EVT_DETACH, STATUS_OK, LSP_DOC_NONE },
        { LSP_DOC_PENDING, LSP_DOC_EVT_RESET, STATUS_OK, LSP_DOC_NONE },
        { LSP_DOC_OPEN, LSP_DOC_EVT_ATTACH, STATUS_ERR_CONFLICT, LSP_DOC_OPEN },
        { LSP_DOC_OPEN, LSP_DOC_EVT_OPENED, STATUS_ERR_CONFLICT, LSP_DOC_OPEN },
        { LSP_DOC_OPEN, LSP_DOC_EVT_DETACH, STATUS_OK, LSP_DOC_NONE },
        { LSP_DOC_OPEN, LSP_DOC_EVT_RESET, STATUS_OK, LSP_DOC_NONE },
    };
    TEST_ASSERT(lsp_doc_transition(nullptr, LSP_DOC_EVT_ATTACH) == STATUS_ERR_INVALID);
    for (u32 index = 0; index < sizeof(TABLE) / sizeof(TABLE[0]); index += 1U) {
        LspDocState state = TABLE[index].from;
        ExecStatus got = lsp_doc_transition(&state, TABLE[index].event);
        TEST_ASSERT(got == TABLE[index].status);
        TEST_ASSERT(state == TABLE[index].to);
    }
}

static const TestCase CASES[] = {
    { "frame_ready_and_split", test_frame_ready_and_split },
    { "frame_coalesced", test_frame_coalesced },
    { "frame_headers", test_frame_headers },
    { "frame_malformed", test_frame_malformed },
    { "frame_oversize", test_frame_oversize },
    { "frame_write_header", test_frame_write_header },
    { "encoding_columns", test_encoding_columns },
    { "encoding_invalid_bytes", test_encoding_invalid_bytes },
    { "encoding_names", test_encoding_names },
    { "mirror_lines_and_crlf", test_mirror_lines_and_crlf },
    { "mirror_astral_positions", test_mirror_astral_positions },
    { "mirror_random_edit_sets", test_mirror_random_edit_sets },
    { "mirror_conflict_and_full", test_mirror_conflict_and_full },
    { "mirror_crlf_split_needs_full", test_mirror_crlf_split_needs_full },
    { "jsonw_escapes", test_jsonw_escapes },
    { "diags_sorted_and_navigation", test_diags_sorted_and_navigation },
    { "diags_limits", test_diags_limits },
    { "server_fsm_transitions", test_server_fsm_transitions },
    { "doc_fsm_transitions", test_doc_fsm_transitions },
};

int main(void) {
    test_run_all(CASES, (uint32_t)(sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
