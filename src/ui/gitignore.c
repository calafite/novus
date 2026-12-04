#include "ui/gitignore.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t CLASS_RAW_BASE = 0x110000;

void ignore_set_init(IgnoreSet* set) {
    assert(set != nullptr);
    heap_buf_init(&set->text);
    heap_buf_init(&set->rules);
}

void ignore_set_destroy(IgnoreSet* set) {
    assert(set != nullptr);
    heap_buf_destroy(&set->text);
    heap_buf_destroy(&set->rules);
}

uint32_t ignore_set_count(const IgnoreSet* set) {
    return u32_from_u64(set->rules.len / (uint64_t)sizeof(IgnoreRule));
}

static const IgnoreRule* rule_at(const IgnoreSet* set, uint32_t idx) {
    return (const IgnoreRule*)(const void*)set->rules.data + idx;
}

static ByteSlice rule_text(const IgnoreSet* set, const IgnoreRule* rule) {
    return slice_from_parts(set->text.data + rule->off, rule->len);
}

static bool has_slash(ByteSlice text) {
    uint64_t at = 0;
    return slice_find_byte(text, '/', &at);
}

static ByteSlice strip_trailing_spaces(ByteSlice line) {
    while (line.len > 0 && line.ptr[line.len - 1U] == ' ') {
        bool escaped = line.len >= 2U && line.ptr[line.len - 2U] == '\\';
        if (escaped) {
            break;
        }
        line.len -= 1U;
    }
    return line;
}

static ExecStatus push_rule(IgnoreSet* set, ByteSlice line) {
    line = strip_trailing_spaces(line);
    if (line.len == 0 || line.ptr[0] == '#') {
        return STATUS_OK;
    }
    IgnoreRule rule = { 0 };
    if (line.ptr[0] == '!') {
        rule.negated = true;
        line = slice_drop(line, 1);
    }
    if (line.len > 0 && line.ptr[line.len - 1U] == '/') {
        rule.dir_only = true;
        line = slice_take(line, line.len - 1U);
    }
    rule.anchored = has_slash(line);
    if (line.len > 0 && line.ptr[0] == '/') {
        line = slice_drop(line, 1);
    }
    if (line.len == 0 || line.len > IGNORE_PATTERN_MAX) {
        return STATUS_OK;
    }
    rule.off = u32_from_u64(set->text.len);
    rule.len = u32_from_u64(line.len);
    ExecStatus st = heap_buf_append(&set->text, line.ptr, line.len);
    if (st != STATUS_OK) {
        return st;
    }
    return heap_buf_append(&set->rules, &rule, (uint64_t)sizeof(rule));
}

[[nodiscard]] ExecStatus ignore_set_parse(IgnoreSet* set, ByteSlice source) {
    assert(set != nullptr);
    uint64_t pos = 0;
    while (pos < source.len && ignore_set_count(set) < IGNORE_RULES_MAX) {
        uint64_t end = pos;
        while (end < source.len && source.ptr[end] != '\n') {
            end += 1U;
        }
        ByteSlice line = slice_sub(source, pos, end);
        pos = end + 1U;
        if (line.len > 0 && line.ptr[line.len - 1U] == '\r') {
            line = slice_take(line, line.len - 1U);
        }
        ExecStatus st = push_rule(set, line);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static uint32_t token_class_value(const TextToken* tok) {
    return tok->is_raw_byte ? CLASS_RAW_BASE + tok->raw_byte : tok->codepoint;
}

static uint8_t char_len_at(ByteSlice text, uint64_t at) {
    TextToken tok = { 0 };
    if (!utf8_decode_next(text, at, &tok)) {
        return 1;
    }
    return tok.byte_len;
}

/* Matches one bracket expression at pat[at] ('[') against the character at str[si]. */
static bool class_match(
    ByteSlice pat,
    uint64_t at,
    ByteSlice str,
    uint64_t si,
    uint64_t* out_pat_len,
    bool* out_ok
) {
    TextToken subject = { 0 };
    if (!utf8_decode_next(str, si, &subject)) {
        *out_ok = false;
        return false;
    }
    uint32_t value = token_class_value(&subject);
    uint64_t pos = at + 1U;
    bool negate = pos < pat.len && (pat.ptr[pos] == '!' || pat.ptr[pos] == '^');
    if (negate) {
        pos += 1U;
    }
    bool first = true;
    bool hit = false;
    while (pos < pat.len && (first || pat.ptr[pos] != ']')) {
        first = false;
        TextToken lo = { 0 };
        if (pat.ptr[pos] == '\\' && pos + 1U < pat.len) {
            pos += 1U;
        }
        if (!utf8_decode_next(pat, pos, &lo)) {
            break;
        }
        pos += lo.byte_len;
        uint32_t lo_value = token_class_value(&lo);
        uint32_t hi_value = lo_value;
        if (pos + 1U < pat.len && pat.ptr[pos] == '-' && pat.ptr[pos + 1U] != ']') {
            TextToken hi = { 0 };
            if (utf8_decode_next(pat, pos + 1U, &hi)) {
                hi_value = token_class_value(&hi);
                pos += 1U + hi.byte_len;
            }
        }
        if (value >= lo_value && value <= hi_value) {
            hit = true;
        }
    }
    if (pos >= pat.len) {
        *out_ok = false;
        return false;
    }
    *out_ok = true;
    *out_pat_len = pos + 1U - at;
    return hit != negate;
}

typedef struct {
    uint64_t pat_len;
    uint64_t str_len;
} StepLen;

static bool step_match(ByteSlice pat, uint64_t pi, ByteSlice str, uint64_t si, StepLen* out) {
    uint8_t pc = pat.ptr[pi];
    if (pc == '?') {
        *out = (StepLen){ .pat_len = 1, .str_len = char_len_at(str, si) };
        return true;
    }
    if (pc == '[') {
        uint64_t pat_len = 0;
        bool well_formed = false;
        bool hit = class_match(pat, pi, str, si, &pat_len, &well_formed);
        if (well_formed) {
            *out = (StepLen){ .pat_len = pat_len, .str_len = char_len_at(str, si) };
            return hit;
        }
    }
    uint64_t lit = pi;
    if (pc == '\\' && pi + 1U < pat.len) {
        lit = pi + 1U;
    }
    if (pat.ptr[lit] != str.ptr[si]) {
        return false;
    }
    *out = (StepLen){ .pat_len = lit - pi + 1U, .str_len = 1 };
    return true;
}

static bool glob_match(ByteSlice pat, ByteSlice str) {
    uint64_t pi = 0;
    uint64_t si = 0;
    uint64_t star_pi = UINT64_MAX;
    uint64_t star_si = 0;
    while (si < str.len) {
        StepLen step = { 0 };
        if (pi < pat.len && pat.ptr[pi] == '*') {
            star_pi = pi;
            star_si = si;
            pi += 1U;
            continue;
        }
        if (pi < pat.len && step_match(pat, pi, str, si, &step)) {
            pi += step.pat_len;
            si += step.str_len;
            continue;
        }
        if (star_pi == UINT64_MAX) {
            return false;
        }
        star_si += char_len_at(str, star_si);
        si = star_si;
        pi = star_pi + 1U;
    }
    while (pi < pat.len && pat.ptr[pi] == '*') {
        pi += 1U;
    }
    return pi == pat.len;
}

static bool is_double_star(ByteSlice seg) {
    return seg.len == 2U && seg.ptr[0] == '*' && seg.ptr[1] == '*';
}

static bool segs_match(const ByteSlice* pat, uint32_t pat_n, const ByteSlice* str, uint32_t str_n) {
    uint32_t pi = 0;
    uint32_t si = 0;
    uint32_t star_pi = UINT32_MAX;
    uint32_t star_si = 0;
    while (si < str_n) {
        if (pi < pat_n && is_double_star(pat[pi])) {
            star_pi = pi;
            star_si = si;
            pi += 1U;
            continue;
        }
        if (pi < pat_n && glob_match(pat[pi], str[si])) {
            pi += 1U;
            si += 1U;
            continue;
        }
        if (star_pi == UINT32_MAX) {
            return false;
        }
        star_si += 1U;
        si = star_si;
        pi = star_pi + 1U;
    }
    while (pi < pat_n && is_double_star(pat[pi])) {
        pi += 1U;
    }
    return pi == pat_n;
}

static uint32_t split_segments(ByteSlice path, ByteSlice* out, uint32_t cap, bool* out_overflow) {
    uint32_t count = 0;
    uint64_t pos = 0;
    *out_overflow = false;
    while (pos < path.len) {
        uint64_t end = pos;
        while (end < path.len && path.ptr[end] != '/') {
            end += 1U;
        }
        if (end > pos) {
            if (count >= cap) {
                *out_overflow = true;
                return count;
            }
            out[count] = slice_sub(path, pos, end);
            count += 1U;
        }
        pos = end + 1U;
    }
    return count;
}

static bool rule_matches(
    const IgnoreSet* set,
    const IgnoreRule* rule,
    const ByteSlice* segs,
    uint32_t seg_n,
    bool is_dir
) {
    if ((rule->dir_only && !is_dir) || seg_n == 0) {
        return false;
    }
    ByteSlice pat = rule_text(set, rule);
    if (!rule->anchored) {
        return glob_match(pat, segs[seg_n - 1U]);
    }
    ByteSlice pat_segs[IGNORE_SEGS_MAX];
    bool overflow = false;
    uint32_t pat_n = split_segments(pat, pat_segs, IGNORE_SEGS_MAX, &overflow);
    if (overflow || pat_n == 0) {
        return false;
    }
    if (is_double_star(pat_segs[pat_n - 1U])) {
        for (uint32_t keep = 0; keep < seg_n; keep += 1U) {
            if (segs_match(pat_segs, pat_n - 1U, segs, keep)) {
                return true;
            }
        }
        return false;
    }
    return segs_match(pat_segs, pat_n, segs, seg_n);
}

static IgnoreVerdict verdict_for(
    const IgnoreSet* set,
    const ByteSlice* segs,
    uint32_t seg_n,
    bool is_dir
) {
    IgnoreVerdict verdict = IGNORE_UNSET;
    uint32_t count = ignore_set_count(set);
    for (uint32_t i = 0; i < count; i += 1U) {
        const IgnoreRule* rule = rule_at(set, i);
        if (rule_matches(set, rule, segs, seg_n, is_dir)) {
            verdict = rule->negated ? IGNORE_INCLUDED : IGNORE_EXCLUDED;
        }
    }
    return verdict;
}

IgnoreVerdict ignore_set_match(const IgnoreSet* set, ByteSlice rel_path, bool is_dir) {
    assert(set != nullptr);
    ByteSlice segs[IGNORE_SEGS_MAX];
    bool overflow = false;
    uint32_t seg_n = split_segments(rel_path, segs, IGNORE_SEGS_MAX, &overflow);
    if (overflow || seg_n == 0) {
        return IGNORE_UNSET;
    }
    for (uint32_t depth = 1; depth < seg_n; depth += 1U) {
        if (verdict_for(set, segs, depth, true) == IGNORE_EXCLUDED) {
            return IGNORE_EXCLUDED;
        }
    }
    return verdict_for(set, segs, seg_n, is_dir);
}
