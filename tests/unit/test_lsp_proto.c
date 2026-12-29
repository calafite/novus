/*
 * author: Walter Linhares
 * created: 2026-11-27
 * modified: 2026-12-29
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

constexpr u32 RANDOM_ROUNDS = 400;

/**
 * allocate a page list populated with the supplied text.
 *
 * @param text null-terminated content to append
 * @return initialized page list owned by the caller
 */
static PageList* list_of(const char* text) {
    PageList* list = nullptr;
    TEST_ASSERT(page_list_create(test_allocator(), &list) == STATUS_OK);
    TEST_ASSERT(page_list_append(list, slice_from_cstr(text)) == STATUS_OK);
    return list;
}

/**
 * verify frame parsing handles every single split boundary across header and body.
 */
static void test_frame_split(void) {
    const char* wire = "Content-Length: 5\r\n\r\nhello";
    u64 total = strlen(wire);
    for (u64 cut = 0; cut < total; cut += 1U) {
        PageList* list = nullptr;
        TEST_ASSERT(page_list_create(test_allocator(), &list) == STATUS_OK);
        TEST_ASSERT(page_list_append(list, slice_take(slice_from_cstr(wire), cut)) == STATUS_OK);
        LspFrame frame = { 0 };
        TEST_ASSERT(lsp_frame_parse(list, 0, &frame) == LSP_FRAME_NEED_MORE);
        TEST_ASSERT(page_list_append(list, slice_drop(slice_from_cstr(wire), cut)) == STATUS_OK);
        TEST_ASSERT(lsp_frame_parse(list, 0, &frame) == LSP_FRAME_READY);
        TEST_ASSERT(frame.body_len == 5U && frame.body_off == total - 5U);
        page_list_destroy(list);
    }
}

/**
 * verify sequential frame parsing decodes coalesced wire frames.
 */
static void test_frame_coalesced(void) {
    PageList* list = list_of("Content-Length: 2\r\n\r\nabContent-Length: 3\r\n\r\nxyz");
    LspFrame frame = { 0 };
    TEST_ASSERT(lsp_frame_parse(list, 0, &frame) == LSP_FRAME_READY);
    TEST_ASSERT(frame.body_len == 2U);
    u64 next = frame.body_off + frame.body_len;
    TEST_ASSERT(lsp_frame_parse(list, next, &frame) == LSP_FRAME_READY);
    TEST_ASSERT(frame.body_len == 3U);
    TEST_ASSERT(frame.body_off + frame.body_len == page_list_length(list));
    page_list_destroy(list);
}

/**
 * verify case-insensitive content-length headers, whitespace, and zero-length bodies.
 */
static void test_frame_headers(void) {
    LspFrame frame = { 0 };
    PageList* first =
        list_of("content-length: 1\r\nContent-Type: application/vscode-jsonrpc\r\n\r\nx");
    TEST_ASSERT(lsp_frame_parse(first, 0, &frame) == LSP_FRAME_READY);
    page_list_destroy(first);
    PageList* second = list_of("Content-Length:   4  \r\nX-Other: yes\r\n\r\nabcd");
    TEST_ASSERT(lsp_frame_parse(second, 0, &frame) == LSP_FRAME_READY && frame.body_len == 4U);
    page_list_destroy(second);
    PageList* third = list_of("Content-Length: 0\r\n\r\n");
    TEST_ASSERT(lsp_frame_parse(third, 0, &frame) == LSP_FRAME_READY && frame.body_len == 0);
    page_list_destroy(third);
}

/**
 * verify malformed frame headers are rejected.
 */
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
    for (u32 index = 0; index < sizeof(BAD) / sizeof(BAD[0]); index += 1U) {
        PageList* list = list_of(BAD[index]);
        LspFrame frame = { 0 };
        LspFrameStatus status = lsp_frame_parse(list, 0, &frame);
        TEST_ASSERT(status == LSP_FRAME_ERR_HEADER || status == LSP_FRAME_ERR_TOO_LARGE);
        page_list_destroy(list);
    }
}

/**
 * verify body size limits and unbounded header rejection.
 */
static void test_frame_oversize(void) {
    PageList* big = list_of("Content-Length: 67108865\r\n\r\n");
    LspFrame frame = { 0 };
    TEST_ASSERT(lsp_frame_parse(big, 0, &frame) == LSP_FRAME_ERR_TOO_LARGE);
    page_list_destroy(big);
    PageList* edge = list_of("Content-Length: 67108864\r\n\r\n");
    TEST_ASSERT(lsp_frame_parse(edge, 0, &frame) == LSP_FRAME_NEED_MORE);
    page_list_destroy(edge);
    PageList* endless = nullptr;
    TEST_ASSERT(page_list_create(test_allocator(), &endless) == STATUS_OK);
    for (u32 index = 0; index < 200U; index += 1U) {
        ByteSlice pad = slice_from_cstr("X-Pad: 0123456789\r\n");
        TEST_ASSERT(page_list_append(endless, pad) == STATUS_OK);
    }
    TEST_ASSERT(lsp_frame_parse(endless, 0, &frame) == LSP_FRAME_ERR_HEADER);
    page_list_destroy(endless);
    PageList* noise = list_of("garbage without any header terminator");
    TEST_ASSERT(lsp_frame_parse(noise, 0, &frame) == LSP_FRAME_NEED_MORE);
    page_list_destroy(noise);
}

/**
 * verify framing header formatting matches the json-rpc wire format.
 */
static void test_frame_write_header(void) {
    PageList* out = nullptr;
    TEST_ASSERT(page_list_create(test_allocator(), &out) == STATUS_OK);
    TEST_ASSERT(lsp_frame_write_header(out, 12345) == STATUS_OK);
    ByteBuffer* flat = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &flat) == STATUS_OK);
    TEST_ASSERT(page_list_flatten(out, flat) == STATUS_OK);
    TEST_ASSERT(
        slice_eq(byte_buffer_slice(flat), slice_from_cstr("Content-Length: 12345\r\n\r\n"))
    );
    byte_buffer_destroy(flat);
    page_list_destroy(out);
}

/**
 * verify utf-8 and utf-16 column conversions across multibyte and astral runes.
 */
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

/**
 * verify column and byte conversions clamp safely around invalid utf-8 bytes.
 */
static void test_encoding_invalid_bytes(void) {
    ByteSlice line = slice_from_parts(
        reinterpret_cast(
            const u8*, "a\xFF"
                       "b"
        ),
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

/**
 * verify encoding name parsing and reverse lookup.
 */
static void test_encoding_names(void) {
    LspEncoding enc = LSP_ENC_UTF8;
    TEST_ASSERT(lsp_encoding_from_name(slice_from_cstr("utf-16"), &enc) && enc == LSP_ENC_UTF16);
    TEST_ASSERT(lsp_encoding_from_name(slice_from_cstr("utf-8"), &enc) && enc == LSP_ENC_UTF8);
    TEST_ASSERT(!lsp_encoding_from_name(slice_from_cstr("utf-32"), &enc));
    TEST_ASSERT(slice_eq(lsp_encoding_name(LSP_ENC_UTF8), slice_from_cstr("utf-8")));
}

/**
 * verify mirror line splitting and crlf position mapping.
 */
static void test_mirror_crlf(void) {
    LspMirror* mirror = nullptr;
    TEST_ASSERT(lsp_mirror_create(test_allocator(), &mirror) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(mirror, slice_from_cstr("ab\r\ncd\nef")) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_line_count(mirror) == 3U);
    TEST_ASSERT(slice_eq(lsp_mirror_line(mirror, 0), slice_from_cstr("ab")));
    TEST_ASSERT(slice_eq(lsp_mirror_line(mirror, 1), slice_from_cstr("cd")));
    TEST_ASSERT(slice_eq(lsp_mirror_line(mirror, 2), slice_from_cstr("ef")));
    LspPos pos = { 0 };
    TEST_ASSERT(lsp_mirror_to_pos(mirror, LSP_ENC_UTF16, 2, &pos));
    TEST_ASSERT(pos.line == 0 && pos.character == 2);
    TEST_ASSERT(!lsp_mirror_to_pos(mirror, LSP_ENC_UTF16, 3, &pos));
    TEST_ASSERT(lsp_mirror_to_pos(mirror, LSP_ENC_UTF16, 4, &pos));
    TEST_ASSERT(pos.line == 1 && pos.character == 0);
    TEST_ASSERT(lsp_mirror_to_pos(mirror, LSP_ENC_UTF16, 9999, &pos));
    TEST_ASSERT(pos.line == 2 && pos.character == 2);
    TEST_ASSERT(lsp_mirror_to_byte(mirror, LSP_ENC_UTF16, (LspPos){ 0, 99 }) == 2);
    TEST_ASSERT(lsp_mirror_to_byte(mirror, LSP_ENC_UTF16, (LspPos){ 1, 1 }) == 5);
    TEST_ASSERT(lsp_mirror_to_byte(mirror, LSP_ENC_UTF16, (LspPos){ 99, 0 }) == 9);
    TEST_ASSERT(lsp_mirror_to_byte(mirror, LSP_ENC_UTF16, (LspPos){ 2, 99 }) == 9);
    lsp_mirror_destroy(mirror);
}

/**
 * verify mirror position mapping handles astral utf-16 surrogate pairs.
 */
static void test_mirror_astral_positions(void) {
    LspMirror* mirror = nullptr;
    TEST_ASSERT(lsp_mirror_create(test_allocator(), &mirror) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(mirror, slice_from_cstr("x\xF0\x9F\x98\x80y\nz")) == STATUS_OK);
    LspPos pos = { 0 };
    TEST_ASSERT(lsp_mirror_to_pos(mirror, LSP_ENC_UTF16, 5, &pos) && pos.character == 3);
    TEST_ASSERT(lsp_mirror_to_pos(mirror, LSP_ENC_UTF8, 5, &pos) && pos.character == 5);
    TEST_ASSERT(lsp_mirror_to_byte(mirror, LSP_ENC_UTF16, (LspPos){ 0, 3 }) == 5);
    lsp_mirror_destroy(mirror);
}

/**
 * decode the utf-8 byte length implied by a leading byte.
 *
 * @param lead leading byte of a utf-8 sequence
 * @return sequence width in bytes from 1 to 4
 */
static u32 utf8_width(u8 lead) {
    if (lead < 0x80U) {
        return 1U;
    }
    if (lead < 0xE0U) {
        return 2U;
    }
    if (lead < 0xF0U) {
        return 3U;
    }
    return 4U;
}

/**
 * compute the reference byte offset for a line and column under an encoding.
 *
 * @param text full document text
 * @param line zero-based line index
 * @param column column offset in encoding units
 * @param enc position encoding
 * @return clamped byte offset within text
 */
static u64 ref_byte(ByteSlice text, u32 line, u32 column, LspEncoding enc) {
    u64 offset = 0;
    for (u32 row = 0; row < line; row += 1U) {
        u64 nl = 0;
        if (!slice_find_byte(slice_drop(text, offset), '\n', &nl)) {
            return text.len;
        }
        offset += nl + 1U;
    }
    u64 end = offset;
    while (end < text.len && text.ptr[end] != '\n') {
        end += 1U;
    }
    bool trim_cr = end > offset && end < text.len;
    if (trim_cr && text.ptr[end - 1U] == '\r') {
        end -= 1U;
    }
    u32 units = 0;
    while (offset < end && units < column) {
        u32 width = utf8_width(text.ptr[offset]);
        if (enc == LSP_ENC_UTF16) {
            if (width == 4U) {
                units += 2U;
            } else {
                units += 1U;
            }
        } else {
            units += width;
        }
        offset += width;
    }
    if (offset < end) {
        return offset;
    }
    return end;
}

/**
 * apply a single json content-change object to a reference text buffer.
 *
 * @param text pointer to buffer replaced with updated contents
 * @param change yyjson object describing the change event
 * @param enc position encoding
 */
static void ref_apply(ByteBuffer** text, yyjson_val* change, LspEncoding enc) {
    yyjson_val* range = yyjson_obj_get(change, "range");
    const char* ins = yyjson_get_str(yyjson_obj_get(change, "text"));
    u64 ins_len = yyjson_get_len(yyjson_obj_get(change, "text"));
    ByteSlice cur = byte_buffer_slice(*text);
    u64 from = 0;
    u64 to = cur.len;
    if (range != nullptr) {
        yyjson_val* start = yyjson_obj_get(range, "start");
        yyjson_val* stop = yyjson_obj_get(range, "end");
        from = ref_byte(
            cur, static_cast(u32, yyjson_get_uint(yyjson_obj_get(start, "line"))),
            static_cast(u32, yyjson_get_uint(yyjson_obj_get(start, "character"))), enc
        );
        to = ref_byte(
            cur, static_cast(u32, yyjson_get_uint(yyjson_obj_get(stop, "line"))),
            static_cast(u32, yyjson_get_uint(yyjson_obj_get(stop, "character"))), enc
        );
    }
    ByteBuffer* next = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &next) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(next, slice_from_parts(cur.ptr, from)) == STATUS_OK);
    TEST_ASSERT(
        byte_buffer_append(next, slice_from_parts(reinterpret_cast(const u8*, ins), ins_len))
        == STATUS_OK
    );
    TEST_ASSERT(
        byte_buffer_append(next, slice_from_parts(cur.ptr + to, cur.len - to)) == STATUS_OK
    );
    byte_buffer_destroy(*text);
    *text = next;
}

/**
 * advance a xorshift64 pseudo-random generator state.
 *
 * @param state generator state updated in place
 * @return next pseudo-random value
 */
static u64 rng_next(u64* state) {
    u64 value = *state;
    value ^= value << 13;
    value ^= value >> 7;
    value ^= value << 17;
    *state = value;
    return value;
}

static const char* const PIECES[] = {
    "a", "b", "x", " ", "\n", "\r\n", "\xC3\xA9", "\xF0\x9F\x98\x80", "foo",
};

/**
 * append a random sequence of text fragments into a byte buffer.
 *
 * @param rng generator state updated in place
 * @param out destination byte buffer
 * @param pieces number of fragments to append
 */
static void random_text(u64* rng, ByteBuffer* out, u32 pieces) {
    for (u32 index = 0; index < pieces; index += 1U) {
        const char* piece = PIECES[rng_next(rng) % (sizeof(PIECES) / sizeof(PIECES[0]))];
        TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(piece)) == STATUS_OK);
    }
}

/**
 * advance a byte offset to the next utf-8 codepoint boundary.
 *
 * @param text source text slice
 * @param position starting byte offset
 * @return boundary offset at or after position
 */
static u64 boundary_at_or_after(ByteSlice text, u64 position) {
    while (position < text.len && (text.ptr[position] & 0xC0U) == 0x80U) {
        position += 1U;
    }
    return position;
}

/**
 * generate a sorted non-overlapping list of random edits against source text.
 *
 * @param rng generator state updated in place
 * @param source original document slice
 * @param edits destination buffer of LspEdit records
 * @param ins destination buffer of concatenated inserted bytes
 */
static void build_random_edits(u64* rng, ByteSlice source, ByteBuffer* edits, ByteBuffer* ins) {
    u32 want = 1U + static_cast(u32, rng_next(rng) % 5U);
    u64 offset = 0;
    i64 delta = 0;
    for (u32 index = 0; index < want && offset <= source.len; index += 1U) {
        u64 start = boundary_at_or_after(source, offset + rng_next(rng) % 6U);
        if (start > source.len) {
            break;
        }
        u64 stop = boundary_at_or_after(source, start + rng_next(rng) % 5U);
        if (stop > source.len) {
            stop = source.len;
        }
        ByteBuffer* piece = nullptr;
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &piece) == STATUS_OK);
        if (rng_next(rng) % 3U != 0) {
            random_text(rng, piece, 1U + static_cast(u32, rng_next(rng) % 3U));
        }
        u64 piece_len = byte_buffer_length(piece);
        LspEdit edit = {
            .pos = start,
            .del_len = stop - start,
            .ins_len = piece_len,
            .new_pos = static_cast(u64, static_cast(i64, start) + delta),
        };
        TEST_ASSERT(
            byte_buffer_append(
                edits, slice_from_parts(reinterpret_cast(const u8*, &edit), sizeof(edit))
            )
            == STATUS_OK
        );
        TEST_ASSERT(byte_buffer_append(ins, byte_buffer_slice(piece)) == STATUS_OK);
        delta += static_cast(i64, piece_len) - static_cast(i64, stop - start);
        offset = stop;
        byte_buffer_destroy(piece);
    }
}

/**
 * reconstruct expected document bytes after applying an edit list.
 *
 * @param source original document slice
 * @param list array of LspEdit records
 * @param count number of edits in list
 * @param ins_data concatenated inserted bytes
 * @param expect destination buffer for expected result
 */
static void build_expected_text(
    ByteSlice source,
    const LspEdit* list,
    u64 count,
    const u8* ins_data,
    ByteBuffer* expect
) {
    u64 offset = 0;
    u64 in_offset = 0;
    byte_buffer_clear(expect);
    for (u64 index = 0; index < count; index += 1U) {
        TEST_ASSERT(
            byte_buffer_append(
                expect, slice_from_parts(source.ptr + offset, list[index].pos - offset)
            )
            == STATUS_OK
        );
        TEST_ASSERT(
            byte_buffer_append(expect, slice_from_parts(ins_data + in_offset, list[index].ins_len))
            == STATUS_OK
        );
        in_offset += list[index].ins_len;
        offset = list[index].pos + list[index].del_len;
    }
    TEST_ASSERT(
        byte_buffer_append(expect, slice_from_parts(source.ptr + offset, source.len - offset))
        == STATUS_OK
    );
}

/**
 * parse emitted incremental json changes and verify they match expected text.
 *
 * @param out emitted json change list fragment
 * @param count expected change entry count
 * @param enc position encoding
 * @param client reference buffer updated by replaying json changes
 * @param expect expected resulting document slice
 */
static void verify_incr_json(
    PageList* out,
    u64 count,
    LspEncoding enc,
    ByteBuffer** client,
    ByteSlice expect
) {
    ByteBuffer* json = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &json) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(json, SLICE_LIT("[")) == STATUS_OK);
    TEST_ASSERT(page_list_flatten(out, json) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(json, SLICE_LIT("]")) == STATUS_OK);
    yyjson_doc* doc = yyjson_read(
        reinterpret_cast(const char*, byte_buffer_data(json)), byte_buffer_length(json), 0
    );
    TEST_ASSERT(doc != nullptr);
    yyjson_val* arr = yyjson_doc_get_root(doc);
    TEST_ASSERT(yyjson_arr_size(arr) == count);
    usize idx = 0;
    usize max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(arr, idx, max, item) {
        ref_apply(client, item, enc);
    }
    TEST_ASSERT(slice_eq(byte_buffer_slice(*client), expect));
    yyjson_doc_free(doc);
    byte_buffer_destroy(json);
}

/**
 * execute one randomized mirror-apply round and verify against the reference client.
 *
 * @param rng generator state updated in place
 * @param enc position encoding
 * @param incremental true to emit incremental changes
 */
static void check_round(u64* rng, LspEncoding enc, bool incremental) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    random_text(rng, text, 1U + static_cast(u32, rng_next(rng) % 24U));
    LspMirror* mirror = nullptr;
    TEST_ASSERT(lsp_mirror_create(test_allocator(), &mirror) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(mirror, byte_buffer_slice(text)) == STATUS_OK);
    ByteBuffer* client = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &client) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(client, byte_buffer_slice(text)) == STATUS_OK);
    ByteBuffer* edits = nullptr;
    ByteBuffer* ins = nullptr;
    ByteBuffer* expect = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &edits) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &ins) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &expect) == STATUS_OK);
    ByteSlice cur = byte_buffer_slice(text);
    build_random_edits(rng, cur, edits, ins);
    u64 count = byte_buffer_length(edits) / sizeof(LspEdit);
    const LspEdit* list = reinterpret_cast(const LspEdit*, byte_buffer_data(edits));
    build_expected_text(cur, list, count, byte_buffer_data(ins), expect);
    PageList* out = nullptr;
    TEST_ASSERT(page_list_create(test_allocator(), &out) == STATUS_OK);
    bool need_full = false;
    LspMirrorApply apply = {
        .encoding = enc,
        .incremental = incremental,
        .edits = list,
        .count = count,
        .inserted = byte_buffer_slice(ins),
    };
    TEST_ASSERT(lsp_mirror_apply(mirror, &apply, out, &need_full) == STATUS_OK);
    TEST_ASSERT(slice_eq(lsp_mirror_text(mirror), byte_buffer_slice(expect)));
    TEST_ASSERT(lsp_mirror_line_count(mirror) > 0);
    bool can_check = incremental && !need_full;
    if (can_check && count > 0) {
        verify_incr_json(out, count, enc, &client, byte_buffer_slice(expect));
    }
    page_list_destroy(out);
    byte_buffer_destroy(edits);
    byte_buffer_destroy(ins);
    byte_buffer_destroy(expect);
    byte_buffer_destroy(client);
    byte_buffer_destroy(text);
    lsp_mirror_destroy(mirror);
}

/**
 * run randomized edit rounds for utf-16, utf-8, and full-sync modes.
 */
static void test_mirror_random_edits(void) {
    u64 rng = 0x9E3779B97F4A7C15ULL;
    for (u32 index = 0; index < RANDOM_ROUNDS; index += 1U) {
        check_round(&rng, LSP_ENC_UTF16, true);
        check_round(&rng, LSP_ENC_UTF8, true);
        check_round(&rng, LSP_ENC_UTF16, false);
    }
}

/**
 * verify conflicting edit batches fail without mutating mirror state and full emit works.
 */
static void test_mirror_conflicts(void) {
    LspMirror* mirror = nullptr;
    TEST_ASSERT(lsp_mirror_create(test_allocator(), &mirror) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(mirror, slice_from_cstr("hello")) == STATUS_OK);
    PageList* out = nullptr;
    TEST_ASSERT(page_list_create(test_allocator(), &out) == STATUS_OK);
    bool need_full = false;
    LspEdit past_end = { .pos = 4, .del_len = 5, .ins_len = 0, .new_pos = 4 };
    LspMirrorApply past_apply = {
        .encoding = LSP_ENC_UTF16,
        .incremental = true,
        .edits = &past_end,
        .count = 1,
        .inserted = slice_empty(),
    };
    TEST_ASSERT(lsp_mirror_apply(mirror, &past_apply, out, &need_full) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(slice_eq(lsp_mirror_text(mirror), slice_from_cstr("hello")));
    LspEdit wrong_ins = { .pos = 0, .del_len = 0, .ins_len = 3, .new_pos = 0 };
    LspMirrorApply wrong_apply = {
        .encoding = LSP_ENC_UTF16,
        .incremental = true,
        .edits = &wrong_ins,
        .count = 1,
        .inserted = slice_from_cstr("ab"),
    };
    TEST_ASSERT(lsp_mirror_apply(mirror, &wrong_apply, out, &need_full) == STATUS_ERR_CONFLICT);
    LspEdit overlap[2] = { { 0, 3, 0, 0 }, { 2, 1, 0, 0 } };
    LspMirrorApply overlap_apply = {
        .encoding = LSP_ENC_UTF16,
        .incremental = true,
        .edits = overlap,
        .count = 2,
        .inserted = slice_empty(),
    };
    TEST_ASSERT(lsp_mirror_apply(mirror, &overlap_apply, out, &need_full) == STATUS_ERR_CONFLICT);
    page_list_destroy(out);
    TEST_ASSERT(page_list_create(test_allocator(), &out) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_emit_full(mirror, out) == STATUS_OK);
    ByteBuffer* flat = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &flat) == STATUS_OK);
    TEST_ASSERT(page_list_flatten(out, flat) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(flat), slice_from_cstr("{\"text\":\"hello\"}")));
    byte_buffer_destroy(flat);
    page_list_destroy(out);
    lsp_mirror_destroy(mirror);
}

/**
 * verify splitting a crlf pair requests a full document sync.
 */
static void test_mirror_crlf_split(void) {
    LspMirror* mirror = nullptr;
    TEST_ASSERT(lsp_mirror_create(test_allocator(), &mirror) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(mirror, slice_from_cstr("a\r\nb")) == STATUS_OK);
    PageList* out = nullptr;
    TEST_ASSERT(page_list_create(test_allocator(), &out) == STATUS_OK);
    bool need_full = false;
    LspEdit edit = { .pos = 2, .del_len = 0, .ins_len = 1, .new_pos = 2 };
    LspMirrorApply apply = {
        .encoding = LSP_ENC_UTF16,
        .incremental = true,
        .edits = &edit,
        .count = 1,
        .inserted = slice_from_cstr("X"),
    };
    TEST_ASSERT(lsp_mirror_apply(mirror, &apply, out, &need_full) == STATUS_OK);
    TEST_ASSERT(need_full);
    TEST_ASSERT(slice_eq(lsp_mirror_text(mirror), slice_from_cstr("a\rX\nb")));
    page_list_destroy(out);
    lsp_mirror_destroy(mirror);
}

/**
 * verify json string escaping for control chars, quotes, backslashes, and invalid utf-8.
 */
static void test_jsonw_escapes(void) {
    PageList* out = nullptr;
    TEST_ASSERT(page_list_create(test_allocator(), &out) == STATUS_OK);
    ByteSlice text = slice_from_parts(
        reinterpret_cast(
            const u8*, "a\"b\\c\n\t\x01\xFF"
                       "d"
        ),
        10
    );
    TEST_ASSERT(page_list_append(out, slice_empty()) == STATUS_OK);
    LspMirror* mirror = nullptr;
    TEST_ASSERT(lsp_mirror_create(test_allocator(), &mirror) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_set_text(mirror, text) == STATUS_OK);
    TEST_ASSERT(lsp_mirror_emit_full(mirror, out) == STATUS_OK);
    ByteBuffer* flat = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &flat) == STATUS_OK);
    TEST_ASSERT(page_list_flatten(out, flat) == STATUS_OK);
    yyjson_doc* doc = yyjson_read(
        reinterpret_cast(const char*, byte_buffer_data(flat)), byte_buffer_length(flat), 0
    );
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
    lsp_mirror_destroy(mirror);
}

/**
 * append one diagnostic entry to a set and assert success.
 *
 * @param set diagnostic collection
 * @param from starting byte offset
 * @param to ending byte offset
 * @param sev diagnostic severity
 * @param message null-terminated diagnostic message
 */
static void push_diag(LspDiagSet* set, u64 from, u64 to, LspSeverity sev, const char* message) {
    TEST_ASSERT(lsp_diags_push(set, from, to, sev, slice_from_cstr(message)) == STATUS_OK);
}

/**
 * verify diagnostics sorting, severity counts, hit-testing, and wrap navigation.
 */
static void test_diags_sort_nav(void) {
    LspDiagSet* set = nullptr;
    TEST_ASSERT(lsp_diags_create(test_allocator(), &set) == STATUS_OK);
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
    u64 hit = lsp_diags_at(set, 6);
    TEST_ASSERT(hit != UINT64_MAX && items[hit].severity == LSP_SEV_ERROR);
    TEST_ASSERT(lsp_diags_at(set, 100) == UINT64_MAX);
    u64 next = lsp_diags_neighbor(set, 5, true);
    TEST_ASSERT(items[next].start == 30U);
    u64 wrap = lsp_diags_neighbor(set, 30, true);
    TEST_ASSERT(items[wrap].start == 5U);
    u64 prev = lsp_diags_neighbor(set, 30, false);
    TEST_ASSERT(items[prev].start == 5U);
    TEST_ASSERT(slice_eq(lsp_diag_message(set, &items[2]), slice_from_cstr("late")));
    lsp_diags_clear(set);
    TEST_ASSERT(lsp_diags_count(set) == 0 && lsp_diags_severity_count(set, LSP_SEV_ERROR) == 0);
    lsp_diags_destroy(set);
}

/**
 * verify diagnostic item count and message length caps.
 */
static void test_diags_limits(void) {
    LspDiagSet* set = nullptr;
    TEST_ASSERT(lsp_diags_create(test_allocator(), &set) == STATUS_OK);
    for (u32 index = 0; index < LSP_DIAGS_MAX + 50U; index += 1U) {
        push_diag(set, index, index + 1U, LSP_SEV_INFO, "m");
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

/**
 * verify every state and event transition in the lsp server state machine.
 */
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

/**
 * verify every state and event transition in the lsp document state machine.
 */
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
    { "frame_ready_and_split", test_frame_split },
    { "frame_coalesced", test_frame_coalesced },
    { "frame_headers", test_frame_headers },
    { "frame_malformed", test_frame_malformed },
    { "frame_oversize", test_frame_oversize },
    { "frame_write_header", test_frame_write_header },
    { "encoding_columns", test_encoding_columns },
    { "encoding_invalid_bytes", test_encoding_invalid_bytes },
    { "encoding_names", test_encoding_names },
    { "mirror_lines_and_crlf", test_mirror_crlf },
    { "mirror_astral_positions", test_mirror_astral_positions },
    { "mirror_random_edit_sets", test_mirror_random_edits },
    { "mirror_conflict_and_full", test_mirror_conflicts },
    { "mirror_crlf_split_needs_full", test_mirror_crlf_split },
    { "jsonw_escapes", test_jsonw_escapes },
    { "diags_sorted_and_navigation", test_diags_sort_nav },
    { "diags_limits", test_diags_limits },
    { "server_fsm_transitions", test_server_fsm_transitions },
    { "doc_fsm_transitions", test_doc_fsm_transitions },
};

/**
 * run all lsp protocol unit tests.
 *
 * @return zero when all test cases succeed
 */
int main(void) {
    test_run_all(CASES, static_cast(u32, sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
