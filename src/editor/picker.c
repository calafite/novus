/*
 * author: Walter Linhares
 * created: 2026-11-06
 * modified: 2026-12-27
 */
#include "editor/picker.h"

#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/grammar_install.h"
#include "editor/keyhelp.h"
#include "editor/keymap.h"
#include "editor/lsp_cmd.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"
#include "lsp/diag.h"
#include "lsp/feature.h"
#include "term/input.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "ui/gitignore.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t PICKER_MAX_DEPTH = 32;
constexpr uint32_t PICKER_MAX_FILES = 65536;
constexpr uint64_t PICKER_GITIGNORE_MAX = 1ULL << 20;
constexpr uint32_t PICKER_MAX_QUERY_CPS = 64;
constexpr uint32_t PICKER_MAX_LABEL_DP_CPS = 256;
constexpr uint32_t MAX_SCALAR = 0x10FFFFU;
constexpr int32_t PICKER_NEG_INF = -100000000;

constexpr int32_t SCORE_MATCH = 10;
constexpr int32_t BONUS_CONSECUTIVE = 20;
constexpr int32_t BONUS_BOUNDARY_PATH = 16;
constexpr int32_t BONUS_BOUNDARY_WORD = 12;
constexpr int32_t BONUS_CAMEL = 10;
constexpr int32_t BONUS_BASENAME = 8;
constexpr int32_t PENALTY_GAP_START = -3;
constexpr int32_t PENALTY_GAP_EXTEND = -1;
constexpr uint32_t LEAD_PENALTY_CAP = 8;

typedef struct {
    uint32_t rel_off;
    uint32_t rel_len;
    uint32_t depth;
} DirWorkItem;

static bool is_space_byte(uint8_t ch) {
    return ch == ' ' || ch == '\t';
}

static bool is_picker_text_key(const KeyChord* chord) {
    constexpr uint8_t BLOCKING_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    if (chord->code != KEY_CODEPOINT || (chord->mods & BLOCKING_MODS) != 0) {
        return false;
    }
    uint32_t cp = chord->codepoint;
    return cp >= 0x20U && !(cp >= 0x7FU && cp <= 0x9FU) && !(cp >= 0xD800U && cp <= 0xDFFFU)
           && cp <= MAX_SCALAR;
}

static bool is_scalar_printable(uint32_t cp) {
    return cp >= 0x20U && !(cp >= 0x7FU && cp <= 0x9FU) && !(cp >= 0xD800U && cp <= 0xDFFFU)
           && cp <= MAX_SCALAR;
}

static void picker_reset_contents(PickerState* p) {
    p->query.len = 0;
    p->cursor = 0;
    p->strings.len = 0;
    p->items.len = 0;
    p->matches.len = 0;
    p->selected = 0;
    p->scroll_top = 0;
}

void picker_init(PickerState* p) {
    assert(p != nullptr);
    *p = (PickerState){ 0 };
    heap_buf_init(&p->query);
    heap_buf_init(&p->strings);
    heap_buf_init(&p->items);
    heap_buf_init(&p->matches);
}

void picker_destroy(PickerState* p) {
    assert(p != nullptr);
    heap_buf_destroy(&p->matches);
    heap_buf_destroy(&p->items);
    heap_buf_destroy(&p->strings);
    heap_buf_destroy(&p->query);
    *p = (PickerState){ 0 };
}

void picker_close(Workspace* ws) {
    assert(ws != nullptr);
    picker_reset_contents(&ws->picker);
    ws->mode = MODE_NORMAL;
}

uint32_t picker_item_count(const PickerState* p) {
    assert(p != nullptr);
    return u32_from_u64(p->items.len / (uint64_t)sizeof(PickerItem));
}

uint32_t picker_match_count(const PickerState* p) {
    assert(p != nullptr);
    return u32_from_u64(p->matches.len / (uint64_t)sizeof(PickerMatch));
}

const PickerItem* picker_item_at(const PickerState* p, uint32_t index) {
    assert(p != nullptr);
    assert(index < picker_item_count(p));
    return &((const PickerItem*)p->items.data)[index];
}

const PickerMatch* picker_match_at(const PickerState* p, uint32_t index) {
    assert(p != nullptr);
    assert(index < picker_match_count(p));
    return &((const PickerMatch*)p->matches.data)[index];
}

ByteSlice picker_item_label(const PickerState* p, const PickerItem* item) {
    assert(p != nullptr);
    assert(item != nullptr);
    return slice_from_parts(p->strings.data + item->label_off, item->label_len);
}

ByteSlice picker_item_path(const PickerState* p, const PickerItem* item) {
    assert(p != nullptr);
    assert(item != nullptr);
    return slice_from_parts(p->strings.data + item->path_off, item->path_len);
}

uint32_t picker_visible_list_rows(uint16_t term_rows, uint16_t term_cols) {
    if (term_rows == 0U || term_cols == 0U) {
        return 0U;
    }
    if (term_rows < 5U || term_cols < 12U) {
        return (uint32_t)term_rows - 1U;
    }
    uint32_t box_h = max_u32(5U, min_u32(term_rows, ((uint32_t)term_rows * 4U) / 5U));
    return box_h - 4U;
}

static bool has_ascii_upper(ByteSlice query) {
    for (uint64_t i = 0; i < query.len; i += 1U) {
        if (query.ptr[i] >= 'A' && query.ptr[i] <= 'Z') {
            return true;
        }
    }
    return false;
}

static uint32_t decode_token_cp(TextToken tok) {
    return tok.is_raw_byte ? (0x10000000U | (uint32_t)tok.raw_byte) : tok.codepoint;
}

static bool cp_matches(uint32_t label_cp, uint32_t query_cp, bool case_sensitive) {
    if (case_sensitive) {
        return label_cp == query_cp;
    }
    uint32_t a = (label_cp >= 'A' && label_cp <= 'Z') ? label_cp + ('a' - 'A') : label_cp;
    uint32_t b = (query_cp >= 'A' && query_cp <= 'Z') ? query_cp + ('a' - 'A') : query_cp;
    return a == b;
}

static bool greedy_subseq_positions(
    ByteSlice label,
    ByteSlice query,
    bool case_sensitive,
    uint32_t* out_positions,
    uint32_t cap,
    uint32_t* out_written,
    int32_t* out_score
) {
    uint64_t q_off = 0;
    uint64_t l_off = 0;
    uint32_t written = 0;
    int32_t score = 0;
    uint32_t prev_cp = 0;
    bool has_prev_cp = false;
    bool prev_matched = false;
    uint64_t last_slash = UINT64_MAX;
    for (uint64_t i = label.len; i > 0; i -= 1U) {
        if (label.ptr[i - 1U] == '/') {
            last_slash = i - 1U;
            break;
        }
    }
    uint64_t base_off = last_slash == UINT64_MAX ? 0U : last_slash + 1U;

    TextToken q_tok = { 0 };
    bool have_q = utf8_decode_next(query, q_off, &q_tok);
    while (have_q && l_off < label.len) {
        TextToken l_tok = { 0 };
        if (!utf8_decode_next(label, l_off, &l_tok)) {
            break;
        }
        uint32_t l_cp = decode_token_cp(l_tok);
        uint32_t q_cp = decode_token_cp(q_tok);
        if (cp_matches(l_cp, q_cp, case_sensitive)) {
            if (out_positions != nullptr && written < cap) {
                out_positions[written] = u32_from_u64(l_off);
                written += 1U;
            }
            score += SCORE_MATCH;
            if (l_off >= base_off) {
                score += BONUS_BASENAME;
            }
            if (prev_matched) {
                score += BONUS_CONSECUTIVE;
            }
            if (!has_prev_cp || prev_cp == '/') {
                score += BONUS_BOUNDARY_PATH;
            } else if (prev_cp == '_' || prev_cp == '-' || prev_cp == '.' || prev_cp == ' ') {
                score += BONUS_BOUNDARY_WORD;
            } else if (l_cp >= 'A' && l_cp <= 'Z' && prev_cp >= 'a' && prev_cp <= 'z') {
                score += BONUS_CAMEL;
            }
            prev_matched = true;
            q_off += q_tok.byte_len;
            have_q = q_off < query.len && utf8_decode_next(query, q_off, &q_tok);
        } else {
            prev_matched = false;
        }
        prev_cp = l_cp;
        has_prev_cp = true;
        l_off += l_tok.byte_len;
    }
    if (have_q) {
        return false;
    }
    if (out_written != nullptr) {
        *out_written = written;
    }
    if (out_score != nullptr) {
        *out_score = score;
    }
    return true;
}

static int32_t position_bonus(const uint32_t* cps, uint32_t j, uint32_t basename_idx) {
    int32_t bonus = j >= basename_idx ? BONUS_BASENAME : 0;
    if (j == 0U || cps[j - 1U] == '/') {
        bonus += BONUS_BOUNDARY_PATH;
    } else if (cps[j - 1U] == '_' || cps[j - 1U] == '-' || cps[j - 1U] == '.'
               || cps[j - 1U] == ' ') {
        bonus += BONUS_BOUNDARY_WORD;
    } else if (cps[j] >= 'A' && cps[j] <= 'Z' && cps[j - 1U] >= 'a' && cps[j - 1U] <= 'z') {
        bonus += BONUS_CAMEL;
    }
    return bonus;
}

static bool fuzzy_match_dp(
    ByteSlice label,
    ByteSlice query,
    int32_t* out_score,
    uint32_t* out_positions,
    uint32_t cap,
    uint32_t* out_written
) {
    if (query.len == 0) {
        if (out_score != nullptr) {
            *out_score = 0;
        }
        if (out_written != nullptr) {
            *out_written = 0;
        }
        return true;
    }
    bool case_sensitive = has_ascii_upper(query);
    if (!greedy_subseq_positions(label, query, case_sensitive, nullptr, 0, nullptr, nullptr)) {
        return false;
    }

    uint32_t q_cps[PICKER_MAX_QUERY_CPS];
    uint32_t m = 0;
    uint64_t q_off = 0;
    while (q_off < query.len) {
        if (m >= PICKER_MAX_QUERY_CPS) {
            return greedy_subseq_positions(
                label, query, case_sensitive, out_positions, cap, out_written, out_score
            );
        }
        TextToken tok = { 0 };
        if (!utf8_decode_next(query, q_off, &tok)) {
            return false;
        }
        q_cps[m] = decode_token_cp(tok);
        m += 1U;
        q_off += tok.byte_len;
    }

    uint32_t l_cps[PICKER_MAX_LABEL_DP_CPS];
    uint32_t l_offs[PICKER_MAX_LABEL_DP_CPS];
    uint32_t n = 0;
    uint32_t basename_idx = 0;
    uint64_t l_off = 0;
    while (l_off < label.len) {
        if (n >= PICKER_MAX_LABEL_DP_CPS) {
            return greedy_subseq_positions(
                label, query, case_sensitive, out_positions, cap, out_written, out_score
            );
        }
        TextToken tok = { 0 };
        if (!utf8_decode_next(label, l_off, &tok)) {
            return false;
        }
        uint32_t cp = decode_token_cp(tok);
        l_cps[n] = cp;
        l_offs[n] = u32_from_u64(l_off);
        if (cp == '/') {
            basename_idx = n + 1U;
        }
        n += 1U;
        l_off += tok.byte_len;
    }
    if (m == 0 || m > n) {
        return false;
    }

    int32_t bonus[PICKER_MAX_LABEL_DP_CPS];
    int32_t prev_m[PICKER_MAX_LABEL_DP_CPS];
    int32_t cur_m[PICKER_MAX_LABEL_DP_CPS];
    uint8_t prev_k[PICKER_MAX_QUERY_CPS][PICKER_MAX_LABEL_DP_CPS];

    for (uint32_t j = 0; j < n; j += 1U) {
        bonus[j] = position_bonus(l_cps, j, basename_idx);
        if (cp_matches(l_cps[j], q_cps[0], case_sensitive)) {
            int32_t lead = -i32_from_u64(min_u32(j, LEAD_PENALTY_CAP));
            cur_m[j] = SCORE_MATCH + bonus[j] + lead;
        } else {
            cur_m[j] = PICKER_NEG_INF;
        }
        if (out_positions != nullptr) {
            prev_k[0][j] = 0U;
        }
    }

    for (uint32_t i = 1U; i < m; i += 1U) {
        core_memcpy(prev_m, cur_m, (uint64_t)n * (uint64_t)sizeof(int32_t));
        int32_t gap_best = PICKER_NEG_INF;
        uint8_t gap_k = 0U;
        for (uint32_t j = 0; j < n; j += 1U) {
            if (j >= 2U) {
                if (gap_best > PICKER_NEG_INF) {
                    gap_best += PENALTY_GAP_EXTEND;
                }
                if (prev_m[j - 2U] > PICKER_NEG_INF) {
                    int32_t cand = prev_m[j - 2U] + PENALTY_GAP_START + PENALTY_GAP_EXTEND;
                    if (cand > gap_best) {
                        gap_best = cand;
                        gap_k = u8_from_u32(j - 2U);
                    }
                }
            }
            if (!cp_matches(l_cps[j], q_cps[i], case_sensitive)) {
                cur_m[j] = PICKER_NEG_INF;
                if (out_positions != nullptr) {
                    prev_k[i][j] = 0U;
                }
                continue;
            }
            int32_t best_prev = PICKER_NEG_INF;
            uint8_t best_k = 0U;
            if (j >= 1U && prev_m[j - 1U] > PICKER_NEG_INF) {
                best_prev = prev_m[j - 1U] + BONUS_CONSECUTIVE;
                best_k = u8_from_u32(j - 1U);
            }
            if (gap_best > best_prev) {
                best_prev = gap_best;
                best_k = gap_k;
            }
            if (best_prev <= PICKER_NEG_INF) {
                cur_m[j] = PICKER_NEG_INF;
                if (out_positions != nullptr) {
                    prev_k[i][j] = 0U;
                }
            } else {
                cur_m[j] = best_prev + SCORE_MATCH + bonus[j];
                if (out_positions != nullptr) {
                    prev_k[i][j] = best_k;
                }
            }
        }
    }

    int32_t best_score = PICKER_NEG_INF;
    uint32_t best_j = 0U;
    for (uint32_t j = 0; j < n; j += 1U) {
        if (cur_m[j] > best_score) {
            best_score = cur_m[j];
            best_j = j;
        }
    }
    if (best_score <= PICKER_NEG_INF) {
        return false;
    }
    if (out_score != nullptr) {
        *out_score = best_score;
    }
    if (out_positions != nullptr && out_written != nullptr) {
        uint32_t path_idx[PICKER_MAX_QUERY_CPS];
        uint32_t cur_j = best_j;
        for (uint32_t i = m; i > 0; i -= 1U) {
            path_idx[i - 1U] = cur_j;
            if (i > 1U) {
                cur_j = prev_k[i - 1U][cur_j];
            }
        }
        uint32_t written = min_u32(m, cap);
        for (uint32_t i = 0; i < written; i += 1U) {
            out_positions[i] = l_offs[path_idx[i]];
        }
        *out_written = written;
    }
    return true;
}

uint32_t picker_match_positions(
    ByteSlice label,
    ByteSlice query,
    uint32_t* out_positions,
    uint32_t cap
) {
    assert(out_positions != nullptr || cap == 0U);
    if (query.len == 0 || cap == 0U) {
        return 0U;
    }
    uint32_t written = 0U;
    if (!fuzzy_match_dp(label, query, nullptr, out_positions, cap, &written)) {
        return 0U;
    }
    return written;
}

bool picker_fuzzy_score(ByteSlice label, ByteSlice query, int32_t* out_score) {
    return fuzzy_match_dp(label, query, out_score, nullptr, 0, nullptr);
}

static int32_t cmp_match(const PickerItem* items, PickerMatch a, PickerMatch b) {
    if (a.score != b.score) {
        return a.score > b.score ? -1 : 1;
    }
    uint32_t len_a = items[a.item_idx].label_len;
    uint32_t len_b = items[b.item_idx].label_len;
    if (len_a != len_b) {
        return len_a < len_b ? -1 : 1;
    }
    if (a.item_idx != b.item_idx) {
        return a.item_idx < b.item_idx ? -1 : 1;
    }
    return 0;
}

static void sift_down_match(
    const PickerItem* items,
    PickerMatch* matches,
    uint32_t start,
    uint32_t end
) {
    uint32_t root = start;
    while (root * 2U + 1U < end) {
        uint32_t child = root * 2U + 1U;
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

static void sort_matches(const PickerItem* items, PickerMatch* matches, uint32_t count) {
    if (count < 2U) {
        return;
    }
    for (uint32_t start = count / 2U; start > 0; start -= 1U) {
        sift_down_match(items, matches, start - 1U, count);
    }
    for (uint32_t end = count; end > 1U; end -= 1U) {
        PickerMatch tmp = matches[0];
        matches[0] = matches[end - 1U];
        matches[end - 1U] = tmp;
        sift_down_match(items, matches, 0, end - 1U);
    }
}

static ExecStatus picker_refilter(PickerState* p) {
    p->matches.len = 0;
    p->selected = 0;
    p->scroll_top = 0;
    uint32_t count = picker_item_count(p);
    ByteSlice query = slice_from_parts(p->query.data, p->query.len);
    const PickerItem* items = (const PickerItem*)p->items.data;
    for (uint32_t i = 0; i < count; i += 1U) {
        ByteSlice label = picker_item_label(p, &items[i]);
        int32_t score = 0;
        if (query.len == 0) {
            PickerMatch rec = { .item_idx = i, .score = 0 };
            ExecStatus st = heap_buf_append(&p->matches, &rec, (uint64_t)sizeof(rec));
            if (st != STATUS_OK) {
                return st;
            }
        } else if (fuzzy_match_dp(label, query, &score, nullptr, 0, nullptr)) {
            PickerMatch rec = { .item_idx = i, .score = score };
            ExecStatus st = heap_buf_append(&p->matches, &rec, (uint64_t)sizeof(rec));
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    if (query.len > 0) {
        uint32_t mcount = picker_match_count(p);
        sort_matches(items, (PickerMatch*)p->matches.data, mcount);
    }
    return STATUS_OK;
}

static ExecStatus join_path_parts(HeapBuf* out, ByteSlice base, ByteSlice rel) {
    out->len = 0;
    if (base.len > 0) {
        ExecStatus st = heap_buf_append(out, base.ptr, base.len);
        if (st != STATUS_OK) {
            return st;
        }
        if (rel.len > 0 && base.ptr[base.len - 1U] != '/') {
            uint8_t slash = '/';
            st = heap_buf_append(out, &slash, 1U);
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    if (rel.len > 0) {
        return heap_buf_append(out, rel.ptr, rel.len);
    }
    return STATUS_OK;
}

static ExecStatus push_file_item(
    HeapBuf* strings,
    HeapBuf* items,
    ByteSlice label,
    ByteSlice open_path,
    bool same_str
) {
    if (strings->len > (uint64_t)UINT32_MAX - label.len || label.len > UINT32_MAX
        || open_path.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    uint32_t label_off = u32_from_u64(strings->len);
    uint32_t label_len = u32_from_u64(label.len);
    ExecStatus st = heap_buf_append(strings, label.ptr, label.len);
    if (st != STATUS_OK) {
        return st;
    }
    uint32_t path_off = label_off;
    uint32_t path_len = label_len;
    if (!same_str) {
        if (strings->len > (uint64_t)UINT32_MAX - open_path.len) {
            return STATUS_ERR_OVERFLOW;
        }
        path_off = u32_from_u64(strings->len);
        path_len = u32_from_u64(open_path.len);
        st = heap_buf_append(strings, open_path.ptr, open_path.len);
        if (st != STATUS_OK) {
            return st;
        }
    }
    PickerItem item = {
        .label_off = label_off,
        .label_len = label_len,
        .path_off = path_off,
        .path_len = path_len,
        .buffer_id = 0,
    };
    return heap_buf_append(items, &item, (uint64_t)sizeof(item));
}

static ExecStatus push_work_dir(
    HeapBuf* work_str,
    HeapBuf* work_stack,
    ByteSlice rel,
    uint32_t depth
) {
    if (rel.len > UINT32_MAX || work_str->len > (uint64_t)UINT32_MAX - rel.len) {
        return STATUS_ERR_OVERFLOW;
    }
    uint32_t off = u32_from_u64(work_str->len);
    if (rel.len > 0) {
        ExecStatus st = heap_buf_append(work_str, rel.ptr, rel.len);
        if (st != STATUS_OK) {
            return st;
        }
    }
    DirWorkItem w = { .rel_off = off, .rel_len = u32_from_u64(rel.len), .depth = depth };
    return heap_buf_append(work_stack, &w, (uint64_t)sizeof(w));
}

static ExecStatus load_level_gitignore(
    IgnoreSet* set,
    Arena* scratch,
    ByteSlice dir_path,
    HeapBuf* gi_path,
    HeapBuf* gi_data
) {
    ExecStatus st = join_path_parts(gi_path, dir_path, slice_from_cstr(".gitignore"));
    if (st != STATUS_OK) {
        return st;
    }
    ByteSlice path_slice = slice_from_parts(gi_path->data, gi_path->len);
    ArenaMark mark = arena_mark(scratch);
    FileStat fst = { 0 };
    ExecStatus stat_st = fs_stat_path(scratch, path_slice, &fst);
    arena_rewind(scratch, mark);
    if (stat_st == STATUS_ERR_OOM) {
        return stat_st;
    }
    if (stat_st != STATUS_OK || !fst.is_reg || fst.size > PICKER_GITIGNORE_MAX) {
        return STATUS_OK;
    }
    gi_data->len = 0;
    ArenaMark read_mark = arena_mark(scratch);
    ExecStatus read_st = fs_read_file(scratch, path_slice, gi_data);
    arena_rewind(scratch, read_mark);
    if (read_st == STATUS_ERR_OOM) {
        return read_st;
    }
    if (read_st != STATUS_OK) {
        return STATUS_OK;
    }
    return ignore_set_parse(set, slice_from_parts(gi_data->data, gi_data->len));
}

static bool is_gitignored(
    IgnoreSet* const* level_sets,
    const uint32_t* prefix_lens,
    uint32_t max_level,
    ByteSlice rel_path,
    bool is_dir
) {
    IgnoreVerdict verdict = IGNORE_UNSET;
    for (uint32_t level = 0; level <= max_level; level += 1U) {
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

[[nodiscard]] ExecStatus picker_open_files(Workspace* ws, Arena* scratch, ByteSlice root_dir) {
    assert(ws != nullptr);
    assert(scratch != nullptr);

    while (root_dir.len > 1U && root_dir.ptr[root_dir.len - 1U] == '/') {
        root_dir = slice_take(root_dir, root_dir.len - 1U);
    }
    bool custom_root = !(root_dir.len == 0 || (root_dir.len == 1U && root_dir.ptr[0] == '.'));
    ByteSlice walk_root = custom_root ? root_dir : slice_from_cstr(".");

    HeapBuf strings = { 0 };
    HeapBuf items = { 0 };
    HeapBuf work_str = { 0 };
    HeapBuf work_stack = { 0 };
    HeapBuf pending_dirs = { 0 };
    HeapBuf names = { 0 };
    HeapBuf entries = { 0 };
    HeapBuf dir_buf = { 0 };
    HeapBuf cur_rel_buf = { 0 };
    HeapBuf rel_buf = { 0 };
    HeapBuf open_buf = { 0 };
    HeapBuf gi_path = { 0 };
    HeapBuf gi_data = { 0 };
    heap_buf_init(&strings);
    heap_buf_init(&items);
    heap_buf_init(&work_str);
    heap_buf_init(&work_stack);
    heap_buf_init(&pending_dirs);
    heap_buf_init(&names);
    heap_buf_init(&entries);
    heap_buf_init(&dir_buf);
    heap_buf_init(&cur_rel_buf);
    heap_buf_init(&rel_buf);
    heap_buf_init(&open_buf);
    heap_buf_init(&gi_path);
    heap_buf_init(&gi_data);

    IgnoreSet* level_sets[PICKER_MAX_DEPTH + 1U] = { 0 };
    uint32_t level_prefix_len[PICKER_MAX_DEPTH + 1U] = { 0 };
    uint32_t active_levels = 0U;

    ExecStatus st = push_work_dir(&work_str, &work_stack, slice_empty(), 0);
    uint32_t file_count = 0;

    while (st == STATUS_OK && work_stack.len > 0 && file_count < PICKER_MAX_FILES) {
        work_stack.len -= (uint64_t)sizeof(DirWorkItem);
        DirWorkItem cur =
            ((const DirWorkItem*)work_stack.data)[work_stack.len / (uint64_t)sizeof(DirWorkItem)];
        while (active_levels > cur.depth) {
            active_levels -= 1U;
            ignore_set_destroy(level_sets[active_levels]);
            level_sets[active_levels] = nullptr;
        }
        cur_rel_buf.len = 0;
        if (cur.rel_len > 0) {
            st = heap_buf_append(&cur_rel_buf, work_str.data + cur.rel_off, cur.rel_len);
            if (st != STATUS_OK) {
                break;
            }
        }
        ByteSlice cur_rel = slice_from_parts(cur_rel_buf.data, cur_rel_buf.len);
        ByteSlice dir_path = walk_root;
        if (cur.rel_len > 0) {
            if (!custom_root) {
                dir_path = cur_rel;
            } else {
                st = join_path_parts(&dir_buf, walk_root, cur_rel);
                if (st != STATUS_OK) {
                    break;
                }
                dir_path = slice_from_parts(dir_buf.data, dir_buf.len);
            }
        }

        ArenaMark mark = arena_mark(scratch);
        st = fs_list_dir(scratch, dir_path, &names, &entries);
        arena_rewind(scratch, mark);
        if (st != STATUS_OK) {
            if (cur.depth == 0U || st == STATUS_ERR_OOM) {
                break;
            }
            st = STATUS_OK;
            continue;
        }

        assert(cur.depth == active_levels);
        assert(cur.depth <= PICKER_MAX_DEPTH);
        st = ignore_set_create(allocator_heap(), &level_sets[cur.depth]);
        if (st != STATUS_OK) {
            break;
        }
        level_prefix_len[cur.depth] = cur_rel.len == 0 ? 0U : u32_from_u64(cur_rel.len + 1U);
        active_levels += 1U;
        st = load_level_gitignore(level_sets[cur.depth], scratch, dir_path, &gi_path, &gi_data);
        if (st != STATUS_OK) {
            break;
        }

        pending_dirs.len = 0;
        uint64_t count = entries.len / (uint64_t)sizeof(FsDirEntry);
        const FsDirEntry* recs = (const FsDirEntry*)entries.data;
        for (uint64_t i = 0; i < count && file_count < PICKER_MAX_FILES; i += 1U) {
            ByteSlice name = slice_from_parts(names.data + recs[i].name_off, recs[i].name_len);
            st = join_path_parts(&rel_buf, cur_rel, name);
            if (st != STATUS_OK) {
                break;
            }
            ByteSlice rel_slice = slice_from_parts(rel_buf.data, rel_buf.len);
            ByteSlice open_slice = rel_slice;
            if (custom_root) {
                st = join_path_parts(&open_buf, walk_root, rel_slice);
                if (st != STATUS_OK) {
                    break;
                }
                open_slice = slice_from_parts(open_buf.data, open_buf.len);
            }

            if (recs[i].is_dir) {
                if (slice_eq(name, slice_from_cstr(".git"))
                    || slice_eq(name, slice_from_cstr(".cache"))) {
                    continue;
                }
                if (is_gitignored(level_sets, level_prefix_len, cur.depth, rel_slice, true)) {
                    continue;
                }
                if (cur.depth >= PICKER_MAX_DEPTH) {
                    continue;
                }
                ArenaMark sym_mark = arena_mark(scratch);
                bool is_link = false;
                ExecStatus sym_st = fs_is_symlink(scratch, open_slice, &is_link);
                arena_rewind(scratch, sym_mark);
                if (sym_st == STATUS_ERR_OOM) {
                    st = sym_st;
                    break;
                }
                if (sym_st != STATUS_OK || is_link) {
                    continue;
                }
                st = push_work_dir(&work_str, &pending_dirs, rel_slice, cur.depth + 1U);
                if (st != STATUS_OK) {
                    break;
                }
            } else {
                if (is_gitignored(level_sets, level_prefix_len, cur.depth, rel_slice, false)) {
                    continue;
                }
                ArenaMark stat_mark = arena_mark(scratch);
                FileStat fst = { 0 };
                ExecStatus stat_st = fs_stat_path(scratch, open_slice, &fst);
                arena_rewind(scratch, stat_mark);
                if (stat_st == STATUS_ERR_OOM) {
                    st = stat_st;
                    break;
                }
                if (stat_st != STATUS_OK || !fst.is_reg) {
                    continue;
                }
                st = push_file_item(&strings, &items, rel_slice, open_slice, !custom_root);
                if (st != STATUS_OK) {
                    break;
                }
                file_count += 1U;
            }
        }
        if (st != STATUS_OK) {
            break;
        }
        uint64_t dir_count = pending_dirs.len / (uint64_t)sizeof(DirWorkItem);
        const DirWorkItem* pdirs = (const DirWorkItem*)pending_dirs.data;
        for (uint64_t j = dir_count; j > 0; j -= 1U) {
            st = heap_buf_append(&work_stack, &pdirs[j - 1U], (uint64_t)sizeof(DirWorkItem));
            if (st != STATUS_OK) {
                break;
            }
        }
    }

    while (active_levels > 0U) {
        active_levels -= 1U;
        ignore_set_destroy(level_sets[active_levels]);
        level_sets[active_levels] = nullptr;
    }
    heap_buf_destroy(&gi_data);
    heap_buf_destroy(&gi_path);
    heap_buf_destroy(&open_buf);
    heap_buf_destroy(&rel_buf);
    heap_buf_destroy(&cur_rel_buf);
    heap_buf_destroy(&dir_buf);
    heap_buf_destroy(&entries);
    heap_buf_destroy(&names);
    heap_buf_destroy(&pending_dirs);
    heap_buf_destroy(&work_stack);
    heap_buf_destroy(&work_str);

    if (st != STATUS_OK) {
        heap_buf_destroy(&items);
        heap_buf_destroy(&strings);
        return st;
    }

    picker_reset_contents(&ws->picker);
    heap_buf_destroy(&ws->picker.strings);
    heap_buf_destroy(&ws->picker.items);
    ws->picker.strings = strings;
    ws->picker.items = items;
    ws->picker.kind = PICKER_FILES;
    ws->mode = MODE_PICKER;
    st = picker_refilter(&ws->picker);
    if (st != STATUS_OK) {
        picker_close(ws);
    }
    return st;
}

[[nodiscard]] ExecStatus picker_open_buffers(Workspace* ws) {
    assert(ws != nullptr);

    HeapBuf strings = { 0 };
    HeapBuf items = { 0 };
    HeapBuf label_buf = { 0 };
    heap_buf_init(&strings);
    heap_buf_init(&items);
    heap_buf_init(&label_buf);

    ExecStatus st = STATUS_OK;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const BufferSlot* slot = ws_buffer_const(ws, id);
        ByteSlice fp = buffer_file_path(slot->buf);
        ByteSlice base = fp.len > 0 ? fp : slice_from_cstr("[No Name]");
        label_buf.len = 0;
        st = heap_buf_append(&label_buf, base.ptr, base.len);
        if (st == STATUS_OK && ws_buffer_dirty(ws, id)) {
            st = heap_buf_append(&label_buf, " [+]", 4U);
        }
        if (st != STATUS_OK) {
            break;
        }
        if (label_buf.len > UINT32_MAX || strings.len > (uint64_t)UINT32_MAX - label_buf.len) {
            st = STATUS_ERR_OVERFLOW;
            break;
        }
        uint32_t off = u32_from_u64(strings.len);
        st = heap_buf_append(&strings, label_buf.data, label_buf.len);
        if (st != STATUS_OK) {
            break;
        }
        PickerItem item = {
            .label_off = off,
            .label_len = u32_from_u64(label_buf.len),
            .path_off = 0,
            .path_len = 0,
            .buffer_id = id.raw,
        };
        st = heap_buf_append(&items, &item, (uint64_t)sizeof(item));
        if (st != STATUS_OK) {
            break;
        }
    }
    heap_buf_destroy(&label_buf);

    if (st != STATUS_OK) {
        heap_buf_destroy(&items);
        heap_buf_destroy(&strings);
        return st;
    }

    picker_reset_contents(&ws->picker);
    heap_buf_destroy(&ws->picker.strings);
    heap_buf_destroy(&ws->picker.items);
    ws->picker.strings = strings;
    ws->picker.items = items;
    ws->picker.kind = PICKER_BUFFERS;
    ws->mode = MODE_PICKER;
    st = picker_refilter(&ws->picker);
    if (st != STATUS_OK) {
        picker_close(ws);
    }
    return st;
}

static ExecStatus diag_label(
    const Buffer* buf,
    const LspDiagSet* set,
    const LspDiag* diag,
    HeapBuf* out
) {
    uint64_t line = 0;
    uint64_t line_start = 0;
    ExecStatus st =
        buffer_byte_to_line(buf, min_u64(diag->start, buffer_total_bytes(buf)), &line, &line_start);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t digits[20];
    uint32_t count = 0;
    uint64_t value = line + 1U;
    do {
        digits[count] = u8_from_u64('0' + value % 10U);
        count += 1U;
        value /= 10U;
    } while (value > 0);
    out->len = 0;
    while (st == STATUS_OK && count > 0) {
        count -= 1U;
        st = heap_buf_append(out, &digits[count], 1);
    }
    ByteSlice name = lsp_severity_name(diag->severity);
    ByteSlice text = lsp_diag_message(set, diag);
    uint64_t eol = text.len;
    (void)slice_find_byte(text, '\n', &eol);
    if (st == STATUS_OK) {
        st = heap_buf_append(out, " ", 1);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(out, name.ptr, name.len);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(out, ": ", 2);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(out, text.ptr, eol);
    }
    return st;
}

[[nodiscard]] ExecStatus picker_open_diagnostics(Workspace* ws) {
    assert(ws != nullptr);
    BufferId id = ws_focused_view_const(ws)->buffer;
    const BufferSlot* slot = ws_buffer_const(ws, id);
    const LspDiagSet* set = &slot->lsp.diags;
    if (lsp_diags_count(set) == 0) {
        ws_set_message(ws, "no diagnostics");
        return STATUS_OK;
    }
    HeapBuf strings = { 0 };
    HeapBuf items = { 0 };
    HeapBuf label_buf = { 0 };
    heap_buf_init(&strings);
    heap_buf_init(&items);
    heap_buf_init(&label_buf);
    ExecStatus st = STATUS_OK;
    const LspDiag* all = lsp_diags_items(set);
    for (uint64_t i = 0; st == STATUS_OK && i < lsp_diags_count(set); i += 1U) {
        st = diag_label(slot->buf, set, &all[i], &label_buf);
        if (st == STATUS_OK
            && (label_buf.len > UINT32_MAX || strings.len > (uint64_t)UINT32_MAX - label_buf.len)) {
            st = STATUS_ERR_OVERFLOW;
        }
        if (st != STATUS_OK) {
            break;
        }
        PickerItem item = {
            .label_off = u32_from_u64(strings.len),
            .label_len = u32_from_u64(label_buf.len),
            .path_off = 0,
            .path_len = 0,
            .buffer_id = id.raw,
            .pos = all[i].start,
        };
        st = heap_buf_append(&strings, label_buf.data, label_buf.len);
        if (st == STATUS_OK) {
            st = heap_buf_append(&items, &item, (uint64_t)sizeof(item));
        }
    }
    heap_buf_destroy(&label_buf);
    if (st != STATUS_OK) {
        heap_buf_destroy(&items);
        heap_buf_destroy(&strings);
        return st;
    }
    picker_reset_contents(&ws->picker);
    heap_buf_destroy(&ws->picker.strings);
    heap_buf_destroy(&ws->picker.items);
    ws->picker.strings = strings;
    ws->picker.items = items;
    ws->picker.kind = PICKER_DIAGNOSTICS;
    ws->mode = MODE_PICKER;
    st = picker_refilter(&ws->picker);
    if (st != STATUS_OK) {
        picker_close(ws);
    }
    return st;
}

static ExecStatus format_grammar_label(HeapBuf* out, const GrammarSpec* spec, const char* status) {
    out->len = 0;
    ByteSlice name = slice_from_cstr(spec->name);
    ExecStatus st = heap_buf_append(out, name.ptr, name.len);
    for (uint64_t col = name.len; st == STATUS_OK && col < 12U; col += 1U) {
        st = heap_buf_append(out, " ", 1U);
    }
    if (st == STATUS_OK) {
        ByteSlice st_slice = slice_from_cstr(status);
        st = heap_buf_append(out, st_slice.ptr, st_slice.len);
        for (uint64_t col = st_slice.len; st == STATUS_OK && col < 11U; col += 1U) {
            st = heap_buf_append(out, " ", 1U);
        }
    }
    for (uint32_t j = 0; st == STATUS_OK && j < spec->ext_count; j += 1U) {
        if (j > 0) {
            st = heap_buf_append(out, ", ", 2U);
        }
        if (st == STATUS_OK) {
            st = heap_buf_append(out, ".", 1U);
        }
        if (st == STATUS_OK) {
            ByteSlice ext = slice_from_cstr(spec->exts[j]);
            st = heap_buf_append(out, ext.ptr, ext.len);
        }
    }
    return st;
}

[[nodiscard]] ExecStatus picker_open_grammars(Workspace* ws, Arena* scratch) {
    assert(ws != nullptr);
    assert(scratch != nullptr);
    HeapBuf cfg_dir = { 0 };
    HeapBuf so_path = { 0 };
    HeapBuf label_buf = { 0 };
    HeapBuf strings = { 0 };
    HeapBuf items = { 0 };
    heap_buf_init(&cfg_dir);
    heap_buf_init(&so_path);
    heap_buf_init(&label_buf);
    heap_buf_init(&strings);
    heap_buf_init(&items);

    ExecStatus cfg_st = fs_config_dir(&cfg_dir);
    bool have_cfg = cfg_st == STATUS_OK;
    ExecStatus st = (cfg_st == STATUS_OK || cfg_st == STATUS_ERR_NOT_FOUND) ? STATUS_OK : cfg_st;

    uint32_t count = grammar_catalog_count();
    for (uint32_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        const GrammarSpec* spec = grammar_catalog_at(i);
        ByteSlice name = slice_from_cstr(spec->name);
        const char* status = "available";
        GrammarId gid = grammar_find(ws->grammars, name);
        if (!grammar_id_is_null(gid) && grammar_lang_is_loaded(ws->grammars, gid)) {
            status = "loaded";
        } else if (have_cfg) {
            so_path.len = 0;
            st = heap_buf_append(&so_path, cfg_dir.data, cfg_dir.len);
            if (st == STATUS_OK && so_path.len > 0 && so_path.data[so_path.len - 1U] != '/') {
                st = heap_buf_append(&so_path, "/", 1U);
            }
            if (st == STATUS_OK) {
                st = heap_buf_append(&so_path, "grammars/", 9U);
            }
            if (st == STATUS_OK) {
                st = heap_buf_append(&so_path, name.ptr, name.len);
            }
            if (st == STATUS_OK) {
                st = heap_buf_append(&so_path, ".so", 3U);
            }
            if (st == STATUS_OK) {
                ArenaMark mark = arena_mark(scratch);
                FileStat fst = { 0 };
                ExecStatus stat_st =
                    fs_stat_path(scratch, slice_from_parts(so_path.data, so_path.len), &fst);
                arena_rewind(scratch, mark);
                if (stat_st == STATUS_ERR_OOM) {
                    st = STATUS_ERR_OOM;
                } else if (stat_st == STATUS_OK && fst.is_reg) {
                    status = "installed";
                }
            }
        }
        if (st == STATUS_OK) {
            st = format_grammar_label(&label_buf, spec, status);
        }
        if (st == STATUS_OK) {
            st = picker_list_push(
                &strings, &items, slice_from_parts(label_buf.data, label_buf.len), name, 0U,
                (uint64_t)i
            );
        }
    }

    heap_buf_destroy(&label_buf);
    heap_buf_destroy(&so_path);
    heap_buf_destroy(&cfg_dir);

    if (st != STATUS_OK) {
        heap_buf_destroy(&items);
        heap_buf_destroy(&strings);
        return st;
    }
    return picker_open_list(ws, PICKER_GRAMMARS, &strings, &items);
}

[[nodiscard]] ExecStatus picker_list_push(
    HeapBuf* strings,
    HeapBuf* items,
    ByteSlice label,
    ByteSlice path,
    uint32_t buffer_id,
    uint64_t pos
) {
    if (label.len > UINT32_MAX || path.len > UINT32_MAX
        || strings->len > (uint64_t)UINT32_MAX - label.len - path.len) {
        return STATUS_ERR_OVERFLOW;
    }
    PickerItem item = {
        .label_off = u32_from_u64(strings->len),
        .label_len = u32_from_u64(label.len),
        .path_off = u32_from_u64(strings->len + label.len),
        .path_len = u32_from_u64(path.len),
        .buffer_id = buffer_id,
        .pos = pos,
    };
    ExecStatus st = heap_buf_append(strings, label.ptr, label.len);
    if (st == STATUS_OK) {
        st = heap_buf_append(strings, path.ptr, path.len);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(items, &item, (uint64_t)sizeof(item));
    }
    return st;
}

[[nodiscard]] ExecStatus picker_open_list(
    Workspace* ws,
    PickerKind kind,
    HeapBuf* strings,
    HeapBuf* items
) {
    assert(ws != nullptr);
    picker_reset_contents(&ws->picker);
    heap_buf_destroy(&ws->picker.strings);
    heap_buf_destroy(&ws->picker.items);
    ws->picker.strings = *strings;
    ws->picker.items = *items;
    *strings = (HeapBuf){ 0 };
    *items = (HeapBuf){ 0 };
    ws->picker.kind = kind;
    ws->mode = MODE_PICKER;
    ExecStatus st = picker_refilter(&ws->picker);
    if (st != STATUS_OK) {
        picker_close(ws);
    }
    return st;
}

static ExecStatus query_insert(PickerState* p, ByteSlice bytes) {
    uint64_t old_len = p->query.len;
    uint32_t cur = p->cursor;
    ExecStatus st = heap_buf_resize(&p->query, old_len + bytes.len);
    if (st != STATUS_OK) {
        return st;
    }
    if (cur < old_len) {
        core_memmove(p->query.data + cur + bytes.len, p->query.data + cur, old_len - cur);
    }
    core_memcpy(p->query.data + cur, bytes.ptr, bytes.len);
    p->cursor = u32_from_u64((uint64_t)cur + bytes.len);
    return picker_refilter(p);
}

static ExecStatus query_erase_span(PickerState* p, uint32_t start, uint32_t end) {
    assert(start <= end && end <= p->query.len);
    uint64_t len = p->query.len;
    if (end < len) {
        core_memmove(p->query.data + start, p->query.data + end, len - end);
    }
    p->query.len -= (uint64_t)(end - start);
    p->cursor = start;
    return picker_refilter(p);
}

static void sync_scroll(Workspace* ws) {
    PickerState* p = &ws->picker;
    uint32_t count = picker_match_count(p);
    if (count == 0U) {
        p->selected = 0U;
        p->scroll_top = 0U;
        return;
    }
    if (p->selected >= count) {
        p->selected = count - 1U;
    }
    uint32_t rows = max_u32(picker_visible_list_rows(ws->rows, ws->cols), 1U);
    if (p->selected < p->scroll_top) {
        p->scroll_top = p->selected;
    } else if (p->selected >= p->scroll_top + rows) {
        p->scroll_top = p->selected - rows + 1U;
    }
}

static void move_selection(Workspace* ws, bool down, uint32_t step) {
    PickerState* p = &ws->picker;
    uint32_t count = picker_match_count(p);
    if (count == 0U) {
        p->selected = 0U;
        p->scroll_top = 0U;
        return;
    }
    if (down) {
        uint32_t next = p->selected + min_u32(step, count - 1U - p->selected);
        p->selected = next;
    } else {
        p->selected = p->selected > step ? p->selected - step : 0U;
    }
    sync_scroll(ws);
}

static ExecStatus accept_selection(Workspace* ws, Arena* frame, bool open_split, SplitKind kind) {
    PickerState* p = &ws->picker;
    uint32_t count = picker_match_count(p);
    if (count == 0U) {
        picker_close(ws);
        return STATUS_OK;
    }
    uint32_t idx = p->selected < count ? p->selected : count - 1U;
    const PickerMatch* m = picker_match_at(p, idx);
    const PickerItem* item = picker_item_at(p, m->item_idx);

    if (p->kind == PICKER_BUFFERS) {
        BufferId buf_id = { .raw = item->buffer_id };
        picker_close(ws);
        if (open_split) {
            return ws_split(ws, ws->focus, kind, buf_id, nullptr);
        }
        return ws_set_view_buffer(ws, ws->focus, buf_id);
    }

    if (p->kind == PICKER_DIAGNOSTICS) {
        BufferId buf_id = { .raw = item->buffer_id };
        uint64_t pos = item->pos;
        picker_close(ws);
        ExecStatus split_st =
            open_split ? ws_split(ws, ws->focus, kind, buf_id, nullptr) : STATUS_OK;
        return split_st == STATUS_OK ? lcmd_jump_to(ws, pos) : split_st;
    }

    if (p->kind == PICKER_ACTIONS) {
        uint64_t index = item->pos;
        picker_close(ws);
        return lfeat_action_accept(&ws->lsp, index);
    }

    if (p->kind == PICKER_KEYHELP) {
        KeyHelpAction act = keyhelp_item_action(p, item);
        picker_close(ws);
        return keyhelp_run(ws, frame, &act);
    }

    if (p->kind == PICKER_GRAMMARS) {
        assert(item->pos < grammar_catalog_count());
        ByteSlice name = slice_from_cstr(grammar_catalog_at((uint32_t)item->pos)->name);
        picker_close(ws);
        GrammarId gid = grammar_find(ws->grammars, name);
        if (!grammar_id_is_null(gid) && grammar_lang_is_loaded(ws->grammars, gid)) {
            MsgBuf msg = { 0 };
            msgbuf_append(&msg, name);
            msgbuf_append(&msg, slice_from_cstr(": grammar already loaded"));
            msgbuf_publish(ws, &msg);
            return STATUS_OK;
        }
        ExecStatus st = ginst_command(ws, frame, &name, 1U);
        return st == STATUS_ERR_OOM ? st : STATUS_OK;
    }

    ByteSlice path = picker_item_path(p, item);
    if (p->kind == PICKER_LOCATIONS) {
        uint64_t pos = item->pos;
        ArenaMark loc_mark = arena_mark(frame);
        ByteSlice loc_path = slice_empty();
        ExecStatus loc_st = arena_copy_slice(frame, path, &loc_path);
        picker_close(ws);
        if (loc_st == STATUS_OK && loc_path.len > 0) {
            if (open_split) {
                BufferId buf_id = BUFFER_NULL;
                loc_st = ws_open_file(ws, frame, loc_path, &buf_id);
                if (loc_st != STATUS_OK) {
                    if (loc_st != STATUS_ERR_OOM) {
                        ws_set_message(ws, "open failed");
                        loc_st = STATUS_OK;
                    }
                } else {
                    loc_st = ws_split(ws, ws->focus, kind, buf_id, nullptr);
                    if (loc_st == STATUS_OK) {
                        loc_st = lcmd_jump_to(ws, pos);
                    }
                }
            } else {
                loc_st = lcmd_jump_path(ws, frame, loc_path, pos);
            }
        }
        arena_rewind(frame, loc_mark);
        return loc_st;
    }
    ArenaMark mark = arena_mark(frame);
    ByteSlice path_copy = slice_empty();
    ExecStatus st = arena_copy_slice(frame, path, &path_copy);
    if (st != STATUS_OK) {
        arena_rewind(frame, mark);
        return st;
    }
    picker_close(ws);
    BufferId buf_id = BUFFER_NULL;
    st = ws_open_file(ws, frame, path_copy, &buf_id);
    arena_rewind(frame, mark);
    if (st != STATUS_OK) {
        if (st != STATUS_ERR_OOM) {
            ws_set_message(ws, st == STATUS_ERR_INVALID ? "not a regular file" : "open failed");
            return STATUS_OK;
        }
        return st;
    }
    if (open_split) {
        return ws_split(ws, ws->focus, kind, buf_id, nullptr);
    }
    return ws_show_opened_buffer(ws, ws->focus, buf_id);
}

[[nodiscard]] ExecStatus picker_click(Workspace* ws, Arena* frame, uint32_t index, bool accept) {
    assert(ws != nullptr);
    PickerState* p = &ws->picker;
    if (index >= picker_match_count(p)) {
        return STATUS_OK;
    }
    p->selected = index;
    sync_scroll(ws);
    return accept ? accept_selection(ws, frame, false, SPLIT_VERTICAL) : STATUS_OK;
}

void picker_wheel(Workspace* ws, bool down) {
    assert(ws != nullptr);
    move_selection(ws, down, 1U);
}

static ExecStatus handle_paste_chunk(PickerState* p, Arena* frame, ByteSlice data) {
    ArenaMark mark = arena_mark(frame);
    void* raw = nullptr;
    ExecStatus st = arena_alloc(frame, data.len > 0 ? data.len : 1U, 1, &raw);
    if (st != STATUS_OK) {
        arena_rewind(frame, mark);
        return st;
    }
    uint8_t* dst = raw;
    uint64_t out_len = 0;
    uint64_t pos = 0;
    while (pos < data.len) {
        TextToken tok = { 0 };
        if (!utf8_decode_next(data, pos, &tok)) {
            break;
        }
        pos += tok.byte_len;
        if (!tok.is_raw_byte && is_scalar_printable(tok.codepoint)) {
            core_memcpy(dst + out_len, data.ptr + pos - tok.byte_len, tok.byte_len);
            out_len += tok.byte_len;
        }
    }
    if (out_len > 0) {
        st = query_insert(p, slice_from_parts(dst, out_len));
    }
    arena_rewind(frame, mark);
    return st;
}

[[nodiscard]] ExecStatus picker_handle_key(Workspace* ws, Arena* frame, const InputEvent* ev) {
    assert(ws != nullptr);
    assert(frame != nullptr);
    assert(ev != nullptr);
    PickerState* p = &ws->picker;
    if (ev->kind == INPUT_EVENT_PASTE_CHUNK) {
        return handle_paste_chunk(p, frame, ev->as.data.bytes);
    }
    if (ev->kind != INPUT_EVENT_KEY) {
        return STATUS_OK;
    }

    KeyChord chord = keymap_chord_from_event(ev);
    if (chord.code == KEY_ESC
        || (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'c')) {
        picker_close(ws);
        return STATUS_OK;
    }

    if (chord.code == KEY_ENTER) {
        return accept_selection(ws, frame, false, SPLIT_VERTICAL);
    }

    if (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'v') {
        return accept_selection(ws, frame, true, SPLIT_VERTICAL);
    }

    if (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 's') {
        return accept_selection(ws, frame, true, SPLIT_HORIZONTAL);
    }

    if (chord.code == KEY_DOWN
        || (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL
            && (chord.codepoint == 'n' || chord.codepoint == 'j'))) {
        move_selection(ws, true, 1U);
        return STATUS_OK;
    }

    if (chord.code == KEY_UP
        || (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL
            && (chord.codepoint == 'p' || chord.codepoint == 'k'))) {
        move_selection(ws, false, 1U);
        return STATUS_OK;
    }

    if (chord.code == KEY_PAGE_DOWN) {
        uint32_t page = max_u32(picker_visible_list_rows(ws->rows, ws->cols), 1U);
        move_selection(ws, true, page);
        return STATUS_OK;
    }

    if (chord.code == KEY_PAGE_UP) {
        uint32_t page = max_u32(picker_visible_list_rows(ws->rows, ws->cols), 1U);
        move_selection(ws, false, page);
        return STATUS_OK;
    }

    ByteSlice text = slice_from_parts(p->query.data, p->query.len);
    uint32_t cur = p->cursor;

    if (chord.code == KEY_BACKSPACE
        || (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'h')) {
        if (cur > 0) {
            uint32_t prev = u32_from_u64(grapheme_prev_break(text, cur));
            return query_erase_span(p, prev, cur);
        }
        return STATUS_OK;
    }

    if (chord.code == KEY_DELETE) {
        if (cur < text.len) {
            uint32_t next = u32_from_u64(grapheme_next_break(text, cur));
            return query_erase_span(p, cur, next);
        }
        return STATUS_OK;
    }

    if (chord.code == KEY_LEFT) {
        if (cur > 0) {
            p->cursor = u32_from_u64(grapheme_prev_break(text, cur));
        }
        return STATUS_OK;
    }

    if (chord.code == KEY_RIGHT) {
        if (cur < text.len) {
            p->cursor = u32_from_u64(grapheme_next_break(text, cur));
        }
        return STATUS_OK;
    }

    if (chord.code == KEY_HOME
        || (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'a')) {
        p->cursor = 0U;
        return STATUS_OK;
    }

    if (chord.code == KEY_END
        || (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'e')) {
        p->cursor = u32_from_u64(text.len);
        return STATUS_OK;
    }

    if (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'u') {
        if (cur > 0) {
            return query_erase_span(p, 0, cur);
        }
        return STATUS_OK;
    }

    if (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'w') {
        uint32_t start = cur;
        while (start > 0 && is_space_byte(text.ptr[start - 1U])) {
            start -= 1U;
        }
        while (start > 0 && !is_space_byte(text.ptr[start - 1U])) {
            start -= 1U;
        }
        if (start < cur) {
            return query_erase_span(p, start, cur);
        }
        return STATUS_OK;
    }

    if (is_picker_text_key(&chord)) {
        uint8_t bytes[4];
        uint8_t n = utf8_encode(chord.codepoint, bytes);
        return query_insert(p, slice_from_parts(bytes, n));
    }

    return STATUS_OK;
}
