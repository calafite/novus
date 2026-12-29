/*
 * author: Walter Linhares
 * created: 2026-09-06
 * modified: 2026-12-29
 */

#include "core/slice.h"
#include "core/types.h"
#include "test_harness.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"
#include "ucd_grapheme_test_cases.h"
#include "ucd_tables.h"

constexpr u32 MAX_TEST_TOKENS = 256;

typedef struct {
    const TextToken* tokens;
    u32 token_count;
    const u64* breaks;
    u32 break_count;
} ExpectedGraphemes;

/**
 * decode input contiguously and record all tokens and grapheme break offsets.
 *
 * @param input byte sequence to decode
 * @param tokens output array receiving decoded tokens
 * @param out_tok_count output receiving number of decoded tokens
 * @param breaks output array receiving grapheme break byte offsets
 * @param out_break_count output receiving number of break offsets
 */
static void collect_contiguous(
    ByteSlice input,
    TextToken* tokens,
    u32* out_tok_count,
    u64* breaks,
    u32* out_break_count
) {
    GraphemeState gstate = { 0 };
    grapheme_state_init(&gstate);
    u32 tok_count = 0;
    u32 break_count = 0;
    u64 pos = 0;
    TextToken tok = { 0 };
    while (pos < input.len && utf8_decode_next(input, pos, &tok)) {
        TEST_ASSERT(tok_count < MAX_TEST_TOKENS);
        if (grapheme_step(&gstate, tok)) {
            breaks[break_count] = pos;
            break_count += 1;
        }
        tokens[tok_count] = tok;
        tok_count += 1;
        pos += tok.byte_len;
    }
    TEST_ASSERT(pos == input.len);
    *out_tok_count = tok_count;
    *out_break_count = break_count;
}

/**
 * feed input through the streaming decoder using pattern chunk sizes and compare against expected.
 *
 * @param input full input byte sequence
 * @param pattern cyclic array of chunk sizes in bytes
 * @param pattern_len number of entries in pattern
 * @param expected reference tokens and grapheme break offsets
 */
static void verify_chunk_pattern(
    ByteSlice input,
    const u64* pattern,
    u32 pattern_len,
    ExpectedGraphemes expected
) {
    Utf8StreamDecoder dec = { 0 };
    utf8_stream_init(&dec);
    GraphemeState gstate = { 0 };
    grapheme_state_init(&gstate);

    TextToken got_tokens[MAX_TEST_TOKENS] = { 0 };
    u64 got_breaks[MAX_TEST_TOKENS] = { 0 };
    u32 got_tok_count = 0;
    u32 got_break_count = 0;
    u64 emitted_bytes = 0;
    u64 offset = 0;
    u32 pat_idx = 0;

    while (offset < input.len) {
        u64 step = pattern[pat_idx % pattern_len];
        pat_idx += 1;
        u64 len = min_u64(step, input.len - offset);
        ByteSlice chunk = slice_sub(input, offset, offset + len);
        offset += len;
        bool is_eof = offset == input.len;
        TextToken tok = { 0 };
        while (utf8_stream_next(&dec, &chunk, is_eof, &tok)) {
            TEST_ASSERT(got_tok_count < MAX_TEST_TOKENS);
            if (grapheme_step(&gstate, tok)) {
                got_breaks[got_break_count] = emitted_bytes;
                got_break_count += 1;
            }
            got_tokens[got_tok_count] = tok;
            got_tok_count += 1;
            emitted_bytes += tok.byte_len;
        }
    }

    ByteSlice tail = slice_empty();
    TextToken tok = { 0 };
    while (utf8_stream_next(&dec, &tail, true, &tok)) {
        TEST_ASSERT(got_tok_count < MAX_TEST_TOKENS);
        if (grapheme_step(&gstate, tok)) {
            got_breaks[got_break_count] = emitted_bytes;
            got_break_count += 1;
        }
        got_tokens[got_tok_count] = tok;
        got_tok_count += 1;
        emitted_bytes += tok.byte_len;
    }

    TEST_ASSERT(emitted_bytes == input.len);
    TEST_ASSERT(got_tok_count == expected.token_count);
    TEST_ASSERT(got_break_count == expected.break_count);
    for (u32 index = 0; index < expected.token_count; index += 1) {
        TEST_ASSERT(got_tokens[index].is_raw_byte == expected.tokens[index].is_raw_byte);
        TEST_ASSERT(got_tokens[index].byte_len == expected.tokens[index].byte_len);
        TEST_ASSERT(got_tokens[index].codepoint == expected.tokens[index].codepoint);
        TEST_ASSERT(got_tokens[index].raw_byte == expected.tokens[index].raw_byte);
    }
    for (u32 index = 0; index < expected.break_count; index += 1) {
        TEST_ASSERT(got_breaks[index] == expected.breaks[index]);
    }
}

/**
 * verify grapheme break navigation and snapping against all official UCD test vectors.
 */
static void test_ucd_grapheme_vectors(void) {
    u32 case_count = static_cast(u32, sizeof(UCD_GRAPHEME_CASES) / sizeof(UCD_GRAPHEME_CASES[0]));
    TEST_ASSERT(case_count > 1000);
    for (u32 case_idx = 0; case_idx < case_count; case_idx += 1) {
        UcdGraphemeCase vector = UCD_GRAPHEME_CASES[case_idx];
        ByteSlice slice = slice_from_parts(UCD_TEST_BYTES + vector.bytes_off, vector.bytes_len);
        const u16* expected = UCD_TEST_BREAKS + vector.breaks_off;
        TEST_ASSERT(vector.break_count >= 2);
        TEST_ASSERT(expected[0] == 0);
        TEST_ASSERT(expected[vector.break_count - 1] == vector.bytes_len);

        u64 pos = 0;
        for (u32 b_idx = 1; b_idx < vector.break_count; b_idx += 1) {
            u64 next = grapheme_next_break(slice, pos);
            TEST_ASSERT(next == expected[b_idx]);
            pos = next;
        }
        TEST_ASSERT(grapheme_next_break(slice, slice.len) == slice.len);

        pos = slice.len;
        for (u32 b_idx = vector.break_count - 1; b_idx > 0; b_idx -= 1) {
            u64 prev = grapheme_prev_break(slice, pos);
            TEST_ASSERT(prev == expected[b_idx - 1]);
            pos = prev;
        }
        TEST_ASSERT(grapheme_prev_break(slice, 0) == 0);

        u32 cur_cluster = 0;
        for (u64 off = 0; off <= slice.len; off += 1) {
            while (cur_cluster + 1 < vector.break_count && off >= expected[cur_cluster + 1]) {
                cur_cluster += 1;
            }
            u64 snapped = grapheme_snap_floor(slice, off);
            TEST_ASSERT(snapped == expected[cur_cluster]);
            if (off < slice.len) {
                TEST_ASSERT(grapheme_next_break(slice, off) == expected[cur_cluster + 1]);
                if (off > expected[cur_cluster]) {
                    TEST_ASSERT(grapheme_prev_break(slice, off) == expected[cur_cluster]);
                } else if (cur_cluster > 0) {
                    TEST_ASSERT(grapheme_prev_break(slice, off) == expected[cur_cluster - 1]);
                }
            }
        }
    }

    ByteSlice flags4 =
        slice_from_cstr("\xF0\x9F\x87\xA7\xF0\x9F\x87\xB7\xF0\x9F\x87\xA7\xF0\x9F\x87\xB7");
    TEST_ASSERT(grapheme_next_break(flags4, 4) == 8);
    ByteSlice grin = slice_from_cstr("\xF0\x9F\x98\x80");
    TEST_ASSERT(grapheme_next_break(grin, 1) == 4);

    const u8 raw_seq[] = { 'e', 0xFFU, 0xCCU, 0x81U };
    ByteSlice raw_slice = slice_from_parts(raw_seq, sizeof(raw_seq));
    TEST_ASSERT(grapheme_next_break(raw_slice, 0) == 1);
    TEST_ASSERT(grapheme_next_break(raw_slice, 1) == 2);
    TEST_ASSERT(grapheme_next_break(raw_slice, 2) == 4);
    TEST_ASSERT(grapheme_prev_break(raw_slice, 4) == 2);
    TEST_ASSERT(grapheme_prev_break(raw_slice, 2) == 1);
    TEST_ASSERT(grapheme_prev_break(raw_slice, 1) == 0);
    TEST_ASSERT(grapheme_snap_floor(raw_slice, 3) == 2);
}

/**
 * verify truncated mid-sequence decoding, invalid scalar rejection, and raw byte hex formatting.
 */
static void check_utf8_edges(void) {
    TextToken tok = { 0 };
    const u8 trunc_mid[] = { 0xE2U, 0x82U, 'a' };
    ByteSlice trunc = slice_from_parts(trunc_mid, sizeof(trunc_mid));
    TEST_ASSERT(utf8_decode_next(trunc, 0, &tok) && tok.is_raw_byte && tok.raw_byte == 0xE2U);
    TEST_ASSERT(utf8_decode_next(trunc, 1, &tok) && tok.is_raw_byte && tok.raw_byte == 0x82U);
    TEST_ASSERT(utf8_decode_next(trunc, 2, &tok) && !tok.is_raw_byte && tok.codepoint == 'a');
    TEST_ASSERT(utf8_decode_prev(trunc, 3, &tok) && !tok.is_raw_byte && tok.codepoint == 'a');
    TEST_ASSERT(utf8_decode_prev(trunc, 2, &tok) && tok.is_raw_byte && tok.raw_byte == 0x82U);
    TEST_ASSERT(utf8_decode_prev(trunc, 1, &tok) && tok.is_raw_byte && tok.raw_byte == 0xE2U);

    u8 enc_buf[4] = { 0 };
    TEST_ASSERT(utf8_encode(0xD800U, enc_buf) == 0);
    TEST_ASSERT(utf8_encode(0xDFFFU, enc_buf) == 0);
    TEST_ASSERT(utf8_encode(0x110000U, enc_buf) == 0);

    u8 hex[4] = { 0 };
    raw_byte_format_hex(0x80U, hex);
    TEST_ASSERT(slice_eq(slice_from_parts(hex, 4), slice_from_cstr("<80>")));
    raw_byte_format_hex(0xFFU, hex);
    TEST_ASSERT(slice_eq(slice_from_parts(hex, 4), slice_from_cstr("<FF>")));
}

/**
 * verify forward/backward UTF-8 decoding symmetry and lossless re-encoding round-trips.
 */
static void test_utf8_roundtrip(void) {
    const u8 mixed[] = {
        'A',   0x80U, 0xBFU, 0xC0U, 0x80U, 0xC1U, 0xBFU, 0xC2U, 0xA9U, 0xE0U, 0x80U, 0x80U,
        0xE0U, 0x9FU, 0xBFU, 0xE2U, 0x82U, 'a',   0xEDU, 0xA0U, 0x80U, 0xEDU, 0xBFU, 0xBFU,
        0xE4U, 0xB8U, 0xADU, 0xF0U, 0x80U, 0x80U, 0x80U, 0xF0U, 0x8FU, 0xBFU, 0xBFU, 0xF4U,
        0x90U, 0x80U, 0x80U, 0xF5U, 0xFFU, 0xF0U, 0x9FU, 0x98U, 0x80U, 0xF0U, 0x9FU, 0x98U,
    };
    ByteSlice slice = slice_from_parts(mixed, sizeof(mixed));

    TextToken fwd_tokens[64] = { 0 };
    u64 fwd_offsets[64] = { 0 };
    u32 fwd_count = 0;
    u8 rebuilt[sizeof(mixed)] = { 0 };
    u64 rebuilt_len = 0;
    u64 pos = 0;
    TextToken tok = { 0 };
    while (utf8_decode_next(slice, pos, &tok)) {
        TEST_ASSERT(fwd_count < 64);
        fwd_offsets[fwd_count] = pos;
        fwd_tokens[fwd_count] = tok;
        fwd_count += 1;
        if (tok.is_raw_byte) {
            TEST_ASSERT(tok.byte_len == 1);
            TEST_ASSERT(tok.raw_byte >= 0x80U);
            rebuilt[rebuilt_len] = tok.raw_byte;
            rebuilt_len += 1;
        } else {
            u8 enc[4] = { 0 };
            u8 enc_len = utf8_encode(tok.codepoint, enc);
            TEST_ASSERT(enc_len == tok.byte_len);
            for (u8 idx = 0; idx < enc_len; idx += 1) {
                rebuilt[rebuilt_len + idx] = enc[idx];
            }
            rebuilt_len += enc_len;
        }
        pos += tok.byte_len;
    }
    TEST_ASSERT(pos == slice.len);
    TEST_ASSERT(rebuilt_len == sizeof(mixed));
    TEST_ASSERT(slice_eq(slice_from_parts(rebuilt, rebuilt_len), slice));

    u64 rev_pos = slice.len;
    for (u32 index = fwd_count; index > 0; index -= 1) {
        TextToken rev_tok = { 0 };
        TEST_ASSERT(utf8_decode_prev(slice, rev_pos, &rev_tok));
        TEST_ASSERT(rev_tok.is_raw_byte == fwd_tokens[index - 1].is_raw_byte);
        TEST_ASSERT(rev_tok.byte_len == fwd_tokens[index - 1].byte_len);
        TEST_ASSERT(rev_tok.codepoint == fwd_tokens[index - 1].codepoint);
        TEST_ASSERT(rev_tok.raw_byte == fwd_tokens[index - 1].raw_byte);
        rev_pos -= rev_tok.byte_len;
        TEST_ASSERT(rev_pos == fwd_offsets[index - 1]);
    }
    TEST_ASSERT(rev_pos == 0);
    TEST_ASSERT(!utf8_decode_prev(slice, 0, &tok));
    TEST_ASSERT(!utf8_decode_next(slice, slice.len, &tok));
    check_utf8_edges();
}

/**
 * verify streaming UTF-8 and grapheme decoding matches contiguous decoding across chunk patterns.
 */
static void test_stream_chunks(void) {
    const u8 corpus[] = {
        'a',   0xE4U, 0xB8U, 0xADU, 0xE6U, 0x96U, 0x87U, 0xE1U, 0x84U, 0x92U, 0xE1U, 0x85U,
        0xA1U, 0xE1U, 0x86U, 0xABU, 0xE0U, 0xA4U, 0x95U, 0xE0U, 0xA5U, 0x8DU, 0xE0U, 0xA4U,
        0xB7U, 0xF0U, 0x9FU, 0x87U, 0xA7U, 0xF0U, 0x9FU, 0x87U, 0xB7U, 0xF0U, 0x9FU, 0x91U,
        0xA8U, 0xE2U, 0x80U, 0x8DU, 0xF0U, 0x9FU, 0x91U, 0xA9U, 0xE2U, 0x80U, 0x8DU, 0xF0U,
        0x9FU, 0x91U, 0xA7U, 0xE2U, 0x80U, 0x8DU, 0xF0U, 0x9FU, 0x91U, 0xA6U, 0xF0U, 0x80U,
        0xE2U, 0x82U, 'x',   0xEDU, 0xA0U, 0x80U, 0xF0U, 0x9FU, 0x98U,
    };
    ByteSlice input = slice_from_parts(corpus, sizeof(corpus));
    TextToken expected_tokens[MAX_TEST_TOKENS] = { 0 };
    u64 expected_breaks[MAX_TEST_TOKENS] = { 0 };
    u32 expected_tok_count = 0;
    u32 expected_break_count = 0;
    collect_contiguous(
        input, expected_tokens, &expected_tok_count, expected_breaks, &expected_break_count
    );

    ExpectedGraphemes expected = {
        .tokens = expected_tokens,
        .token_count = expected_tok_count,
        .breaks = expected_breaks,
        .break_count = expected_break_count,
    };
    const u64 pat_1[] = { 1 };
    const u64 pat_2[] = { 2 };
    const u64 pat_3[] = { 3 };
    const u64 pat_5[] = { 5 };
    const u64 pat_mix[] = { 1, 3, 2, 4, 1, 7, 2 };

    verify_chunk_pattern(input, pat_1, 1, expected);
    verify_chunk_pattern(input, pat_2, 1, expected);
    verify_chunk_pattern(input, pat_3, 1, expected);
    verify_chunk_pattern(input, pat_5, 1, expected);
    verify_chunk_pattern(
        input, pat_mix, static_cast(u32, sizeof(pat_mix) / sizeof(pat_mix[0])), expected
    );

    Utf8StreamDecoder dec = { 0 };
    utf8_stream_init(&dec);
    ByteSlice part1 = slice_from_parts((const u8[]){ 0xF0U, 0x9FU, 0x98U }, 3);
    TextToken tok = { 0 };
    TEST_ASSERT(!utf8_stream_next(&dec, &part1, false, &tok));
    TEST_ASSERT(part1.len == 0);
    ByteSlice eof_empty = slice_empty();
    TEST_ASSERT(utf8_stream_next(&dec, &eof_empty, true, &tok) && tok.raw_byte == 0xF0U);
    TEST_ASSERT(utf8_stream_next(&dec, &eof_empty, true, &tok) && tok.raw_byte == 0x9FU);
    TEST_ASSERT(utf8_stream_next(&dec, &eof_empty, true, &tok) && tok.raw_byte == 0x98U);
    TEST_ASSERT(!utf8_stream_next(&dec, &eof_empty, true, &tok));
    utf8_stream_reset(&dec);
    TEST_ASSERT(dec.pending_len == 0);
}

/**
 * verify codepoint and grapheme display width calculations across Unicode and legacy modes.
 */
static void test_display_width(void) {
    TEST_ASSERT(grapheme_width(slice_empty(), WIDTH_MODE_UNICODE) == 0);
    TEST_ASSERT(grapheme_width(slice_empty(), WIDTH_MODE_LEGACY) == 0);

    TEST_ASSERT(codepoint_width('A') == 1);
    TEST_ASSERT(codepoint_width(0x00ADU) == 1);
    TEST_ASSERT(codepoint_width(0x0301U) == 0);
    TEST_ASSERT(codepoint_width(0x4E2DU) == 2);
    TEST_ASSERT(codepoint_width(0x00A9U) == 1);
    TEST_ASSERT(codepoint_width(0x2764U) == 1);
    TEST_ASSERT(codepoint_width(0x1F600U) == 2);
    TEST_ASSERT(codepoint_width('\n') == 0);
    TEST_ASSERT(codepoint_width('\t') == 0);

    TEST_ASSERT(token_is_control((TextToken){ .codepoint = '\n', .byte_len = 1 }));
    TEST_ASSERT(token_is_control((TextToken){ .codepoint = 0x7FU, .byte_len = 1 }));
    TEST_ASSERT(!token_is_control((TextToken){ .codepoint = ' ', .byte_len = 1 }));
    TextToken raw_tok = { .raw_byte = 0xFFU, .byte_len = 1, .is_raw_byte = true };
    TEST_ASSERT(!token_is_control(raw_tok));

    TEST_ASSERT(grapheme_width(slice_from_cstr("A"), WIDTH_MODE_UNICODE) == 1);
    TEST_ASSERT(grapheme_width(slice_from_cstr("\xE4\xB8\xAD"), WIDTH_MODE_UNICODE) == 2);
    TEST_ASSERT(grapheme_width(slice_from_cstr("\xED\x95\x9C"), WIDTH_MODE_UNICODE) == 2);
    TEST_ASSERT(grapheme_width(slice_from_cstr("e\xCC\x81"), WIDTH_MODE_UNICODE) == 1);

    ByteSlice copy_text = slice_from_cstr("\xC2\xA9");
    ByteSlice copy_emoji = slice_from_cstr("\xC2\xA9\xEF\xB8\x8F");
    TEST_ASSERT(grapheme_width(copy_text, WIDTH_MODE_UNICODE) == 1);
    TEST_ASSERT(grapheme_width(copy_emoji, WIDTH_MODE_UNICODE) == 2);
    TEST_ASSERT(grapheme_width(copy_emoji, WIDTH_MODE_LEGACY) == 1);

    ByteSlice heart_text = slice_from_cstr("\xE2\x9D\xA4");
    ByteSlice heart_emoji = slice_from_cstr("\xE2\x9D\xA4\xEF\xB8\x8F");
    TEST_ASSERT(grapheme_width(heart_text, WIDTH_MODE_UNICODE) == 1);
    TEST_ASSERT(grapheme_width(heart_emoji, WIDTH_MODE_UNICODE) == 2);
    TEST_ASSERT(grapheme_width(heart_emoji, WIDTH_MODE_LEGACY) == 1);

    ByteSlice grin = slice_from_cstr("\xF0\x9F\x98\x80");
    ByteSlice grin_text = slice_from_cstr("\xF0\x9F\x98\x80\xEF\xB8\x8E");
    TEST_ASSERT(grapheme_width(grin, WIDTH_MODE_UNICODE) == 2);
    TEST_ASSERT(grapheme_width(grin_text, WIDTH_MODE_UNICODE) == 1);
    TEST_ASSERT(grapheme_width(grin_text, WIDTH_MODE_LEGACY) == 2);

    ByteSlice cjk_vs15 = slice_from_cstr("\xE4\xB8\xAD\xEF\xB8\x8E");
    TEST_ASSERT(grapheme_width(cjk_vs15, WIDTH_MODE_UNICODE) == 2);

    ByteSlice family = slice_from_cstr(
        "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D"
        "\xF0\x9F\x91\xA7\xE2\x80\x8D\xF0\x9F\x91\xA6"
    );
    TEST_ASSERT(grapheme_width(family, WIDTH_MODE_UNICODE) == 2);

    ByteSlice flag_br = slice_from_cstr("\xF0\x9F\x87\xA7\xF0\x9F\x87\xB7");
    TEST_ASSERT(grapheme_width(flag_br, WIDTH_MODE_UNICODE) == 2);
    TEST_ASSERT(grapheme_width(flag_br, WIDTH_MODE_LEGACY) == 2);

    ByteSlice rainbow_flag =
        slice_from_cstr("\xF0\x9F\x8F\xB3\xEF\xB8\x8F\xE2\x80\x8D\xF0\x9F\x8C\x88");
    TEST_ASSERT(grapheme_width(rainbow_flag, WIDTH_MODE_UNICODE) == 2);
    TEST_ASSERT(grapheme_width(rainbow_flag, WIDTH_MODE_LEGACY) == 1);

    const u8 raw_ff[1] = { 0xFFU };
    TEST_ASSERT(grapheme_width(slice_from_parts(raw_ff, 1), WIDTH_MODE_UNICODE) == 4);
    TEST_ASSERT(grapheme_width(slice_from_parts(raw_ff, 1), WIDTH_MODE_LEGACY) == 4);
}

/**
 * run all text, UTF-8, grapheme, and display-width unit tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "ucd_official_grapheme_vectors", test_ucd_grapheme_vectors },
        { "utf8_symmetry_and_lossless_roundtrip", test_utf8_roundtrip },
        { "stream_chunk_equivalence", test_stream_chunks },
        { "display_width", test_display_width },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
