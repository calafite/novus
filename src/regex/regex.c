#include "regex/regex.h"

#include "buffer/piece_tree.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "regex/regex_internal.h"

#include <assert.h>
#include <stdint.h>

ByteSlice regex_error_message(RegexErrorKind kind) {
    switch (kind) {
    case REGEX_ERR_NONE:
        return slice_from_cstr("no error");
    case REGEX_ERR_TOO_LONG:
        return slice_from_cstr("pattern too long");
    case REGEX_ERR_NESTING:
        return slice_from_cstr("groups nested too deeply");
    case REGEX_ERR_UNCLOSED_GROUP:
        return slice_from_cstr("unclosed group");
    case REGEX_ERR_UNMATCHED_PAREN:
        return slice_from_cstr("unmatched )");
    case REGEX_ERR_UNCLOSED_CLASS:
        return slice_from_cstr("unclosed character class");
    case REGEX_ERR_BAD_RANGE:
        return slice_from_cstr("invalid range in character class");
    case REGEX_ERR_NOTHING_TO_REPEAT:
        return slice_from_cstr("nothing to repeat");
    case REGEX_ERR_BAD_REPEAT:
        return slice_from_cstr("invalid repeat counts");
    case REGEX_ERR_REPEAT_TOO_LARGE:
        return slice_from_cstr("repeat count too large");
    case REGEX_ERR_BAD_ESCAPE:
        return slice_from_cstr("invalid escape");
    case REGEX_ERR_TRAILING_BACKSLASH:
        return slice_from_cstr("trailing backslash");
    case REGEX_ERR_TOO_MANY_GROUPS:
        return slice_from_cstr("too many capture groups");
    case REGEX_ERR_BAD_GROUP_SYNTAX:
        return slice_from_cstr("unsupported group syntax");
    case REGEX_ERR_RAW_IN_CLASS:
        return slice_from_cstr("invalid byte in character class");
    case REGEX_ERR_TOO_LARGE:
        return slice_from_cstr("pattern compiles to too many instructions");
    }
    return slice_from_cstr("unknown error");
}

static ExecStatus run_blocking(RegexSearch* s, RegexText text, RegexMatch* out) {
    RegexStep step = regex_search_step(s, text, REGEX_BUDGET_UNLIMITED);
    assert(step != REGEX_STEP_MORE);
    if (step == REGEX_STEP_NOT_FOUND) {
        return STATUS_ERR_NOT_FOUND;
    }
    *out = regex_search_match(s);
    return STATUS_OK;
}

static ExecStatus find_dir(
    const Regex* re,
    RegexText text,
    RegexDir dir,
    uint64_t from,
    uint64_t bound,
    RegexMatch* out
) {
    RegexSearch s;
    ExecStatus st = regex_search_init(&s, re, dir, from, bound);
    if (st != STATUS_OK) {
        return st;
    }
    st = run_blocking(&s, text, out);
    regex_search_destroy(&s);
    return st;
}

ExecStatus regex_find_next(
    const Regex* re,
    RegexText text,
    uint64_t from,
    uint64_t end,
    RegexMatch* out
) {
    return find_dir(re, text, REGEX_DIR_FORWARD, from, end, out);
}

ExecStatus regex_find_prev(
    const Regex* re,
    RegexText text,
    uint64_t from,
    uint64_t lo,
    RegexMatch* out
) {
    return find_dir(re, text, REGEX_DIR_BACKWARD, from, lo, out);
}

ExecStatus regex_iter_init(RegexIter* it, const Regex* re, uint64_t from, uint64_t end) {
    ExecStatus st = regex_search_init(&it->search, re, REGEX_DIR_FORWARD, from, end);
    if (st != STATUS_OK) {
        return st;
    }
    it->next_from = from;
    it->end = end;
    it->last_end = 0;
    it->has_last = false;
    it->searching = false;
    it->done = false;
    return STATUS_OK;
}

void regex_iter_destroy(RegexIter* it) {
    regex_search_destroy(&it->search);
}

RegexStep regex_iter_next(
    RegexIter* it,
    RegexText text,
    RegexBudget budget,
    RegexMatch* out
) {
    for (;;) {
        if (!it->searching) {
            if (it->done) {
                return REGEX_STEP_NOT_FOUND;
            }
            regex_search_reset(&it->search, REGEX_DIR_FORWARD, it->next_from, it->end);
            it->searching = true;
        }
        RegexStep step = regex_search_step(&it->search, text, budget);
        if (step == REGEX_STEP_MORE) {
            return REGEX_STEP_MORE;
        }
        it->searching = false;
        if (step == REGEX_STEP_NOT_FOUND) {
            it->done = true;
            return REGEX_STEP_NOT_FOUND;
        }
        RegexMatch m = regex_search_match(&it->search);
        RegexSpan whole = m.group[0];
        bool empty = whole.start == whole.end;
        uint64_t skip = empty ? rx_token_len_at(text, whole.end) : 0;
        if (empty && it->has_last && whole.start == it->last_end) {
            if (skip == 0 || whole.end >= it->end) {
                it->done = true;
                return REGEX_STEP_NOT_FOUND;
            }
            it->next_from = whole.end + skip;
            continue;
        }
        it->has_last = true;
        it->last_end = whole.end;
        it->next_from = whole.end + skip;
        if (empty && (skip == 0 || whole.end >= it->end)) {
            it->done = true;
        }
        *out = m;
        return REGEX_STEP_FOUND;
    }
}

static ExecStatus append_range(HeapBuf* out, RegexText text, RegexSpan span) {
    PieceCursor cur;
    piece_cursor_seek(&cur, text.tree, text.root, span.start);
    ByteSlice chunk = slice_empty();
    uint64_t left = span.end - span.start;
    while (left > 0 && piece_cursor_next_chunk(&cur, &chunk)) {
        uint64_t take = min_u64(chunk.len, left);
        ExecStatus st = heap_buf_append(out, chunk.ptr, take);
        if (st != STATUS_OK) {
            return st;
        }
        left -= take;
    }
    return STATUS_OK;
}

ExecStatus regex_expand(HeapBuf* out, ByteSlice tmpl, const RegexMatch* match, RegexText text) {
    uint64_t i = 0;
    while (i < tmpl.len) {
        uint8_t c = tmpl.ptr[i];
        i += 1;
        ExecStatus st = STATUS_OK;
        if (c == '$' && i < tmpl.len && tmpl.ptr[i] == '$') {
            i += 1;
            st = heap_buf_append(out, &c, 1);
        } else if (c == '$' && i < tmpl.len && tmpl.ptr[i] >= '0' && tmpl.ptr[i] <= '9') {
            RegexSpan span = match->group[tmpl.ptr[i] - '0'];
            i += 1;
            if (span.set) {
                st = append_range(out, text, span);
            }
        } else {
            st = heap_buf_append(out, &c, 1);
        }
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}
