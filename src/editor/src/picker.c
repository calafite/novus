/*
 * author: Walter Linhares
 * created: 2026-11-06
 * modified: 2026-12-28
 */
#include "editor/picker.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/grammar_install.h"
#include "editor/keyhelp.h"
#include "editor/keymap.h"
#include "editor/lsp_cmd.h"
#include "editor/msgbuf.h"
#include "workspace_internal.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"
#include "lsp/diag.h"
#include "lsp/feature.h"
#include "term/input.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "ui/gitignore.h"

#include <assert.h>

constexpr u32 PICKER_MAX_DEPTH = 32;
constexpr u32 PICKER_MAX_FILES = 65536;
constexpr u64 PICKER_GITIGNORE_MAX = 1ULL << 20;
constexpr u32 PICKER_MAX_QUERY_CPS = 64;
constexpr u32 PICKER_MAX_LABEL_DP_CPS = 256;
constexpr u32 MAX_SCALAR = 0x10FFFFU;
constexpr i32 PICKER_NEG_INF = -100000000;

constexpr i32 SCORE_MATCH = 10;
constexpr i32 BONUS_CONSECUTIVE = 20;
constexpr i32 BONUS_BOUNDARY_PATH = 16;
constexpr i32 BONUS_BOUNDARY_WORD = 12;
constexpr i32 BONUS_CAMEL = 10;
constexpr i32 BONUS_BASENAME = 8;
constexpr i32 PENALTY_GAP_START = -3;
constexpr i32 PENALTY_GAP_EXTEND = -1;
constexpr u32 LEAD_PENALTY_CAP = 8;

typedef struct {
    u32 rel_off;
    u32 rel_len;
    u32 depth;
} DirWorkItem;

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

typedef struct {
    ByteBuffer* strings;
    ByteBuffer* items;
    ByteBuffer* work_str;
    ByteBuffer* work_stack;
    ByteBuffer* pending_dirs;
    ByteBuffer* names;
    ByteBuffer* entries;
    ByteBuffer* dir_buf;
    ByteBuffer* cur_rel_buf;
    ByteBuffer* rel_buf;
    ByteBuffer* open_buf;
    ByteBuffer* gi_path;
    ByteBuffer* gi_data;
    IgnoreSet* level_sets[PICKER_MAX_DEPTH + 1U];
    u32 level_prefix_len[PICKER_MAX_DEPTH + 1U];
    u32 active_levels;
    u32 file_count;
    bool custom_root;
    Allocator allocator;
    ByteSlice walk_root;
} FileWalkCtx;

typedef struct {
    ByteBuffer* cfg_dir;
    ByteBuffer* so_path;
    ByteBuffer* label_buf;
    bool have_cfg;
} GrammarScanCtx;

/**
 * lazily allocate a byte buffer using allocator when slot is null.
 *
 * @param slot pointer to a byte buffer handle slot, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * append length raw bytes from data onto buffer.
 *
 * @param buffer destination byte buffer, must not be null.
 * @param data source bytes pointer, must be non-null when length is nonzero.
 * @param length number of bytes to append.
 * @return success on completion, overflow, or an allocation error.
 */
static ExecStatus append_raw(ByteBuffer* buffer, const void* data, u64 length) {
    return byte_buffer_append(buffer, slice_from_parts(reinterpret_cast(const u8*, data), length));
}

/**
 * return true when byte is an ASCII space or horizontal tab.
 *
 * @param byte input byte to classify.
 * @return true for space or tab, false otherwise.
 */
static bool is_space_byte(u8 byte) {
    if (byte == ' ') {
        return true;
    }
    return byte == '\t';
}

/**
 * return true when codepoint is a printable Unicode scalar outside C0, C1, and surrogate ranges.
 *
 * @param codepoint decoded Unicode codepoint to classify.
 * @return true for printable scalar values, false otherwise.
 */
static bool is_scalar_printable(u32 codepoint) {
    if (codepoint < 0x20U) {
        return false;
    }
    if (codepoint > MAX_SCALAR) {
        return false;
    }
    if (codepoint >= 0x7FU && codepoint <= 0x9FU) {
        return false;
    }
    if (codepoint >= 0xD800U && codepoint <= 0xDFFFU) {
        return false;
    }
    return true;
}

/**
 * return true when chord represents an unmodified printable codepoint for query entry.
 *
 * @param chord key chord to inspect, must not be null.
 * @return true when chord inserts text into the picker query.
 */
static bool is_picker_text_key(const KeyChord* chord) {
    constexpr u8 BLOCKING_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    if (chord->code != KEY_CODEPOINT) {
        return false;
    }
    if ((chord->mods & BLOCKING_MODS) != 0) {
        return false;
    }
    return is_scalar_printable(chord->codepoint);
}

/**
 * clear query text, item lists, matches, and scroll position without freeing capacity.
 *
 * @param picker picker state to reset, must not be null.
 */
static void picker_reset_contents(PickerState* picker) {
    byte_buffer_clear(picker->query);
    picker->cursor = 0;
    byte_buffer_clear(picker->strings);
    byte_buffer_clear(picker->items);
    byte_buffer_clear(picker->matches);
    picker->selected = 0;
    picker->scroll_top = 0;
}

/**
 * initialize picker state buffers and selection indices to empty defaults.
 *
 * @param picker picker state to initialize, must not be null.
 * @param allocator allocator used for picker buffers.
 */
void picker_init(PickerState* picker, Allocator allocator) {
    assert(picker != nullptr);
    *picker = (PickerState){ .allocator = allocator };
}

/**
 * release all heap buffers owned by picker and reset its fields to zero.
 *
 * @param picker picker state to destroy, must not be null.
 */
void picker_destroy(PickerState* picker) {
    assert(picker != nullptr);
    byte_buffer_destroy(picker->matches);
    byte_buffer_destroy(picker->items);
    byte_buffer_destroy(picker->strings);
    byte_buffer_destroy(picker->query);
    *picker = (PickerState){ 0 };
}

/**
 * clear picker contents and return the workspace to normal mode.
 *
 * @param workspace active workspace owning the picker, must not be null.
 */
void picker_close(Workspace* workspace) {
    assert(workspace != nullptr);
    picker_reset_contents(&workspace->picker);
    workspace->mode = MODE_NORMAL;
}

/**
 * return the total number of unfiltered items stored in picker.
 *
 * @param picker picker state to inspect, must not be null.
 * @return number of PickerItem entries currently stored.
 */
u32 picker_item_count(const PickerState* picker) {
    assert(picker != nullptr);
    return narrow_u32(byte_buffer_length(picker->items) / static_cast(u64, sizeof(PickerItem)));
}

/**
 * return the number of items matching the current query.
 *
 * @param picker picker state to inspect, must not be null.
 * @return number of PickerMatch entries currently stored.
 */
u32 picker_match_count(const PickerState* picker) {
    assert(picker != nullptr);
    return narrow_u32(byte_buffer_length(picker->matches) / static_cast(u64, sizeof(PickerMatch)));
}

/**
 * return a read-only pointer to the item at index in the unfiltered list.
 *
 * caller must ensure index is strictly less than picker_item_count(picker).
 *
 * @param picker picker state to inspect, must not be null.
 * @param index zero-based item index.
 * @return pointer to the requested PickerItem.
 */
const PickerItem* picker_item_at(const PickerState* picker, u32 index) {
    assert(picker != nullptr);
    assert(index < picker_item_count(picker));
    return &reinterpret_cast(const PickerItem*, byte_buffer_data(picker->items))[index];
}

/**
 * return a read-only pointer to the match record at index in the filtered list.
 *
 * caller must ensure index is strictly less than picker_match_count(picker).
 *
 * @param picker picker state to inspect, must not be null.
 * @param index zero-based match index.
 * @return pointer to the requested PickerMatch.
 */
const PickerMatch* picker_match_at(const PickerState* picker, u32 index) {
    assert(picker != nullptr);
    assert(index < picker_match_count(picker));
    return &reinterpret_cast(const PickerMatch*, byte_buffer_data(picker->matches))[index];
}

/**
 * return a byte slice viewing the label text of item inside picker's string buffer.
 *
 * @param picker picker state owning the string buffer, must not be null.
 * @param item item record belonging to picker, must not be null.
 * @return byte slice referencing item's label bytes.
 */
ByteSlice picker_item_label(const PickerState* picker, const PickerItem* item) {
    assert(picker != nullptr);
    assert(item != nullptr);
    if (item->label_len == 0U) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(picker->strings) + item->label_off, item->label_len);
}

/**
 * return a byte slice viewing the path text of item inside picker's string buffer.
 *
 * @param picker picker state owning the string buffer, must not be null.
 * @param item item record belonging to picker, must not be null.
 * @return byte slice referencing item's path bytes.
 */
ByteSlice picker_item_path(const PickerState* picker, const PickerItem* item) {
    assert(picker != nullptr);
    assert(item != nullptr);
    if (item->path_len == 0U) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(picker->strings) + item->path_off, item->path_len);
}

/**
 * compute how many list rows fit inside the picker box for the terminal size.
 *
 * @param term_rows terminal height in rows.
 * @param term_cols terminal width in columns.
 * @return number of visible list rows, or zero when either dimension is zero.
 */
u32 picker_visible_rows(u16 term_rows, u16 term_cols) {
    if (term_rows == 0U || term_cols == 0U) {
        return 0U;
    }
    if (term_rows < 5U || term_cols < 12U) {
        return static_cast(u32, term_rows) - 1U;
    }
    u32 box_h = max_u32(5U, min_u32(term_rows, (static_cast(u32, term_rows) * 4U) / 5U));
    return box_h - 4U;
}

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
static ExecStatus picker_refilter(PickerState* picker) {
    byte_buffer_clear(picker->matches);
    picker->selected = 0;
    picker->scroll_top = 0;
    u32 count = picker_item_count(picker);
    ByteSlice query = byte_buffer_slice(picker->query);
    const PickerItem* items = reinterpret_cast(const PickerItem*, byte_buffer_data(picker->items));
    for (u32 index = 0; index < count; index += 1U) {
        ByteSlice label = picker_item_label(picker, &items[index]);
        MatchOutput output = { 0 };
        if (query.len == 0) {
            TRY(ensure_buf(&picker->matches, picker->allocator));
            PickerMatch rec = { .item_idx = index, .score = 0 };
            TRY(append_raw(picker->matches, &rec, static_cast(u64, sizeof(rec))));
        } else if (fuzzy_match_dp(label, query, &output)) {
            TRY(ensure_buf(&picker->matches, picker->allocator));
            PickerMatch rec = { .item_idx = index, .score = output.score };
            TRY(append_raw(picker->matches, &rec, static_cast(u64, sizeof(rec))));
        }
    }
    if (query.len > 0) {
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

/**
 * join base and relative path segments into out, inserting a slash when needed.
 *
 * @param out destination byte buffer overwritten with the joined path, must not be null.
 * @param base leading path segment.
 * @param rel trailing relative path segment.
 * @return success on completion, or an allocation error.
 */
static ExecStatus join_path_parts(ByteBuffer* out, ByteSlice base, ByteSlice rel) {
    byte_buffer_clear(out);
    if (base.len > 0) {
        TRY(byte_buffer_append(out, base));
        if (rel.len > 0 && base.ptr[base.len - 1U] != '/') {
            TRY(byte_buffer_append(out, SLICE_LIT("/")));
        }
    }
    if (rel.len > 0) {
        return byte_buffer_append(out, rel);
    }
    return STATUS_OK;
}

/**
 * append a file picker item, reusing label storage when open_path matches label.
 *
 * @param strings destination string buffer, must not be null.
 * @param items destination PickerItem array buffer, must not be null.
 * @param label relative display label bytes.
 * @param open_path filesystem path used when opening the file.
 * @param same_str true when open_path shares the exact bytes of label.
 * @return success on completion, overflow if offsets exceed u32, or an allocation error.
 */
static ExecStatus push_file_item(
    ByteBuffer* strings,
    ByteBuffer* items,
    ByteSlice label,
    ByteSlice open_path,
    bool same_str
) {
    if (label.len > UINT32_MAX || open_path.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 strings_len = byte_buffer_length(strings);
    if (strings_len > static_cast(u64, UINT32_MAX) - label.len) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 label_off = narrow_u32(strings_len);
    u32 label_len = narrow_u32(label.len);
    TRY(byte_buffer_append(strings, label));
    u32 path_off = label_off;
    u32 path_len = label_len;
    if (!same_str) {
        strings_len = byte_buffer_length(strings);
        if (strings_len > static_cast(u64, UINT32_MAX) - open_path.len) {
            return STATUS_ERR_OVERFLOW;
        }
        path_off = narrow_u32(strings_len);
        path_len = narrow_u32(open_path.len);
        TRY(byte_buffer_append(strings, open_path));
    }
    PickerItem item = {
        .label_off = label_off,
        .label_len = label_len,
        .path_off = path_off,
        .path_len = path_len,
        .buffer_id = 0,
    };
    return append_raw(items, &item, static_cast(u64, sizeof(item)));
}

/**
 * record a relative directory path and traversal depth onto a directory work stack.
 *
 * @param work_str backing string buffer storing directory paths, must not be null.
 * @param work_stack destination array of DirWorkItem records, must not be null.
 * @param rel relative path bytes of the directory.
 * @param depth recursion depth of the directory relative to the walk root.
 * @return success on completion, overflow if offsets exceed u32, or an allocation error.
 */
static ExecStatus push_work_dir(
    ByteBuffer* work_str,
    ByteBuffer* work_stack,
    ByteSlice rel,
    u32 depth
) {
    if (rel.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 work_len = byte_buffer_length(work_str);
    if (work_len > static_cast(u64, UINT32_MAX) - rel.len) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 off = narrow_u32(work_len);
    if (rel.len > 0) {
        TRY(byte_buffer_append(work_str, rel));
    }
    DirWorkItem work_item = { .rel_off = off, .rel_len = narrow_u32(rel.len), .depth = depth };
    return append_raw(work_stack, &work_item, static_cast(u64, sizeof(work_item)));
}

/**
 * read and parse a directory's .gitignore file into set when present and within size cap.
 *
 * @param set ignore rule set populated for the directory level, must not be null.
 * @param scratch temporary arena used during stat and read, must not be null.
 * @param dir_path directory containing the optional .gitignore file.
 * @param gi_path reusable path buffer, must not be null.
 * @param gi_data reusable file data buffer, must not be null.
 * @return success on completion or non-fatal read miss, or an OOM or parse error.
 */
static ExecStatus load_level_gitignore(
    IgnoreSet* set,
    Arena* scratch,
    ByteSlice dir_path,
    ByteBuffer* gi_path,
    ByteBuffer* gi_data
) {
    TRY(join_path_parts(gi_path, dir_path, SLICE_LIT(".gitignore")));
    ByteSlice path_slice = byte_buffer_slice(gi_path);
    ArenaMark mark = arena_mark(scratch);
    FileStat file_stat = { 0 };
    ExecStatus stat_status = fs_stat_path(scratch, path_slice, &file_stat);
    arena_rewind(scratch, mark);
    if (stat_status == STATUS_ERR_OOM) {
        return stat_status;
    }
    if (stat_status != STATUS_OK || !file_stat.is_reg) {
        return STATUS_OK;
    }
    if (file_stat.size > PICKER_GITIGNORE_MAX) {
        return STATUS_OK;
    }
    byte_buffer_clear(gi_data);
    ArenaMark read_mark = arena_mark(scratch);
    ExecStatus read_status = fs_read_file(scratch, path_slice, gi_data);
    arena_rewind(scratch, read_mark);
    if (read_status == STATUS_ERR_OOM) {
        return read_status;
    }
    if (read_status != STATUS_OK) {
        return STATUS_OK;
    }
    return ignore_set_parse(set, byte_buffer_slice(gi_data));
}

/**
 * evaluate stacked gitignore rule sets from root through max_level against rel_path.
 *
 * @param level_sets active ignore sets indexed by depth, must not be null.
 * @param prefix_lens byte lengths of directory prefixes per depth, must not be null.
 * @param max_level deepest active directory level to consult.
 * @param rel_path path relative to the walk root.
 * @param is_dir true when testing a directory entry.
 * @return true when the final matching rule excludes rel_path.
 */
static bool is_gitignored(
    IgnoreSet* const* level_sets,
    const u32* prefix_lens,
    u32 max_level,
    ByteSlice rel_path,
    bool is_dir
) {
    IgnoreVerdict verdict = IGNORE_UNSET;
    for (u32 level = 0; level <= max_level; level += 1U) {
        const IgnoreSet* set = level_sets[level];
        if (ignore_set_count(set) == 0U) {
            continue;
        }
        ByteSlice sub = slice_drop(rel_path, prefix_lens[level]);
        IgnoreVerdict got = ignore_set_match(set, sub, is_dir);
        if (got != IGNORE_UNSET) {
            verdict = got;
        }
    }
    return verdict == IGNORE_EXCLUDED;
}

/**
 * initialize all reusable buffers owned by a recursive file walk context.
 *
 * @param walk file walk context to initialize, must not be null.
 */
static ExecStatus file_walk_init(FileWalkCtx* walk, Allocator allocator) {
    *walk = (FileWalkCtx){ .allocator = allocator };
    TRY(byte_buffer_create(allocator, 0, &walk->strings));
    TRY(byte_buffer_create(allocator, 0, &walk->items));
    TRY(byte_buffer_create(allocator, 0, &walk->work_str));
    TRY(byte_buffer_create(allocator, 0, &walk->work_stack));
    TRY(byte_buffer_create(allocator, 0, &walk->pending_dirs));
    TRY(byte_buffer_create(allocator, 0, &walk->names));
    TRY(byte_buffer_create(allocator, 0, &walk->entries));
    TRY(byte_buffer_create(allocator, 0, &walk->dir_buf));
    TRY(byte_buffer_create(allocator, 0, &walk->cur_rel_buf));
    TRY(byte_buffer_create(allocator, 0, &walk->rel_buf));
    TRY(byte_buffer_create(allocator, 0, &walk->open_buf));
    TRY(byte_buffer_create(allocator, 0, &walk->gi_path));
    return byte_buffer_create(allocator, 0, &walk->gi_data);
}

/**
 * destroy stacked gitignore sets down to target_depth.
 *
 * @param walk file walk context owning the ignore set stack, must not be null.
 * @param target_depth number of active directory levels to retain.
 */
static void file_walk_pop_levels(FileWalkCtx* walk, u32 target_depth) {
    while (walk->active_levels > target_depth) {
        walk->active_levels -= 1U;
        ignore_set_destroy(walk->level_sets[walk->active_levels]);
        walk->level_sets[walk->active_levels] = nullptr;
    }
}

/**
 * release all temporary buffers and ignore sets owned by a file walk context.
 *
 * @param walk file walk context to tear down, must not be null.
 */
static void file_walk_destroy(FileWalkCtx* walk) {
    file_walk_pop_levels(walk, 0U);
    byte_buffer_destroy(walk->gi_data);
    byte_buffer_destroy(walk->gi_path);
    byte_buffer_destroy(walk->open_buf);
    byte_buffer_destroy(walk->rel_buf);
    byte_buffer_destroy(walk->cur_rel_buf);
    byte_buffer_destroy(walk->dir_buf);
    byte_buffer_destroy(walk->entries);
    byte_buffer_destroy(walk->names);
    byte_buffer_destroy(walk->pending_dirs);
    byte_buffer_destroy(walk->work_stack);
    byte_buffer_destroy(walk->work_str);
    byte_buffer_destroy(walk->items);
    byte_buffer_destroy(walk->strings);
}

/**
 * filter and record a single directory entry discovered during recursive file traversal.
 *
 * @param walk file walk context storing buffers, ignore rules, and results, must not be null.
 * @param scratch temporary arena used for symlink and stat checks, must not be null.
 * @param entry directory entry metadata to process, must not be null.
 * @param depth recursion depth of the parent directory.
 * @return success on completion, or an OOM or buffer overflow error.
 */
static ExecStatus file_walk_handle_entry(
    FileWalkCtx* walk,
    Arena* scratch,
    const FsDirEntry* entry,
    u32 depth
) {
    ByteSlice name = slice_empty();
    if (entry->name_len > 0U) {
        name = slice_from_parts(byte_buffer_data(walk->names) + entry->name_off, entry->name_len);
    }
    ByteSlice cur_rel = byte_buffer_slice(walk->cur_rel_buf);
    TRY(join_path_parts(walk->rel_buf, cur_rel, name));
    ByteSlice rel_slice = byte_buffer_slice(walk->rel_buf);
    ByteSlice open_slice = rel_slice;
    if (walk->custom_root) {
        TRY(join_path_parts(walk->open_buf, walk->walk_root, rel_slice));
        open_slice = byte_buffer_slice(walk->open_buf);
    }

    if (entry->is_dir) {
        if (slice_eq(name, SLICE_LIT(".git")) || slice_eq(name, SLICE_LIT(".cache"))) {
            return STATUS_OK;
        }
        if (is_gitignored(walk->level_sets, walk->level_prefix_len, depth, rel_slice, true)) {
            return STATUS_OK;
        }
        if (depth >= PICKER_MAX_DEPTH) {
            return STATUS_OK;
        }
        ArenaMark sym_mark = arena_mark(scratch);
        bool is_link = false;
        ExecStatus sym_status = fs_is_symlink(scratch, open_slice, &is_link);
        arena_rewind(scratch, sym_mark);
        if (sym_status == STATUS_ERR_OOM) {
            return sym_status;
        }
        if (sym_status != STATUS_OK || is_link) {
            return STATUS_OK;
        }
        return push_work_dir(walk->work_str, walk->pending_dirs, rel_slice, depth + 1U);
    }

    if (is_gitignored(walk->level_sets, walk->level_prefix_len, depth, rel_slice, false)) {
        return STATUS_OK;
    }
    ArenaMark stat_mark = arena_mark(scratch);
    FileStat file_stat = { 0 };
    ExecStatus stat_status = fs_stat_path(scratch, open_slice, &file_stat);
    arena_rewind(scratch, stat_mark);
    if (stat_status == STATUS_ERR_OOM) {
        return stat_status;
    }
    if (stat_status != STATUS_OK || !file_stat.is_reg) {
        return STATUS_OK;
    }
    TRY(push_file_item(walk->strings, walk->items, rel_slice, open_slice, !walk->custom_root));
    walk->file_count += 1U;
    return STATUS_OK;
}

/**
 * list one directory, load its gitignore rules, collect files, and push child dirs onto the stack.
 *
 * @param walk file walk context storing buffers, ignore rules, and results, must not be null.
 * @param scratch temporary arena used for directory listing and stat calls, must not be null.
 * @param current directory work item popped from work_stack.
 * @return success on completion or non-fatal child directory error, or a fatal walk error.
 */
static ExecStatus file_walk_visit_dir(FileWalkCtx* walk, Arena* scratch, DirWorkItem current) {
    file_walk_pop_levels(walk, current.depth);
    byte_buffer_clear(walk->cur_rel_buf);
    if (current.rel_len > 0) {
        ByteSlice rel_part =
            slice_from_parts(byte_buffer_data(walk->work_str) + current.rel_off, current.rel_len);
        TRY(byte_buffer_append(walk->cur_rel_buf, rel_part));
    }
    ByteSlice cur_rel = byte_buffer_slice(walk->cur_rel_buf);
    ByteSlice dir_path = walk->walk_root;
    if (current.rel_len > 0) {
        if (!walk->custom_root) {
            dir_path = cur_rel;
        } else {
            TRY(join_path_parts(walk->dir_buf, walk->walk_root, cur_rel));
            dir_path = byte_buffer_slice(walk->dir_buf);
        }
    }

    ArenaMark list_mark = arena_mark(scratch);
    ExecStatus list_status = fs_list_dir(scratch, dir_path, walk->names, walk->entries);
    arena_rewind(scratch, list_mark);
    if (list_status != STATUS_OK) {
        if (current.depth == 0U || list_status == STATUS_ERR_OOM) {
            return list_status;
        }
        return STATUS_OK;
    }

    assert(current.depth == walk->active_levels);
    assert(current.depth <= PICKER_MAX_DEPTH);
    TRY(ignore_set_create(walk->allocator, &walk->level_sets[current.depth]));
    if (cur_rel.len == 0) {
        walk->level_prefix_len[current.depth] = 0U;
    } else {
        walk->level_prefix_len[current.depth] = narrow_u32(cur_rel.len + 1U);
    }
    walk->active_levels += 1U;
    TRY(load_level_gitignore(
        walk->level_sets[current.depth], scratch, dir_path, walk->gi_path, walk->gi_data
    ));

    byte_buffer_clear(walk->pending_dirs);
    u64 count = byte_buffer_length(walk->entries) / static_cast(u64, sizeof(FsDirEntry));
    const FsDirEntry* recs = reinterpret_cast(const FsDirEntry*, byte_buffer_data(walk->entries));
    for (u64 index = 0; index < count; index += 1U) {
        if (walk->file_count >= PICKER_MAX_FILES) {
            break;
        }
        TRY(file_walk_handle_entry(walk, scratch, &recs[index], current.depth));
    }

    u64 dir_count = byte_buffer_length(walk->pending_dirs) / static_cast(u64, sizeof(DirWorkItem));
    const DirWorkItem* pending =
        reinterpret_cast(const DirWorkItem*, byte_buffer_data(walk->pending_dirs));
    for (u64 index = dir_count; index > 0; index -= 1U) {
        TRY(append_raw(
            walk->work_stack, &pending[index - 1U], static_cast(u64, sizeof(DirWorkItem))
        ));
    }
    return STATUS_OK;
}

/**
 * walk root_dir recursively, respecting gitignore rules, and open a file picker.
 *
 * @param workspace active workspace to switch into picker mode, must not be null.
 * @param scratch temporary arena used for filesystem probes, must not be null.
 * @param root_dir directory root to traverse; empty or "." walks the current directory.
 * @return success on completion, or a filesystem or allocation error.
 */
[[nodiscard]] ExecStatus picker_open_files(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice root_dir
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);

    while (root_dir.len > 1U && root_dir.ptr[root_dir.len - 1U] == '/') {
        root_dir = slice_take(root_dir, root_dir.len - 1U);
    }
    bool is_default_root = root_dir.len == 0;
    if (!is_default_root && root_dir.len == 1U) {
        is_default_root = root_dir.ptr[0] == '.';
    }

    FileWalkCtx ctx = { 0 };
    ExecStatus status = file_walk_init(&ctx, workspace->allocator);
    ctx.custom_root = !is_default_root;
    if (ctx.custom_root) {
        ctx.walk_root = root_dir;
    } else {
        ctx.walk_root = SLICE_LIT(".");
    }

    if (status == STATUS_OK) {
        status = push_work_dir(ctx.work_str, ctx.work_stack, slice_empty(), 0);
    }
    while (status == STATUS_OK && byte_buffer_length(ctx.work_stack) > 0) {
        if (ctx.file_count >= PICKER_MAX_FILES) {
            break;
        }
        u64 new_len = byte_buffer_length(ctx.work_stack) - static_cast(u64, sizeof(DirWorkItem));
        u64 item_idx = new_len / static_cast(u64, sizeof(DirWorkItem));
        DirWorkItem current =
            reinterpret_cast(const DirWorkItem*, byte_buffer_data(ctx.work_stack))[item_idx];
        status = byte_buffer_resize(ctx.work_stack, new_len);
        if (status == STATUS_OK) {
            status = file_walk_visit_dir(&ctx, scratch, current);
        }
    }

    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_FILES, &ctx.strings, &ctx.items);
    }
    file_walk_destroy(&ctx);
    return status;
}

/**
 * populate and open the picker with all buffers currently registered in workspace.
 *
 * @param workspace active workspace to inspect and switch into picker mode, must not be null.
 * @return success on completion, overflow on string limits, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_open_buffers(Workspace* workspace) {
    assert(workspace != nullptr);

    ByteBuffer* strings = nullptr;
    ByteBuffer* items = nullptr;
    ByteBuffer* label_buf = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &strings);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &items);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &label_buf);
    }

    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL);
         status == STATUS_OK && !buffer_id_is_null(id); id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        ByteSlice file_path = buffer_file_path(slot->buf);
        ByteSlice base = SLICE_LIT("[No Name]");
        if (file_path.len > 0) {
            base = file_path;
        }
        byte_buffer_clear(label_buf);
        status = byte_buffer_append(label_buf, base);
        if (status == STATUS_OK && ws_buffer_dirty(workspace, id)) {
            status = byte_buffer_append(label_buf, SLICE_LIT(" [+]"));
        }
        if (status != STATUS_OK) {
            break;
        }
        u64 label_len = byte_buffer_length(label_buf);
        u64 strings_len = byte_buffer_length(strings);
        if (label_len > UINT32_MAX || strings_len > static_cast(u64, UINT32_MAX) - label_len) {
            status = STATUS_ERR_OVERFLOW;
            break;
        }
        u32 off = narrow_u32(strings_len);
        status = byte_buffer_append(strings, byte_buffer_slice(label_buf));
        if (status != STATUS_OK) {
            break;
        }
        PickerItem item = {
            .label_off = off,
            .label_len = narrow_u32(label_len),
            .path_off = 0,
            .path_len = 0,
            .buffer_id = id.raw,
        };
        status = append_raw(items, &item, static_cast(u64, sizeof(item)));
    }
    byte_buffer_destroy(label_buf);

    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_BUFFERS, &strings, &items);
    }
    byte_buffer_destroy(items);
    byte_buffer_destroy(strings);
    return status;
}

/**
 * format one LSP diagnostic into a single-line picker label with line number and severity.
 *
 * @param buffer source text buffer owning the diagnostic offset, must not be null.
 * @param set diagnostic collection owning message strings, must not be null.
 * @param diag diagnostic record to format, must not be null.
 * @param out destination byte buffer overwritten with the formatted label, must not be null.
 * @return success on completion, or a buffer lookup or allocation error.
 */
static ExecStatus diag_label(
    const Buffer* buffer,
    const LspDiagSet* set,
    const LspDiag* diag,
    ByteBuffer* out
) {
    u64 line = 0;
    u64 line_start = 0;
    TRY(
        buffer_line_at(buffer, min_u64(diag->start, buffer_total_bytes(buffer)), &line, &line_start)
    );
    u8 digits[20];
    u32 count = 0;
    u64 value = line + 1U;
    do {
        digits[count] = narrow_u8('0' + value % 10U);
        count += 1U;
        value /= 10U;
    } while (value > 0);
    byte_buffer_clear(out);
    while (count > 0) {
        count -= 1U;
        TRY(byte_buffer_append(out, slice_from_parts(&digits[count], 1U)));
    }
    ByteSlice name = lsp_severity_name(diag->severity);
    ByteSlice text = lsp_diag_message(set, diag);
    u64 eol = text.len;
    static_cast(void, slice_find_byte(text, '\n', &eol));
    TRY(byte_buffer_append(out, SLICE_LIT(" ")));
    TRY(byte_buffer_append(out, name));
    TRY(byte_buffer_append(out, SLICE_LIT(": ")));
    return byte_buffer_append(out, slice_take(text, eol));
}

/**
 * open a picker listing the focused buffer's diagnostics; accepting moves the cursor there.
 *
 * @param workspace active workspace owning the focused view and diagnostics, must not be null.
 * @return success on completion, overflow on string limits, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_open_diagnostics(Workspace* workspace) {
    assert(workspace != nullptr);
    BufferId id = ws_focused_view_const(workspace)->buffer;
    const BufferSlot* slot = ws_buffer_const(workspace, id);
    const LspDiagSet* set = lsp_doc_diags(slot->lsp);
    if (lsp_diags_count(set) == 0) {
        ws_set_message(workspace, "no diagnostics");
        return STATUS_OK;
    }
    ByteBuffer* strings = nullptr;
    ByteBuffer* items = nullptr;
    ByteBuffer* label_buf = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &strings);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &items);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &label_buf);
    }
    const LspDiag* all = lsp_diags_items(set);
    for (u64 index = 0; status == STATUS_OK && index < lsp_diags_count(set); index += 1U) {
        status = diag_label(slot->buf, set, &all[index], label_buf);
        if (status != STATUS_OK) {
            break;
        }
        u64 label_len = byte_buffer_length(label_buf);
        u64 strings_len = byte_buffer_length(strings);
        if (label_len > UINT32_MAX || strings_len > static_cast(u64, UINT32_MAX) - label_len) {
            status = STATUS_ERR_OVERFLOW;
            break;
        }
        PickerItem item = {
            .label_off = narrow_u32(strings_len),
            .label_len = narrow_u32(label_len),
            .path_off = 0,
            .path_len = 0,
            .buffer_id = id.raw,
            .pos = all[index].start,
        };
        status = byte_buffer_append(strings, byte_buffer_slice(label_buf));
        if (status == STATUS_OK) {
            status = append_raw(items, &item, static_cast(u64, sizeof(item)));
        }
    }
    byte_buffer_destroy(label_buf);
    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_DIAGNOSTICS, &strings, &items);
    }
    byte_buffer_destroy(items);
    byte_buffer_destroy(strings);
    return status;
}

/**
 * format a grammar catalog entry into padded name, status, and extension columns.
 *
 * @param out destination byte buffer overwritten with the formatted label, must not be null.
 * @param spec grammar catalog specification, must not be null.
 * @param status_text nul-terminated status word ("loaded", "installed", or "available").
 * @return success on completion, or an allocation error.
 */
static ExecStatus format_grammar_label(
    ByteBuffer* out,
    const GrammarSpec* spec,
    const char* status_text
) {
    byte_buffer_clear(out);
    ByteSlice name = slice_from_cstr(spec->name);
    TRY(byte_buffer_append(out, name));
    for (u64 col = name.len; col < 12U; col += 1U) {
        TRY(byte_buffer_append(out, SLICE_LIT(" ")));
    }
    ByteSlice st_slice = slice_from_cstr(status_text);
    TRY(byte_buffer_append(out, st_slice));
    for (u64 col = st_slice.len; col < 11U; col += 1U) {
        TRY(byte_buffer_append(out, SLICE_LIT(" ")));
    }
    for (u32 index = 0; index < spec->ext_count; index += 1U) {
        if (index > 0) {
            TRY(byte_buffer_append(out, SLICE_LIT(", ")));
        }
        TRY(byte_buffer_append(out, SLICE_LIT(".")));
        TRY(byte_buffer_append(out, slice_from_cstr(spec->exts[index])));
    }
    return STATUS_OK;
}

/**
 * determine whether a catalogued grammar is loaded, installed on disk, or available.
 *
 * @param workspace active workspace owning the grammar registry, must not be null.
 * @param scratch temporary arena used when probing the library path, must not be null.
 * @param scan grammar scan context holding config dir and path buffer, must not be null.
 * @param name grammar name slice from the catalog.
 * @param out_status output receiving the static status string, must not be null.
 * @return success on completion, or an OOM or allocation error.
 */
static ExecStatus grammar_status_label(
    Workspace* workspace,
    Arena* scratch,
    GrammarScanCtx* scan,
    ByteSlice name,
    const char** out_status
) {
    *out_status = "available";
    GrammarId grammar_id = grammar_find(workspace->grammars, name);
    bool have_grammar = !grammar_id_is_null(grammar_id);
    if (have_grammar && grammar_lang_is_loaded(workspace->grammars, grammar_id)) {
        *out_status = "loaded";
        return STATUS_OK;
    }
    if (!scan->have_cfg) {
        return STATUS_OK;
    }
    byte_buffer_clear(scan->so_path);
    ByteSlice cfg_dir = byte_buffer_slice(scan->cfg_dir);
    TRY(byte_buffer_append(scan->so_path, cfg_dir));
    if (cfg_dir.len > 0 && cfg_dir.ptr[cfg_dir.len - 1U] != '/') {
        TRY(byte_buffer_append(scan->so_path, SLICE_LIT("/")));
    }
    TRY(byte_buffer_append(scan->so_path, SLICE_LIT("grammars/")));
    TRY(byte_buffer_append(scan->so_path, name));
    TRY(byte_buffer_append(scan->so_path, SLICE_LIT(".so")));
    ArenaMark mark = arena_mark(scratch);
    FileStat file_stat = { 0 };
    ExecStatus stat_status = fs_stat_path(scratch, byte_buffer_slice(scan->so_path), &file_stat);
    arena_rewind(scratch, mark);
    if (stat_status == STATUS_ERR_OOM) {
        return STATUS_ERR_OOM;
    }
    if (stat_status == STATUS_OK && file_stat.is_reg) {
        *out_status = "installed";
    }
    return STATUS_OK;
}

/**
 * open a picker listing all catalogued tree-sitter grammars and their load status.
 *
 * @param workspace active workspace owning the grammar registry, must not be null.
 * @param scratch temporary arena used when checking installed libraries, must not be null.
 * @return success on completion, or a filesystem, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus picker_open_grammars(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    GrammarScanCtx ctx = { 0 };
    ByteBuffer* strings = nullptr;
    ByteBuffer* items = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &ctx.cfg_dir);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &ctx.so_path);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &ctx.label_buf);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &strings);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &items);
    }

    if (status == STATUS_OK) {
        ExecStatus cfg_status = fs_config_dir(ctx.cfg_dir);
        ctx.have_cfg = cfg_status == STATUS_OK;
        if (cfg_status != STATUS_ERR_NOT_FOUND) {
            status = cfg_status;
        }
    }

    u32 count = grammar_catalog_count();
    for (u32 index = 0; status == STATUS_OK && index < count; index += 1U) {
        const GrammarSpec* spec = grammar_catalog_at(index);
        ByteSlice name = slice_from_cstr(spec->name);
        const char* status_text = "available";
        status = grammar_status_label(workspace, scratch, &ctx, name, &status_text);
        if (status == STATUS_OK) {
            status = format_grammar_label(ctx.label_buf, spec, status_text);
        }
        if (status == STATUS_OK) {
            status = picker_list_push(
                strings, items, byte_buffer_slice(ctx.label_buf), name, 0U, static_cast(u64, index)
            );
        }
    }

    byte_buffer_destroy(ctx.label_buf);
    byte_buffer_destroy(ctx.so_path);
    byte_buffer_destroy(ctx.cfg_dir);

    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_GRAMMARS, &strings, &items);
    }
    byte_buffer_destroy(items);
    byte_buffer_destroy(strings);
    return status;
}

/**
 * append one item to caller-owned picker buffers, copying label and path bytes into strings.
 *
 * @param strings destination byte buffer for concatenated label and path bytes, must not be null.
 * @param items destination array buffer for PickerItem entries, must not be null.
 * @param spec item label, path, buffer identifier, and payload position, must not be null.
 * @return success on completion, overflow if offsets exceed u32, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_push_spec(
    ByteBuffer* strings,
    ByteBuffer* items,
    const PickerItemSpec* spec
) {
    assert(strings != nullptr);
    assert(items != nullptr);
    assert(spec != nullptr);
    if (spec->label.len > UINT32_MAX || spec->path.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 strings_len = byte_buffer_length(strings);
    if (strings_len > static_cast(u64, UINT32_MAX) - spec->label.len) {
        return STATUS_ERR_OVERFLOW;
    }
    if (strings_len + spec->label.len > static_cast(u64, UINT32_MAX) - spec->path.len) {
        return STATUS_ERR_OVERFLOW;
    }
    PickerItem item = {
        .label_off = narrow_u32(strings_len),
        .label_len = narrow_u32(spec->label.len),
        .path_off = narrow_u32(strings_len + spec->label.len),
        .path_len = narrow_u32(spec->path.len),
        .buffer_id = spec->buffer_id,
        .pos = spec->position,
    };
    TRY(byte_buffer_append(strings, spec->label));
    TRY(byte_buffer_append(strings, spec->path));
    return append_raw(items, &item, static_cast(u64, sizeof(item)));
}

/**
 * open a picker over caller-built buffers and transfer ownership of both buffers to workspace.
 *
 * @param workspace active workspace to switch into picker mode, must not be null.
 * @param kind picker behavior variant controlling accept handling.
 * @param strings byte buffer holding label and path bytes, cleared to null on transfer, must not be
 * null.
 * @param items byte buffer holding PickerItem records, cleared to null on transfer, must not be
 * null.
 * @return success on completion, or an allocation error during initial filtering.
 */
[[nodiscard]] ExecStatus picker_open_list(
    Workspace* workspace,
    PickerKind kind,
    ByteBuffer** strings,
    ByteBuffer** items
) {
    assert(workspace != nullptr);
    assert(strings != nullptr);
    assert(items != nullptr);
    picker_reset_contents(&workspace->picker);
    byte_buffer_destroy(workspace->picker.strings);
    byte_buffer_destroy(workspace->picker.items);
    workspace->picker.strings = *strings;
    workspace->picker.items = *items;
    *strings = nullptr;
    *items = nullptr;
    workspace->picker.kind = kind;
    workspace->mode = MODE_PICKER;
    ExecStatus status = picker_refilter(&workspace->picker);
    if (status != STATUS_OK) {
        picker_close(workspace);
    }
    return status;
}

/**
 * insert bytes at the picker query cursor, advance cursor, and refilter matches.
 *
 * @param picker picker state whose query is edited, must not be null.
 * @param bytes UTF-8 bytes to insert at the cursor.
 * @return success on completion, or an allocation error.
 */
static ExecStatus query_insert(PickerState* picker, ByteSlice bytes) {
    TRY(ensure_buf(&picker->query, picker->allocator));
    u64 old_len = byte_buffer_length(picker->query);
    u32 cur = picker->cursor;
    TRY(byte_buffer_resize(picker->query, old_len + bytes.len));
    u8* data = byte_buffer_mutable_data(picker->query);
    if (cur < old_len) {
        core_memmove(data + cur + bytes.len, data + cur, old_len - cur);
    }
    if (bytes.len > 0) {
        core_memcpy(data + cur, bytes.ptr, bytes.len);
    }
    picker->cursor = narrow_u32(static_cast(u64, cur) + bytes.len);
    return picker_refilter(picker);
}

/**
 * delete query bytes in the half-open span [start, end), place cursor at start, and refilter.
 *
 * @param picker picker state whose query is edited, must not be null.
 * @param start inclusive starting byte offset.
 * @param end exclusive ending byte offset, must be at least start and within query length.
 * @return success on completion, or an allocation error.
 */
static ExecStatus query_erase_span(PickerState* picker, u32 start, u32 end) {
    assert(start <= end);
    u64 len = byte_buffer_length(picker->query);
    assert(end <= len);
    if (start < end) {
        u8* data = byte_buffer_mutable_data(picker->query);
        if (end < len) {
            core_memmove(data + start, data + end, len - end);
        }
        TRY(byte_buffer_resize(picker->query, len - static_cast(u64, end - start)));
    }
    picker->cursor = start;
    return picker_refilter(picker);
}

/**
 * delete the whitespace and word immediately preceding cursor in the picker query.
 *
 * @param picker picker state whose query is edited, must not be null.
 * @param text current query byte slice.
 * @param cursor current cursor byte offset within text.
 * @return success on completion, or an allocation error.
 */
static ExecStatus query_erase_prev_word(PickerState* picker, ByteSlice text, u32 cursor) {
    u32 start = cursor;
    while (start > 0 && is_space_byte(text.ptr[start - 1U])) {
        start -= 1U;
    }
    while (start > 0 && !is_space_byte(text.ptr[start - 1U])) {
        start -= 1U;
    }
    if (start < cursor) {
        return query_erase_span(picker, start, cursor);
    }
    return STATUS_OK;
}

/**
 * clamp selected index and adjust scroll_top so the selected match stays visible.
 *
 * @param workspace active workspace owning the picker and terminal size, must not be null.
 */
static void sync_scroll(Workspace* workspace) {
    PickerState* picker = &workspace->picker;
    u32 count = picker_match_count(picker);
    if (count == 0U) {
        picker->selected = 0U;
        picker->scroll_top = 0U;
        return;
    }
    if (picker->selected >= count) {
        picker->selected = count - 1U;
    }
    u32 rows = max_u32(picker_visible_rows(workspace->rows, workspace->cols), 1U);
    if (picker->selected < picker->scroll_top) {
        picker->scroll_top = picker->selected;
    } else if (picker->selected >= picker->scroll_top + rows) {
        picker->scroll_top = picker->selected - rows + 1U;
    }
}

/**
 * move the picker selection up or down by step matches, clamping at list bounds.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param down true to move toward higher indices, false to move toward zero.
 * @param step number of matches to advance.
 */
static void move_selection(Workspace* workspace, bool down, u32 step) {
    PickerState* picker = &workspace->picker;
    u32 count = picker_match_count(picker);
    if (count == 0U) {
        picker->selected = 0U;
        picker->scroll_top = 0U;
        return;
    }
    if (down) {
        picker->selected += min_u32(step, count - 1U - picker->selected);
    } else if (picker->selected > step) {
        picker->selected -= step;
    } else {
        picker->selected = 0U;
    }
    sync_scroll(workspace);
}

/**
 * accept a diagnostic picker item by optionally splitting its buffer and jumping to pos.
 *
 * @param workspace active workspace, must not be null.
 * @param item selected diagnostic item, must not be null.
 * @param open_split true to open the buffer in a split window.
 * @param kind split orientation used when open_split is true.
 * @return success on completion, or a split or jump error.
 */
static ExecStatus accept_diagnostic(
    Workspace* workspace,
    const PickerItem* item,
    bool open_split,
    SplitKind kind
) {
    BufferId buffer_id = { .raw = item->buffer_id };
    u64 position = item->pos;
    picker_close(workspace);
    if (open_split) {
        TRY(ws_split(workspace, workspace->focus, kind, buffer_id, nullptr));
    }
    return lcmd_jump_to(workspace, position);
}

/**
 * accept a grammar picker item by reporting already-loaded grammars or installing missing ones.
 *
 * @param workspace active workspace owning the grammar registry, must not be null.
 * @param frame per-frame arena passed to the grammar installer, must not be null.
 * @param item selected grammar item whose pos indexes the catalog, must not be null.
 * @return success on completion or non-fatal install error, or STATUS_ERR_OOM.
 */
static ExecStatus accept_grammar(Workspace* workspace, Arena* frame, const PickerItem* item) {
    assert(item->pos < grammar_catalog_count());
    ByteSlice name = slice_from_cstr(grammar_catalog_at(narrow_u32(item->pos))->name);
    picker_close(workspace);
    GrammarId grammar_id = grammar_find(workspace->grammars, name);
    bool have_grammar = !grammar_id_is_null(grammar_id);
    if (have_grammar && grammar_lang_is_loaded(workspace->grammars, grammar_id)) {
        MsgBuf msg = { 0 };
        msgbuf_append(&msg, name);
        msgbuf_append(&msg, SLICE_LIT(": grammar already loaded"));
        msgbuf_publish(workspace, &msg);
        return STATUS_OK;
    }
    ExecStatus status = ginst_command(workspace, frame, &name, 1U);
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    return STATUS_OK;
}

/**
 * accept a location picker item by opening its path (optionally split) and jumping to pos.
 *
 * @param workspace active workspace, must not be null.
 * @param frame per-frame arena for copying the item path, must not be null.
 * @param item selected location item, must not be null.
 * @param open_split true to open the target file in a split window.
 * @param kind split orientation used when open_split is true.
 * @return success on completion or non-fatal open failure, or an OOM or jump error.
 */
static ExecStatus accept_location(
    Workspace* workspace,
    Arena* frame,
    const PickerItem* item,
    bool open_split,
    SplitKind kind
) {
    ByteSlice path = picker_item_path(&workspace->picker, item);
    u64 position = item->pos;
    ArenaMark mark = arena_mark(frame);
    ByteSlice loc_path = slice_empty();
    ExecStatus status = arena_copy_slice(frame, path, &loc_path);
    picker_close(workspace);
    if (status == STATUS_OK && loc_path.len > 0) {
        if (!open_split) {
            status = lcmd_jump_path(workspace, frame, loc_path, position);
        } else {
            BufferId buffer_id = BUFFER_NULL;
            status = ws_open_file(workspace, frame, loc_path, &buffer_id);
            if (status != STATUS_OK) {
                if (status != STATUS_ERR_OOM) {
                    ws_set_message(workspace, "open failed");
                    status = STATUS_OK;
                }
            } else {
                status = ws_split(workspace, workspace->focus, kind, buffer_id, nullptr);
                if (status == STATUS_OK) {
                    status = lcmd_jump_to(workspace, position);
                }
            }
        }
    }
    arena_rewind(frame, mark);
    return status;
}

/**
 * accept a file picker item by opening its path in the current view or a new split.
 *
 * @param workspace active workspace, must not be null.
 * @param frame per-frame arena for copying the item path, must not be null.
 * @param item selected file item, must not be null.
 * @param open_split true to display the opened buffer in a split window.
 * @param kind split orientation used when open_split is true.
 * @return success on completion or non-fatal open failure, or an OOM or split error.
 */
static ExecStatus accept_file(
    Workspace* workspace,
    Arena* frame,
    const PickerItem* item,
    bool open_split,
    SplitKind kind
) {
    ByteSlice path = picker_item_path(&workspace->picker, item);
    ArenaMark mark = arena_mark(frame);
    ByteSlice path_copy = slice_empty();
    ExecStatus status = arena_copy_slice(frame, path, &path_copy);
    if (status != STATUS_OK) {
        arena_rewind(frame, mark);
        return status;
    }
    picker_close(workspace);
    BufferId buffer_id = BUFFER_NULL;
    status = ws_open_file(workspace, frame, path_copy, &buffer_id);
    arena_rewind(frame, mark);
    if (status != STATUS_OK) {
        if (status == STATUS_ERR_OOM) {
            return status;
        }
        if (status == STATUS_ERR_INVALID) {
            ws_set_message(workspace, "not a regular file");
        } else {
            ws_set_message(workspace, "open failed");
        }
        return STATUS_OK;
    }
    if (open_split) {
        return ws_split(workspace, workspace->focus, kind, buffer_id, nullptr);
    }
    return ws_show_opened(workspace, workspace->focus, buffer_id);
}

/**
 * dispatch the currently selected picker item according to the active picker kind.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param frame per-frame arena passed to accept handlers, must not be null.
 * @param open_split true to open file, buffer, diagnostic, or location targets in a split.
 * @param kind split orientation used when open_split is true.
 * @return success on completion, or an error from the dispatched action.
 */
static ExecStatus accept_selection(
    Workspace* workspace,
    Arena* frame,
    bool open_split,
    SplitKind kind
) {
    PickerState* picker = &workspace->picker;
    u32 count = picker_match_count(picker);
    if (count == 0U) {
        picker_close(workspace);
        return STATUS_OK;
    }
    u32 idx = min_u32(picker->selected, count - 1U);
    const PickerMatch* match = picker_match_at(picker, idx);
    const PickerItem* item = picker_item_at(picker, match->item_idx);

    switch (picker->kind) {
    case PICKER_BUFFERS: {
        BufferId buffer_id = { .raw = item->buffer_id };
        picker_close(workspace);
        if (open_split) {
            return ws_split(workspace, workspace->focus, kind, buffer_id, nullptr);
        }
        return ws_bind_buffer(workspace, workspace->focus, buffer_id);
    }
    case PICKER_DIAGNOSTICS:
        return accept_diagnostic(workspace, item, open_split, kind);
    case PICKER_ACTIONS: {
        u64 index = item->pos;
        picker_close(workspace);
        return lfeat_action_accept(workspace->lsp, index);
    }
    case PICKER_KEYHELP: {
        KeyHelpAction act = keyhelp_item_action(picker, item);
        picker_close(workspace);
        return keyhelp_run(workspace, frame, &act);
    }
    case PICKER_GRAMMARS:
        return accept_grammar(workspace, frame, item);
    case PICKER_LOCATIONS:
        return accept_location(workspace, frame, item, open_split, kind);
    case PICKER_FILES:
        return accept_file(workspace, frame, item, open_split, kind);
    }
    return STATUS_OK;
}

/**
 * select the match at index, and accept it like enter when accept is true.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param frame per-frame arena passed to accept handling, must not be null.
 * @param index zero-based index into the current filtered match list.
 * @param accept true to accept the clicked match immediately after selecting it.
 * @return success on completion, or an error from accept handling.
 */
[[nodiscard]] ExecStatus picker_click(Workspace* workspace, Arena* frame, u32 index, bool accept) {
    assert(workspace != nullptr);
    PickerState* picker = &workspace->picker;
    if (index >= picker_match_count(picker)) {
        return STATUS_OK;
    }
    picker->selected = index;
    sync_scroll(workspace);
    if (accept) {
        return accept_selection(workspace, frame, false, SPLIT_VERTICAL);
    }
    return STATUS_OK;
}

/**
 * shift the picker selection by one match in response to a scroll wheel event.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param down true to advance toward later matches, false to move earlier.
 */
void picker_wheel(Workspace* workspace, bool down) {
    assert(workspace != nullptr);
    move_selection(workspace, down, 1U);
}

/**
 * filter printable UTF-8 codepoints from a paste chunk and insert them into the picker query.
 *
 * @param picker picker state whose query receives pasted text, must not be null.
 * @param frame per-frame arena for temporary filtered bytes, must not be null.
 * @param data raw pasted byte slice.
 * @return success on completion, or an allocation error.
 */
static ExecStatus handle_paste_chunk(PickerState* picker, Arena* frame, ByteSlice data) {
    ArenaMark mark = arena_mark(frame);
    void* raw = nullptr;
    u64 alloc_len = max_u64(data.len, 1U);
    ExecStatus status = arena_alloc(frame, alloc_len, 1, &raw);
    if (status != STATUS_OK) {
        arena_rewind(frame, mark);
        return status;
    }
    u8* dst = static_cast(u8*, raw);
    u64 out_len = 0;
    u64 position = 0;
    while (position < data.len) {
        TextToken token = { 0 };
        if (!utf8_decode_next(data, position, &token)) {
            break;
        }
        position += token.byte_len;
        if (!token.is_raw_byte && is_scalar_printable(token.codepoint)) {
            core_memcpy(dst + out_len, data.ptr + position - token.byte_len, token.byte_len);
            out_len += token.byte_len;
        }
    }
    if (out_len > 0) {
        status = query_insert(picker, slice_from_parts(dst, out_len));
    }
    arena_rewind(frame, mark);
    return status;
}

/**
 * return true when chord matches Ctrl combined with the given ASCII codepoint.
 *
 * @param chord key chord to test.
 * @param codepoint expected lowercase ASCII key codepoint.
 * @return true for an exact Ctrl-codepoint chord.
 */
static bool is_ctrl_key(KeyChord chord, u32 codepoint) {
    if (chord.code != KEY_CODEPOINT) {
        return false;
    }
    if (chord.mods != KEY_MOD_CTRL) {
        return false;
    }
    return chord.codepoint == codepoint;
}

/**
 * return true when chord cancels and closes the picker.
 *
 * @param chord key chord to test.
 * @return true for Escape or Ctrl-c.
 */
static bool is_cancel_chord(KeyChord chord) {
    if (chord.code == KEY_ESC) {
        return true;
    }
    return is_ctrl_key(chord, 'c');
}

/**
 * return true when chord moves the picker selection downward by one row.
 *
 * @param chord key chord to test.
 * @return true for Down, Ctrl-n, or Ctrl-j.
 */
static bool is_down_chord(KeyChord chord) {
    if (chord.code == KEY_DOWN) {
        return true;
    }
    if (is_ctrl_key(chord, 'n')) {
        return true;
    }
    return is_ctrl_key(chord, 'j');
}

/**
 * return true when chord moves the picker selection upward by one row.
 *
 * @param chord key chord to test.
 * @return true for Up, Ctrl-p, or Ctrl-k.
 */
static bool is_up_chord(KeyChord chord) {
    if (chord.code == KEY_UP) {
        return true;
    }
    if (is_ctrl_key(chord, 'p')) {
        return true;
    }
    return is_ctrl_key(chord, 'k');
}

/**
 * return true when chord deletes the grapheme preceding the query cursor.
 *
 * @param chord key chord to test.
 * @return true for Backspace or Ctrl-h.
 */
static bool is_backspace_chord(KeyChord chord) {
    if (chord.code == KEY_BACKSPACE) {
        return true;
    }
    return is_ctrl_key(chord, 'h');
}

/**
 * return true when chord moves the query cursor to the beginning of the query.
 *
 * @param chord key chord to test.
 * @return true for Home or Ctrl-a.
 */
static bool is_home_chord(KeyChord chord) {
    if (chord.code == KEY_HOME) {
        return true;
    }
    return is_ctrl_key(chord, 'a');
}

/**
 * return true when chord moves the query cursor to the end of the query.
 *
 * @param chord key chord to test.
 * @return true for End or Ctrl-e.
 */
static bool is_end_chord(KeyChord chord) {
    if (chord.code == KEY_END) {
        return true;
    }
    return is_ctrl_key(chord, 'e');
}

/**
 * handle picker dismissal, acceptance, and list navigation key chords.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param frame per-frame arena passed to accept handling, must not be null.
 * @param chord decoded key chord to inspect.
 * @param out_handled output flag set true when chord was consumed, must not be null.
 * @return success on completion, or an error from accept handling.
 */
static ExecStatus handle_nav_key(
    Workspace* workspace,
    Arena* frame,
    KeyChord chord,
    bool* out_handled
) {
    *out_handled = true;
    if (is_cancel_chord(chord)) {
        picker_close(workspace);
        return STATUS_OK;
    }
    if (chord.code == KEY_ENTER) {
        return accept_selection(workspace, frame, false, SPLIT_VERTICAL);
    }
    if (is_ctrl_key(chord, 'v')) {
        return accept_selection(workspace, frame, true, SPLIT_VERTICAL);
    }
    if (is_ctrl_key(chord, 's')) {
        return accept_selection(workspace, frame, true, SPLIT_HORIZONTAL);
    }
    if (is_down_chord(chord)) {
        move_selection(workspace, true, 1U);
        return STATUS_OK;
    }
    if (is_up_chord(chord)) {
        move_selection(workspace, false, 1U);
        return STATUS_OK;
    }
    if (chord.code == KEY_PAGE_DOWN) {
        u32 page = max_u32(picker_visible_rows(workspace->rows, workspace->cols), 1U);
        move_selection(workspace, true, page);
        return STATUS_OK;
    }
    if (chord.code == KEY_PAGE_UP) {
        u32 page = max_u32(picker_visible_rows(workspace->rows, workspace->cols), 1U);
        move_selection(workspace, false, page);
        return STATUS_OK;
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * handle query cursor motion, deletion, and printable character entry chords.
 *
 * @param picker picker state whose query is edited, must not be null.
 * @param chord decoded key chord to inspect.
 * @return success on completion, or an allocation error during refiltering.
 */
static ExecStatus handle_edit_key(PickerState* picker, KeyChord chord) {
    ByteSlice text = byte_buffer_slice(picker->query);
    u32 cur = picker->cursor;

    if (is_backspace_chord(chord)) {
        if (cur > 0) {
            u32 prev = narrow_u32(grapheme_prev_break(text, cur));
            return query_erase_span(picker, prev, cur);
        }
        return STATUS_OK;
    }
    if (chord.code == KEY_DELETE) {
        if (cur < text.len) {
            u32 next = narrow_u32(grapheme_next_break(text, cur));
            return query_erase_span(picker, cur, next);
        }
        return STATUS_OK;
    }
    if (chord.code == KEY_LEFT) {
        if (cur > 0) {
            picker->cursor = narrow_u32(grapheme_prev_break(text, cur));
        }
        return STATUS_OK;
    }
    if (chord.code == KEY_RIGHT) {
        if (cur < text.len) {
            picker->cursor = narrow_u32(grapheme_next_break(text, cur));
        }
        return STATUS_OK;
    }
    if (is_home_chord(chord)) {
        picker->cursor = 0U;
        return STATUS_OK;
    }
    if (is_end_chord(chord)) {
        picker->cursor = narrow_u32(text.len);
        return STATUS_OK;
    }
    if (is_ctrl_key(chord, 'u')) {
        if (cur > 0) {
            return query_erase_span(picker, 0, cur);
        }
        return STATUS_OK;
    }
    if (is_ctrl_key(chord, 'w')) {
        return query_erase_prev_word(picker, text, cur);
    }
    if (is_picker_text_key(&chord)) {
        u8 bytes[4];
        u8 len = utf8_encode(chord.codepoint, bytes);
        return query_insert(picker, slice_from_parts(bytes, len));
    }
    return STATUS_OK;
}

/**
 * process a key or paste input event while the workspace is in picker mode.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param frame per-frame arena for transient copies and paste filtering, must not be null.
 * @param event input event to handle, must not be null.
 * @return success on completion, or an allocation or action error.
 */
[[nodiscard]] ExecStatus picker_handle_key(
    Workspace* workspace,
    Arena* frame,
    const InputEvent* event
) {
    assert(workspace != nullptr);
    assert(frame != nullptr);
    assert(event != nullptr);
    if (event->kind == INPUT_EVENT_PASTE_CHUNK) {
        return handle_paste_chunk(&workspace->picker, frame, event->as.data.bytes);
    }
    if (event->kind != INPUT_EVENT_KEY) {
        return STATUS_OK;
    }

    KeyChord chord = keymap_chord_from_event(event);
    bool handled = false;
    TRY(handle_nav_key(workspace, frame, chord, &handled));
    if (handled) {
        return STATUS_OK;
    }
    return handle_edit_key(&workspace->picker, chord);
}
