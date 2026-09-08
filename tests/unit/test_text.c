#include "core/slice.h"
#include "core/types.h"
#include "test_harness.h"
#include "text/grapheme.h"
#include "text/ucd_tables.h"
#include "text/utf8.h"
#include "text/width.h"
#include "ucd_grapheme_test_cases.h"

#include <stdint.h>

constexpr uint32_t MAX_TEST_TOKENS = 256;

static void collect_contiguous(
    ByteSlice input,
    TextToken* tokens,
    uint32_t* out_tok_count,
    uint64_t* breaks,
    uint32_t* out_break_count
) {
    GraphemeState gstate = { 0 };
    grapheme_state_init(&gstate);
    uint32_t tok_count = 0;
    uint32_t break_count = 0;
    uint64_t pos = 0;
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

static void verify_chunk_pattern(
    ByteSlice input,
    const uint64_t* pattern,
    uint32_t pattern_len,
    const TextToken* expected_tokens,
    uint32_t expected_tok_count,
    const uint64_t* expected_breaks,
    uint32_t expected_break_count
) {
    Utf8StreamDecoder dec = { 0 };
    utf8_stream_init(&dec);
    GraphemeState gstate = { 0 };
    grapheme_state_init(&gstate);

    TextToken got_tokens[MAX_TEST_TOKENS] = { 0 };
    uint64_t got_breaks[MAX_TEST_TOKENS] = { 0 };
    uint32_t got_tok_count = 0;
    uint32_t got_break_count = 0;
    uint64_t emitted_bytes = 0;
    uint64_t offset = 0;
    uint32_t pat_idx = 0;

    while (offset < input.len) {
        uint64_t step = pattern[pat_idx % pattern_len];
        pat_idx += 1;
        uint64_t len = min_u64(step, input.len - offset);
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
    TEST_ASSERT(got_tok_count == expected_tok_count);
    TEST_ASSERT(got_break_count == expected_break_count);
    for (uint32_t i = 0; i < expected_tok_count; i += 1) {
        TEST_ASSERT(got_tokens[i].is_raw_byte == expected_tokens[i].is_raw_byte);
        TEST_ASSERT(got_tokens[i].byte_len == expected_tokens[i].byte_len);
        TEST_ASSERT(got_tokens[i].codepoint == expected_tokens[i].codepoint);
        TEST_ASSERT(got_tokens[i].raw_byte == expected_tokens[i].raw_byte);
    }
    for (uint32_t i = 0; i < expected_break_count; i += 1) {
        TEST_ASSERT(got_breaks[i] == expected_breaks[i]);
    }
}

static void test_ucd_official_grapheme_vectors(void) {
    uint32_t case_count = (uint32_t)(sizeof(UCD_GRAPHEME_CASES) / sizeof(UCD_GRAPHEME_CASES[0]));
    TEST_ASSERT(case_count > 1000);
    for (uint32_t c = 0; c < case_count; c += 1) {
        UcdGraphemeCase tc = UCD_GRAPHEME_CASES[c];
        ByteSlice s = slice_from_parts(UCD_TEST_BYTES + tc.bytes_off, tc.bytes_len);
        const uint16_t* expected = UCD_TEST_BREAKS + tc.breaks_off;
        TEST_ASSERT(tc.break_count >= 2);
        TEST_ASSERT(expected[0] == 0);
        TEST_ASSERT(expected[tc.break_count - 1] == tc.bytes_len);

        uint64_t pos = 0;
        for (uint32_t b = 1; b < tc.break_count; b += 1) {
            uint64_t next = grapheme_next_break(s, pos);
            TEST_ASSERT(next == expected[b]);
            pos = next;
        }
        TEST_ASSERT(grapheme_next_break(s, s.len) == s.len);

        pos = s.len;
        for (uint32_t b = tc.break_count - 1; b > 0; b -= 1) {
            uint64_t prev = grapheme_prev_break(s, pos);
            TEST_ASSERT(prev == expected[b - 1]);
            pos = prev;
        }
        TEST_ASSERT(grapheme_prev_break(s, 0) == 0);

        uint32_t cur_cluster = 0;
        for (uint64_t off = 0; off <= s.len; off += 1) {
            while (cur_cluster + 1 < tc.break_count && off >= expected[cur_cluster + 1]) {
                cur_cluster += 1;
            }
            uint64_t snapped = grapheme_snap_boundary_floor(s, off);
            TEST_ASSERT(snapped == expected[cur_cluster]);
            if (off < s.len) {
                TEST_ASSERT(grapheme_next_break(s, off) == expected[cur_cluster + 1]);
                if (off > expected[cur_cluster]) {
                    TEST_ASSERT(grapheme_prev_break(s, off) == expected[cur_cluster]);
                } else if (cur_cluster > 0) {
                    TEST_ASSERT(grapheme_prev_break(s, off) == expected[cur_cluster - 1]);
                }
            }
        }
    }

    ByteSlice flags4 = slice_from_cstr(
        "\xF0\x9F\x87\xA7\xF0\x9F\x87\xB7\xF0\x9F\x87\xA7\xF0\x9F\x87\xB7"
    );
    TEST_ASSERT(grapheme_next_break(flags4, 4) == 8);
    ByteSlice grin = slice_from_cstr("\xF0\x9F\x98\x80");
    TEST_ASSERT(grapheme_next_break(grin, 1) == 4);

    const uint8_t raw_seq[] = { 'e', 0xFFU, 0xCCU, 0x81U };
    ByteSlice rs = slice_from_parts(raw_seq, sizeof(raw_seq));
    TEST_ASSERT(grapheme_next_break(rs, 0) == 1);
    TEST_ASSERT(grapheme_next_break(rs, 1) == 2);
    TEST_ASSERT(grapheme_next_break(rs, 2) == 4);
    TEST_ASSERT(grapheme_prev_break(rs, 4) == 2);
    TEST_ASSERT(grapheme_prev_break(rs, 2) == 1);
    TEST_ASSERT(grapheme_prev_break(rs, 1) == 0);
    TEST_ASSERT(grapheme_snap_boundary_floor(rs, 3) == 2);
}

static void test_utf8_symmetry_and_lossless_roundtrip(void) {
    const uint8_t mixed[] = {
        'A',
        0x80U,
        0xBFU,
        0xC0U, 0x80U,
        0xC1U, 0xBFU,
        0xC2U, 0xA9U,
        0xE0U, 0x80U, 0x80U,
        0xE0U, 0x9FU, 0xBFU,
        0xE2U, 0x82U, 'a',
        0xEDU, 0xA0U, 0x80U,
        0xEDU, 0xBFU, 0xBFU,
        0xE4U, 0xB8U, 0xADU,
        0xF0U, 0x80U, 0x80U, 0x80U,
        0xF0U, 0x8FU, 0xBFU, 0xBFU,
        0xF4U, 0x90U, 0x80U, 0x80U,
        0xF5U, 0xFFU,
        0xF0U, 0x9FU, 0x98U, 0x80U,
        0xF0U, 0x9FU, 0x98U,
    };
    ByteSlice s = slice_from_parts(mixed, sizeof(mixed));

    TextToken fwd_tokens[64] = { 0 };
    uint64_t fwd_offsets[64] = { 0 };
    uint32_t fwd_count = 0;
    uint8_t rebuilt[sizeof(mixed)] = { 0 };
    uint64_t rebuilt_len = 0;
    uint64_t pos = 0;
    TextToken tok = { 0 };
    while (utf8_decode_next(s, pos, &tok)) {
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
            uint8_t enc[4] = { 0 };
            uint8_t enc_len = utf8_encode(tok.codepoint, enc);
            TEST_ASSERT(enc_len == tok.byte_len);
            for (uint8_t j = 0; j < enc_len; j += 1) {
                rebuilt[rebuilt_len + j] = enc[j];
            }
            rebuilt_len += enc_len;
        }
        pos += tok.byte_len;
    }
    TEST_ASSERT(pos == s.len);
    TEST_ASSERT(rebuilt_len == sizeof(mixed));
    TEST_ASSERT(slice_eq(slice_from_parts(rebuilt, rebuilt_len), s));

    uint64_t rev_pos = s.len;
    for (uint32_t i = fwd_count; i > 0; i -= 1) {
        TextToken rev_tok = { 0 };
        TEST_ASSERT(utf8_decode_prev(s, rev_pos, &rev_tok));
        TEST_ASSERT(rev_tok.is_raw_byte == fwd_tokens[i - 1].is_raw_byte);
        TEST_ASSERT(rev_tok.byte_len == fwd_tokens[i - 1].byte_len);
        TEST_ASSERT(rev_tok.codepoint == fwd_tokens[i - 1].codepoint);
        TEST_ASSERT(rev_tok.raw_byte == fwd_tokens[i - 1].raw_byte);
        rev_pos -= rev_tok.byte_len;
        TEST_ASSERT(rev_pos == fwd_offsets[i - 1]);
    }
    TEST_ASSERT(rev_pos == 0);
    TEST_ASSERT(!utf8_decode_prev(s, 0, &tok));
    TEST_ASSERT(!utf8_decode_next(s, s.len, &tok));

    const uint8_t trunc_mid[] = { 0xE2U, 0x82U, 'a' };
    ByteSlice tm = slice_from_parts(trunc_mid, sizeof(trunc_mid));
    TEST_ASSERT(utf8_decode_next(tm, 0, &tok) && tok.is_raw_byte && tok.raw_byte == 0xE2U);
    TEST_ASSERT(utf8_decode_next(tm, 1, &tok) && tok.is_raw_byte && tok.raw_byte == 0x82U);
    TEST_ASSERT(utf8_decode_next(tm, 2, &tok) && !tok.is_raw_byte && tok.codepoint == 'a');
    TEST_ASSERT(utf8_decode_prev(tm, 3, &tok) && !tok.is_raw_byte && tok.codepoint == 'a');
    TEST_ASSERT(utf8_decode_prev(tm, 2, &tok) && tok.is_raw_byte && tok.raw_byte == 0x82U);
    TEST_ASSERT(utf8_decode_prev(tm, 1, &tok) && tok.is_raw_byte && tok.raw_byte == 0xE2U);

    uint8_t enc_buf[4] = { 0 };
    TEST_ASSERT(utf8_encode(0xD800U, enc_buf) == 0);
    TEST_ASSERT(utf8_encode(0xDFFFU, enc_buf) == 0);
    TEST_ASSERT(utf8_encode(0x110000U, enc_buf) == 0);

    uint8_t hex[4] = { 0 };
    raw_byte_format_hex(0x80U, hex);
    TEST_ASSERT(slice_eq(slice_from_parts(hex, 4), slice_from_cstr("<80>")));
    raw_byte_format_hex(0xFFU, hex);
    TEST_ASSERT(slice_eq(slice_from_parts(hex, 4), slice_from_cstr("<FF>")));
}

static void test_stream_chunk_equivalence(void) {
    const uint8_t corpus[] = {
        'a',
        0xE4U, 0xB8U, 0xADU,
        0xE6U, 0x96U, 0x87U,
        0xE1U, 0x84U, 0x92U, 0xE1U, 0x85U, 0xA1U, 0xE1U, 0x86U, 0xABU,
        0xE0U, 0xA4U, 0x95U, 0xE0U, 0xA5U, 0x8DU, 0xE0U, 0xA4U, 0xB7U,
        0xF0U, 0x9FU, 0x87U, 0xA7U, 0xF0U, 0x9FU, 0x87U, 0xB7U,
        0xF0U, 0x9FU, 0x91U, 0xA8U, 0xE2U, 0x80U, 0x8DU,
        0xF0U, 0x9FU, 0x91U, 0xA9U, 0xE2U, 0x80U, 0x8DU,
        0xF0U, 0x9FU, 0x91U, 0xA7U, 0xE2U, 0x80U, 0x8DU,
        0xF0U, 0x9FU, 0x91U, 0xA6U,
        0xF0U, 0x80U, 0xE2U, 0x82U, 'x',
        0xEDU, 0xA0U, 0x80U,
        0xF0U, 0x9FU, 0x98U,
    };
    ByteSlice input = slice_from_parts(corpus, sizeof(corpus));
    TextToken expected_tokens[MAX_TEST_TOKENS] = { 0 };
    uint64_t expected_breaks[MAX_TEST_TOKENS] = { 0 };
    uint32_t expected_tok_count = 0;
    uint32_t expected_break_count = 0;
    collect_contiguous(
        input,
        expected_tokens,
        &expected_tok_count,
        expected_breaks,
        &expected_break_count
    );

    const uint64_t pat_1[] = { 1 };
    const uint64_t pat_2[] = { 2 };
    const uint64_t pat_3[] = { 3 };
    const uint64_t pat_5[] = { 5 };
    const uint64_t pat_mix[] = { 1, 3, 2, 4, 1, 7, 2 };

    verify_chunk_pattern(
        input, pat_1, 1, expected_tokens, expected_tok_count, expected_breaks, expected_break_count
    );
    verify_chunk_pattern(
        input, pat_2, 1, expected_tokens, expected_tok_count, expected_breaks, expected_break_count
    );
    verify_chunk_pattern(
        input, pat_3, 1, expected_tokens, expected_tok_count, expected_breaks, expected_break_count
    );
    verify_chunk_pattern(
        input, pat_5, 1, expected_tokens, expected_tok_count, expected_breaks, expected_break_count
    );
    verify_chunk_pattern(
        input,
        pat_mix,
        (uint32_t)(sizeof(pat_mix) / sizeof(pat_mix[0])),
        expected_tokens,
        expected_tok_count,
        expected_breaks,
        expected_break_count
    );

    Utf8StreamDecoder dec = { 0 };
    utf8_stream_init(&dec);
    ByteSlice part1 = slice_from_parts((const uint8_t[]){ 0xF0U, 0x9FU, 0x98U }, 3);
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

    ByteSlice rainbow_flag = slice_from_cstr(
        "\xF0\x9F\x8F\xB3\xEF\xB8\x8F\xE2\x80\x8D\xF0\x9F\x8C\x88"
    );
    TEST_ASSERT(grapheme_width(rainbow_flag, WIDTH_MODE_UNICODE) == 2);
    TEST_ASSERT(grapheme_width(rainbow_flag, WIDTH_MODE_LEGACY) == 1);

    const uint8_t raw_ff[1] = { 0xFFU };
    TEST_ASSERT(grapheme_width(slice_from_parts(raw_ff, 1), WIDTH_MODE_UNICODE) == 4);
    TEST_ASSERT(grapheme_width(slice_from_parts(raw_ff, 1), WIDTH_MODE_LEGACY) == 4);
}

int main(void) {
    const TestCase cases[] = {
        { "ucd_official_grapheme_vectors", test_ucd_official_grapheme_vectors },
        { "utf8_symmetry_and_lossless_roundtrip", test_utf8_symmetry_and_lossless_roundtrip },
        { "stream_chunk_equivalence", test_stream_chunk_equivalence },
        { "display_width", test_display_width },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
