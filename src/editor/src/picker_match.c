/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "picker_internal.h"

#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"

#include <assert.h>

static constexpr u32 PICKER_MAX_QUERY_CPS = 64;
static constexpr u32 PICKER_MAX_LABEL_DP_CPS = 256;
static constexpr i32 PICKER_NEG_INF = -100000000;

static constexpr i32 SCORE_MATCH = 10;
static constexpr i32 BONUS_CONSECUTIVE = 20;
static constexpr i32 BONUS_BOUNDARY_PATH = 16;
static constexpr i32 BONUS_BOUNDARY_WORD = 12;
static constexpr i32 BONUS_CAMEL = 10;
static constexpr i32 BONUS_BASENAME = 8;
static constexpr i32 PENALTY_GAP_START = -3;
static constexpr i32 PENALTY_GAP_EXTEND = -1;
static constexpr u32 LEAD_PENALTY_CAP = 8;

typedef struct {
    u32* positions;
    u32 capacity;
    u32 written;
    i32 score;
} MatchOutput;

typedef struct {
    u32 query_cps[PICKER_MAX_QUERY_CPS];
    u32 label_cps[PICKER_MAX_LABEL_DP_CPS];
    u32 label_offs[PICKER_MAX_LABEL_DP_CPS];
    u32 query_len;
    u32 label_len;
    u32 basename_idx;
} FuzzyInputs;

typedef struct {
    i32 bonus[PICKER_MAX_LABEL_DP_CPS];
    i32 prev_row[PICKER_MAX_LABEL_DP_CPS];
    i32 cur_row[PICKER_MAX_LABEL_DP_CPS];
    u8 prev_index[PICKER_MAX_QUERY_CPS][PICKER_MAX_LABEL_DP_CPS];
} FuzzyTable;

typedef struct {
    const FuzzyInputs* inputs;
    FuzzyTable* table;
    bool case_sensitive;
    bool record_path;
} FuzzyDpCtx;

/**
 * return true when query contains at least one uppercase ASCII letter.
 *
 * @param query fuzzy query bytes to inspect.
 * @return true for smart-case sensitivity, false for case-insensitive matching.
 */
static bool has_ascii_upper(ByteSlice query) {
    for (u64 index = 0; index < query.len; index += 1U) {
        if (query.ptr[index] >= 'A' && query.ptr[index] <= 'Z') {
            return true;
        }
    }
    return false;
}

/**
 * map a decoded UTF-8 token to a comparable codepoint, tagging raw bytes distinctly.
 *
 * @param token decoded token from utf8_decode_next.
 * @return unicode codepoint or tagged raw byte value.
 */
static u32 decode_token_cp(TextToken token) {
    if (token.is_raw_byte) {
        return 0x10000000U | static_cast(u32, token.raw_byte);
    }
    return token.codepoint;
}

/**
 * fold an uppercase ASCII codepoint to lowercase, leaving other codepoints unchanged.
 *
 * @param codepoint input codepoint or tagged raw byte.
 * @return ascii-lowercased codepoint.
 */
static u32 fold_ascii_lower(u32 codepoint) {
    if (codepoint >= 'A' && codepoint <= 'Z') {
        return codepoint + ('a' - 'A');
    }
    return codepoint;
}

/**
 * test whether a label codepoint matches a query codepoint under the given case mode.
 *
 * @param label_cp candidate codepoint from the label.
 * @param query_cp pattern codepoint from the query.
 * @param case_sensitive true for exact equality, false for ASCII-folded matching.
 * @return true when the codepoints match.
 */
static bool cp_matches(u32 label_cp, u32 query_cp, bool case_sensitive) {
    if (case_sensitive) {
        return label_cp == query_cp;
    }
    return fold_ascii_lower(label_cp) == fold_ascii_lower(query_cp);
}

/**
 * return true when codepoint is an ASCII word separator character for boundary scoring.
 *
 * @param codepoint preceding label codepoint.
 * @return true for underscore, hyphen, dot, or space.
 */
static bool is_ascii_word_sep(u32 codepoint) {
    if (codepoint == '_' || codepoint == '-') {
        return true;
    }
    return codepoint == '.' || codepoint == ' ';
}

/**
 * return true when cur_cp starts a camelCase transition following prev_cp.
 *
 * @param prev_cp preceding label codepoint.
 * @param cur_cp current label codepoint.
 * @return true when prev_cp is lowercase ASCII and cur_cp is uppercase ASCII.
 */
static bool is_camel_boundary(u32 prev_cp, u32 cur_cp) {
    if (cur_cp < 'A' || cur_cp > 'Z') {
        return false;
    }
    return prev_cp >= 'a' && prev_cp <= 'z';
}

/**
 * compute the path, word, or camelCase boundary bonus for a character position.
 *
 * @param prev_cp preceding label codepoint when has_prev is true.
 * @param has_prev true when cur_cp is not the first codepoint in the label.
 * @param cur_cp current label codepoint.
 * @return additive boundary score bonus.
 */
static i32 boundary_bonus(u32 prev_cp, bool has_prev, u32 cur_cp) {
    if (!has_prev || prev_cp == '/') {
        return BONUS_BOUNDARY_PATH;
    }
    if (is_ascii_word_sep(prev_cp)) {
        return BONUS_BOUNDARY_WORD;
    }
    if (is_camel_boundary(prev_cp, cur_cp)) {
        return BONUS_CAMEL;
    }
    return 0;
}

/**
 * locate the byte offset where the final path component of label begins.
 *
 * @param label path or label byte slice.
 * @return offset immediately after the last slash, or zero when no slash is present.
 */
static u64 basename_start_offset(ByteSlice label) {
    for (u64 index = label.len; index > 0; index -= 1U) {
        if (label.ptr[index - 1U] == '/') {
            return index;
        }
    }
    return 0U;
}

/**
 * test subsequence matching greedily and optionally record matched offsets and score.
 *
 * @param label candidate text to scan.
 * @param query fuzzy pattern to match.
 * @param case_sensitive true for exact case matching, false for ASCII-folded matching.
 * @param output optional output receiving match score and positions.
 * @return true when all query codepoints match in order, false otherwise.
 */
static bool greedy_subseq_match(
    ByteSlice label,
    ByteSlice query,
    bool case_sensitive,
    MatchOutput* output
) {
    u64 q_off = 0;
    u64 l_off = 0;
    u32 written = 0;
    i32 score = 0;
    u32 prev_cp = 0;
    bool has_prev_cp = false;
    bool prev_matched = false;
    u64 base_off = basename_start_offset(label);

    TextToken q_token = { 0 };
    bool have_q = utf8_decode_next(query, q_off, &q_token);
    while (have_q && l_off < label.len) {
        TextToken l_token = { 0 };
        if (!utf8_decode_next(label, l_off, &l_token)) {
            break;
        }
        u32 label_cp = decode_token_cp(l_token);
        u32 query_cp = decode_token_cp(q_token);
        if (cp_matches(label_cp, query_cp, case_sensitive)) {
            if (output != nullptr && output->positions != nullptr) {
                if (written < output->capacity) {
                    output->positions[written] = narrow_u32(l_off);
                    written += 1U;
                }
            }
            score += SCORE_MATCH;
            if (l_off >= base_off) {
                score += BONUS_BASENAME;
            }
            if (prev_matched) {
                score += BONUS_CONSECUTIVE;
            }
            score += boundary_bonus(prev_cp, has_prev_cp, label_cp);
            prev_matched = true;
            q_off += q_token.byte_len;
            have_q = false;
            if (q_off < query.len) {
                have_q = utf8_decode_next(query, q_off, &q_token);
            }
        } else {
            prev_matched = false;
        }
        prev_cp = label_cp;
        has_prev_cp = true;
        l_off += l_token.byte_len;
    }
    if (have_q) {
        return false;
    }
    if (output != nullptr) {
        output->written = written;
        output->score = score;
    }
    return true;
}

/**
 * compute the combined basename and boundary bonus at codepoint index in label.
 *
 * @param codepoints decoded label codepoints, must not be null.
 * @param index position within codepoints being scored.
 * @param basename_idx index of the first codepoint in the basename.
 * @return additive positional bonus for matching at index.
 */
static i32 position_bonus(const u32* codepoints, u32 index, u32 basename_idx) {
    i32 bonus = 0;
    if (index >= basename_idx) {
        bonus = BONUS_BASENAME;
    }
    bool has_prev = index > 0U;
    u32 prev_cp = 0U;
    if (has_prev) {
        prev_cp = codepoints[index - 1U];
    }
    return bonus + boundary_bonus(prev_cp, has_prev, codepoints[index]);
}

/**
 * decode query and label UTF-8 sequences into fixed-capacity DP input arrays.
 *
 * sets out_overflow to true when either sequence exceeds DP limits so callers can fall back.
 *
 * @param label candidate label bytes.
 * @param query fuzzy query bytes.
 * @param inputs output struct receiving decoded codepoints and byte offsets, must not be null.
 * @param out_overflow output flag set true when greedy fallback is required, must not be null.
 * @return true when decoding succeeded within DP limits, false otherwise.
 */
static bool decode_dp_inputs(
    ByteSlice label,
    ByteSlice query,
    FuzzyInputs* inputs,
    bool* out_overflow
) {
    *out_overflow = false;
    u32 query_len = 0;
    u64 q_off = 0;
    while (q_off < query.len) {
        if (query_len >= PICKER_MAX_QUERY_CPS) {
            *out_overflow = true;
            return false;
        }
        TextToken token = { 0 };
        if (!utf8_decode_next(query, q_off, &token)) {
            return false;
        }
        inputs->query_cps[query_len] = decode_token_cp(token);
        query_len += 1U;
        q_off += token.byte_len;
    }

    u32 label_len = 0;
    u32 basename_idx = 0;
    u64 l_off = 0;
    while (l_off < label.len) {
        if (label_len >= PICKER_MAX_LABEL_DP_CPS) {
            *out_overflow = true;
            return false;
        }
        TextToken token = { 0 };
        if (!utf8_decode_next(label, l_off, &token)) {
            return false;
        }
        u32 codepoint = decode_token_cp(token);
        inputs->label_cps[label_len] = codepoint;
        inputs->label_offs[label_len] = narrow_u32(l_off);
        if (codepoint == '/') {
            basename_idx = label_len + 1U;
        }
        label_len += 1U;
        l_off += token.byte_len;
    }
    if (query_len == 0 || query_len > label_len) {
        return false;
    }
    inputs->query_len = query_len;
    inputs->label_len = label_len;
    inputs->basename_idx = basename_idx;
    return true;
}

/**
 * seed per-position bonuses and the first query character row of the fuzzy DP table.
 *
 * @param state fuzzy dp inputs, table, case mode, and path recording flag, must not be null.
 */
static void fuzzy_dp_init_row(const FuzzyDpCtx* state) {
    const FuzzyInputs* inputs = state->inputs;
    FuzzyTable* table = state->table;
    for (u32 label_idx = 0; label_idx < inputs->label_len; label_idx += 1U) {
        table->bonus[label_idx] =
            position_bonus(inputs->label_cps, label_idx, inputs->basename_idx);
        if (cp_matches(inputs->label_cps[label_idx], inputs->query_cps[0], state->case_sensitive)) {
            i32 lead = -narrow_i32(min_u32(label_idx, LEAD_PENALTY_CAP));
            table->cur_row[label_idx] = SCORE_MATCH + table->bonus[label_idx] + lead;
        } else {
            table->cur_row[label_idx] = PICKER_NEG_INF;
        }
        if (state->record_path) {
            table->prev_index[0][label_idx] = 0U;
        }
    }
}

/**
 * advance the fuzzy DP table by one query character row using consecutive and gap transitions.
 *
 * @param state fuzzy dp inputs, table, case mode, and path recording flag, must not be null.
 * @param query_idx index of the query character row to compute (at least 1).
 */
static void fuzzy_dp_step_row(const FuzzyDpCtx* state, u32 query_idx) {
    const FuzzyInputs* inputs = state->inputs;
    FuzzyTable* table = state->table;
    u32 label_len = inputs->label_len;
    core_memcpy(
        table->prev_row, table->cur_row, static_cast(u64, label_len) * static_cast(u64, sizeof(i32))
    );
    i32 gap_best = PICKER_NEG_INF;
    u8 gap_idx = 0U;
    for (u32 label_idx = 0; label_idx < label_len; label_idx += 1U) {
        if (label_idx >= 2U) {
            if (gap_best > PICKER_NEG_INF) {
                gap_best += PENALTY_GAP_EXTEND;
            }
            i32 prev_gap = table->prev_row[label_idx - 2U];
            if (prev_gap > PICKER_NEG_INF) {
                i32 candidate = prev_gap + PENALTY_GAP_START + PENALTY_GAP_EXTEND;
                if (candidate > gap_best) {
                    gap_best = candidate;
                    gap_idx = narrow_u8(label_idx - 2U);
                }
            }
        }
        if (!cp_matches(
                inputs->label_cps[label_idx], inputs->query_cps[query_idx], state->case_sensitive
            )) {
            table->cur_row[label_idx] = PICKER_NEG_INF;
            if (state->record_path) {
                table->prev_index[query_idx][label_idx] = 0U;
            }
            continue;
        }
        i32 best_prev = PICKER_NEG_INF;
        u8 best_idx = 0U;
        if (label_idx >= 1U && table->prev_row[label_idx - 1U] > PICKER_NEG_INF) {
            best_prev = table->prev_row[label_idx - 1U] + BONUS_CONSECUTIVE;
            best_idx = narrow_u8(label_idx - 1U);
        }
        if (gap_best > best_prev) {
            best_prev = gap_best;
            best_idx = gap_idx;
        }
        if (best_prev <= PICKER_NEG_INF) {
            table->cur_row[label_idx] = PICKER_NEG_INF;
            if (state->record_path) {
                table->prev_index[query_idx][label_idx] = 0U;
            }
        } else {
            table->cur_row[label_idx] = best_prev + SCORE_MATCH + table->bonus[label_idx];
            if (state->record_path) {
                table->prev_index[query_idx][label_idx] = best_idx;
            }
        }
    }
}

/**
 * trace back the optimal DP path ending at best_idx and emit byte offsets into output.
 *
 * @param inputs decoded codepoints and byte offsets, must not be null.
 * @param table completed DP table containing backpointers, must not be null.
 * @param best_idx ending label codepoint index with the maximum score.
 * @param output match output with non-null positions array, must not be null.
 */
static void fuzzy_dp_reconstruct(
    const FuzzyInputs* inputs,
    const FuzzyTable* table,
    u32 best_idx,
    MatchOutput* output
) {
    u32 path_idx[PICKER_MAX_QUERY_CPS];
    u32 cur_idx = best_idx;
    for (u32 query_idx = inputs->query_len; query_idx > 0; query_idx -= 1U) {
        path_idx[query_idx - 1U] = cur_idx;
        if (query_idx > 1U) {
            cur_idx = table->prev_index[query_idx - 1U][cur_idx];
        }
    }
    u32 written = min_u32(inputs->query_len, output->capacity);
    for (u32 index = 0; index < written; index += 1U) {
        output->positions[index] = inputs->label_offs[path_idx[index]];
    }
    output->written = written;
}

/**
 * compute the optimal fuzzy match score and optional matched byte offsets via DP.
 *
 * falls back to greedy matching when query or label exceeds fixed DP capacity limits.
 *
 * @param label candidate label bytes.
 * @param query fuzzy query bytes.
 * @param output optional output receiving score and matched byte offsets.
 * @return true when query matches label, false otherwise.
 */
static bool fuzzy_match_dp(ByteSlice label, ByteSlice query, MatchOutput* output) {
    if (query.len == 0) {
        if (output != nullptr) {
            output->score = 0;
            output->written = 0;
        }
        return true;
    }
    bool case_sensitive = has_ascii_upper(query);
    if (!greedy_subseq_match(label, query, case_sensitive, nullptr)) {
        return false;
    }

    FuzzyInputs inputs = { 0 };
    bool overflow = false;
    if (!decode_dp_inputs(label, query, &inputs, &overflow)) {
        if (overflow) {
            return greedy_subseq_match(label, query, case_sensitive, output);
        }
        return false;
    }

    FuzzyTable table = { 0 };
    bool record_path = false;
    if (output != nullptr && output->positions != nullptr) {
        record_path = true;
    }
    FuzzyDpCtx ctx = {
        .inputs = &inputs,
        .table = &table,
        .case_sensitive = case_sensitive,
        .record_path = record_path,
    };
    fuzzy_dp_init_row(&ctx);
    for (u32 query_idx = 1U; query_idx < inputs.query_len; query_idx += 1U) {
        fuzzy_dp_step_row(&ctx, query_idx);
    }

    i32 best_score = PICKER_NEG_INF;
    u32 best_idx = 0U;
    for (u32 label_idx = 0; label_idx < inputs.label_len; label_idx += 1U) {
        if (table.cur_row[label_idx] > best_score) {
            best_score = table.cur_row[label_idx];
            best_idx = label_idx;
        }
    }
    if (best_score <= PICKER_NEG_INF) {
        return false;
    }
    if (output != nullptr) {
        output->score = best_score;
        if (record_path) {
            fuzzy_dp_reconstruct(&inputs, &table, best_idx, output);
        }
    }
    return true;
}

/**
 * record byte offsets in label corresponding to the optimal fuzzy match of query.
 *
 * @param label candidate text to match against.
 * @param query fuzzy query string.
 * @param out_positions output array receiving matched byte offsets; may be null if capacity is
 * zero.
 * @param capacity maximum number of byte offsets that fit in out_positions.
 * @return number of offsets written into out_positions, or zero on empty query or mismatch.
 */
u32 picker_match_positions(ByteSlice label, ByteSlice query, u32* out_positions, u32 capacity) {
    assert(out_positions != nullptr || capacity == 0U);
    if (query.len == 0 || capacity == 0U) {
        return 0U;
    }
    MatchOutput output = {
        .positions = out_positions,
        .capacity = capacity,
        .written = 0U,
        .score = 0,
    };
    if (!fuzzy_match_dp(label, query, &output)) {
        return 0U;
    }
    return output.written;
}

/**
 * compute the picker's fuzzy match score for query against label.
 *
 * @param label candidate text to score.
 * @param query fuzzy pattern to match against label.
 * @param out_score optional output receiving the computed score when matched.
 * @return true when query matches label as a subsequence, false otherwise.
 */
bool picker_fuzzy_score(ByteSlice label, ByteSlice query, i32* out_score) {
    MatchOutput output = { 0 };
    if (!fuzzy_match_dp(label, query, &output)) {
        return false;
    }
    if (out_score != nullptr) {
        *out_score = output.score;
    }
    return true;
}

/**
 * compare two picker matches by descending score, ascending label length, then item index.
 *
 * @param items item array backing match indices, must not be null.
 * @param left first match record to compare.
 * @param right second match record to compare.
 * @return negative if left ranks before right, positive if after, zero if equal.
 */
static i32 cmp_match(const PickerItem* items, PickerMatch left, PickerMatch right) {
    if (left.score != right.score) {
        if (left.score > right.score) {
            return -1;
        }
        return 1;
    }
    u32 len_left = items[left.item_idx].label_len;
    u32 len_right = items[right.item_idx].label_len;
    if (len_left != len_right) {
        if (len_left < len_right) {
            return -1;
        }
        return 1;
    }
    if (left.item_idx != right.item_idx) {
        if (left.item_idx < right.item_idx) {
            return -1;
        }
        return 1;
    }
    return 0;
}

/**
 * restore the max-heap invariant below start within matches[0..end).
 *
 * @param items item array backing match indices, must not be null.
 * @param matches match heap buffer, must not be null.
 * @param start root index to sift downward.
 * @param end exclusive upper bound of the heap slice.
 */
static void sift_down_match(const PickerItem* items, PickerMatch* matches, u32 start, u32 end) {
    u32 root = start;
    while (root * 2U + 1U < end) {
        u32 child = root * 2U + 1U;
        if (child + 1U < end && cmp_match(items, matches[child], matches[child + 1U]) < 0) {
            child += 1U;
        }
        if (cmp_match(items, matches[root], matches[child]) >= 0) {
            return;
        }
        PickerMatch tmp = matches[root];
        matches[root] = matches[child];
        matches[child] = tmp;
        root = child;
    }
}

/**
 * sort picker match records in place using heapsort with cmp_match ordering.
 *
 * @param items item array backing match indices, must not be null.
 * @param matches match array to sort, must not be null when count >= 2.
 * @param count number of entries in matches.
 */
static void sort_matches(const PickerItem* items, PickerMatch* matches, u32 count) {
    if (count < 2U) {
        return;
    }
    for (u32 start = count / 2U; start > 0; start -= 1U) {
        sift_down_match(items, matches, start - 1U, count);
    }
    for (u32 end = count; end > 1U; end -= 1U) {
        PickerMatch tmp = matches[0];
        matches[0] = matches[end - 1U];
        matches[end - 1U] = tmp;
        sift_down_match(items, matches, 0, end - 1U);
    }
}

/**
 * rebuild and sort picker's filtered match list against the current query text.
 *
 * @param picker picker state to refilter, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_refilter(PickerState* picker) {
    byte_buffer_clear(picker->matches);
    picker->selected = 0;
    picker->scroll_top = 0;
    u32 count = picker_item_count(picker);
    ByteSlice query = byte_buffer_slice(picker->query);
    const PickerItem* items = reinterpret_cast(const PickerItem*, byte_buffer_data(picker->items));
    bool bypass_fuzzy = picker->kind == PICKER_GREP;
    for (u32 index = 0; index < count; index += 1U) {
        ByteSlice label = picker_item_label(picker, &items[index]);
        MatchOutput output = { 0 };
        if (bypass_fuzzy || query.len == 0) {
            TRY(picker_ensure_buf(&picker->matches, picker->allocator));
            PickerMatch rec = { .item_idx = index, .score = 0 };
            TRY(picker_append_raw(picker->matches, &rec, static_cast(u64, sizeof(rec))));
        } else if (fuzzy_match_dp(label, query, &output)) {
            TRY(picker_ensure_buf(&picker->matches, picker->allocator));
            PickerMatch rec = { .item_idx = index, .score = output.score };
            TRY(picker_append_raw(picker->matches, &rec, static_cast(u64, sizeof(rec))));
        }
    }
    if (!bypass_fuzzy && query.len > 0) {
        u32 match_count = picker_match_count(picker);
        if (match_count >= 2U) {
            sort_matches(
                items, reinterpret_cast(PickerMatch*, byte_buffer_mutable_data(picker->matches)),
                match_count
            );
        }
    }
    return STATUS_OK;
}
