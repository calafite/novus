#include "regex/regex_internal.h"

#include "core/mem.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>

typedef struct {
    uint32_t alt;
    uint32_t cat;
    uint32_t slot;
    uint64_t open_off;
    bool capturing;
} Frame;

typedef struct {
    ByteSlice pat;
    uint64_t i;
    RxAst* ast;
    RegexError* err;
    Frame stack[REGEX_MAX_NEST + 1];
    uint32_t depth;
} Parser;

typedef struct {
    bool syntax_ok;
    bool too_large;
    uint16_t min;
    uint16_t max;
    uint64_t next;
} Braces;

static const RxRange DIGIT_RANGES[] = { { 0x30, 0x39 } };
static const RxRange WORD_RANGES[] = {
    { 0x30, 0x39 },
    { 0x41, 0x5A },
    { 0x5F, 0x5F },
    { 0x61, 0x7A },
};
static const RxRange SPACE_RANGES[] = { { 0x09, 0x0D }, { 0x20, 0x20 } };

static ExecStatus fail(Parser* p, RegexErrorKind kind, uint64_t offset) {
    *p->err = (RegexError){ .kind = kind, .offset = offset };
    return STATUS_ERR_INVALID;
}

static ExecStatus make_node(
    Parser* p,
    RxNodeKind kind,
    uint32_t a,
    uint32_t b,
    uint32_t* out
) {
    RxNode node = { .a = a, .b = b, .min = 0, .max = 0, .kind = kind, .flag = 0 };
    return rx_ast_add(p->ast, node, out);
}

static ExecStatus ranges_push(HeapBuf* buf, uint32_t lo, uint32_t hi) {
    RxRange r = { .lo = lo, .hi = hi };
    return heap_buf_append(buf, &r, (uint64_t)sizeof(RxRange));
}

static uint32_t range_count(const HeapBuf* buf) {
    return u32_from_u64(buf->len / (uint64_t)sizeof(RxRange));
}

static RxRange* range_items(HeapBuf* buf) {
    return (RxRange*)(void*)buf->data;
}

static uint32_t normalize_ranges(RxRange* r, uint32_t n) {
    for (uint32_t gap = n / 2; gap > 0; gap /= 2) {
        for (uint32_t i = gap; i < n; i += 1) {
            RxRange tmp = r[i];
            uint32_t j = i;
            while (j >= gap && r[j - gap].lo > tmp.lo) {
                r[j] = r[j - gap];
                j -= gap;
            }
            r[j] = tmp;
        }
    }
    if (n == 0) {
        return 0;
    }
    uint32_t out = 0;
    for (uint32_t i = 1; i < n; i += 1) {
        if (r[i].lo <= r[out].hi || r[i].lo == r[out].hi + 1) {
            r[out].hi = max_u32(r[out].hi, r[i].hi);
        } else {
            out += 1;
            r[out] = r[i];
        }
    }
    return out + 1;
}

static ExecStatus push_complement(HeapBuf* dst, const RxRange* r, uint32_t n) {
    uint32_t next = 0;
    for (uint32_t i = 0; i < n; i += 1) {
        if (r[i].lo > next) {
            ExecStatus st = ranges_push(dst, next, r[i].lo - 1);
            if (st != STATUS_OK) {
                return st;
            }
        }
        next = r[i].hi + 1;
    }
    if (next <= RX_MAX_CODEPOINT) {
        return ranges_push(dst, next, RX_MAX_CODEPOINT);
    }
    return STATUS_OK;
}

static void set_ascii_bits(RxClass* cls, const RxRange* r, uint32_t n) {
    cls->ascii[0] = 0;
    cls->ascii[1] = 0;
    for (uint32_t i = 0; i < n; i += 1) {
        if (r[i].lo > 127) {
            break;
        }
        uint32_t hi = min_u32(r[i].hi, 127);
        for (uint32_t c = r[i].lo; c <= hi; c += 1) {
            cls->ascii[c >> 6] |= 1ULL << (c & 63U);
        }
    }
}

static ExecStatus finish_class(Parser* p, HeapBuf* items, bool negate, uint32_t* out_atom) {
    uint32_t n = normalize_ranges(range_items(items), range_count(items));
    HeapBuf comp;
    heap_buf_init(&comp);
    const RxRange* final_items = range_items(items);
    uint32_t final_count = n;
    ExecStatus st = STATUS_OK;
    if (negate) {
        st = push_complement(&comp, final_items, n);
        if (st != STATUS_OK) {
            heap_buf_destroy(&comp);
            return st;
        }
        final_items = range_items(&comp);
        final_count = range_count(&comp);
    }
    RxClass cls = { .first = range_count(&p->ast->ranges), .count = final_count };
    set_ascii_bits(&cls, final_items, final_count);
    if (final_count > 0) {
        st = heap_buf_append(
            &p->ast->ranges, final_items, (uint64_t)final_count * (uint64_t)sizeof(RxRange)
        );
    }
    heap_buf_destroy(&comp);
    if (st != STATUS_OK) {
        return st;
    }
    uint32_t class_idx = u32_from_u64(p->ast->classes.len / (uint64_t)sizeof(RxClass));
    st = heap_buf_append(&p->ast->classes, &cls, (uint64_t)sizeof(RxClass));
    if (st != STATUS_OK) {
        return st;
    }
    return make_node(p, RXN_CLASS, class_idx, 0, out_atom);
}

static ExecStatus push_shorthand(HeapBuf* dst, uint8_t letter) {
    const RxRange* set = nullptr;
    uint32_t n = 0;
    switch (letter | 0x20U) {
    case 'd':
        set = DIGIT_RANGES;
        n = (uint32_t)(sizeof(DIGIT_RANGES) / sizeof(RxRange));
        break;
    case 'w':
        set = WORD_RANGES;
        n = (uint32_t)(sizeof(WORD_RANGES) / sizeof(RxRange));
        break;
    default:
        set = SPACE_RANGES;
        n = (uint32_t)(sizeof(SPACE_RANGES) / sizeof(RxRange));
        break;
    }
    if (letter >= 'A' && letter <= 'Z') {
        return push_complement(dst, set, n);
    }
    return heap_buf_append(dst, set, (uint64_t)n * (uint64_t)sizeof(RxRange));
}

static bool is_shorthand_letter(uint32_t cp) {
    return cp == 'd' || cp == 'D' || cp == 'w' || cp == 'W' || cp == 's' || cp == 'S';
}

static bool is_ascii_alnum(uint32_t cp) {
    return (cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z');
}

static int32_t hex_value(uint8_t c) {
    if (c >= '0' && c <= '9') {
        return (int32_t)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (int32_t)(c - 'a') + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return (int32_t)(c - 'A') + 10;
    }
    return -1;
}

static bool parse_hex_byte(Parser* p, uint8_t* out) {
    if (p->i + 2 > p->pat.len) {
        return false;
    }
    int32_t hi = hex_value(p->pat.ptr[p->i]);
    int32_t lo = hex_value(p->pat.ptr[p->i + 1]);
    if (hi < 0 || lo < 0) {
        return false;
    }
    *out = u8_from_u32((uint32_t)hi * 16U + (uint32_t)lo);
    p->i += 2;
    return true;
}

static bool simple_escape_value(uint32_t cp, uint32_t* out) {
    switch (cp) {
    case 'n':
        *out = '\n';
        return true;
    case 't':
        *out = '\t';
        return true;
    case 'r':
        *out = '\r';
        return true;
    case 'f':
        *out = '\f';
        return true;
    case 'v':
        *out = '\v';
        return true;
    default:
        return false;
    }
}

typedef struct {
    uint32_t cp;
    bool is_set;
} ClassItem;

static ExecStatus parse_class_item(Parser* p, HeapBuf* tmp, ClassItem* item) {
    uint64_t start = p->i;
    TextToken t = { 0 };
    bool ok = utf8_decode_next(p->pat, p->i, &t);
    assert(ok);
    (void)ok;
    p->i += t.byte_len;
    item->is_set = false;
    if (t.is_raw_byte) {
        return fail(p, REGEX_ERR_RAW_IN_CLASS, start);
    }
    if (t.codepoint != '\\') {
        item->cp = t.codepoint;
        return STATUS_OK;
    }
    if (p->i >= p->pat.len) {
        return fail(p, REGEX_ERR_TRAILING_BACKSLASH, start);
    }
    TextToken e = { 0 };
    ok = utf8_decode_next(p->pat, p->i, &e);
    assert(ok);
    (void)ok;
    p->i += e.byte_len;
    if (e.is_raw_byte) {
        return fail(p, REGEX_ERR_RAW_IN_CLASS, start);
    }
    if (is_shorthand_letter(e.codepoint)) {
        item->is_set = true;
        return push_shorthand(tmp, u8_from_u32(e.codepoint));
    }
    if (simple_escape_value(e.codepoint, &item->cp)) {
        return STATUS_OK;
    }
    if (e.codepoint == 'x') {
        uint8_t byte = 0;
        if (!parse_hex_byte(p, &byte)) {
            return fail(p, REGEX_ERR_BAD_ESCAPE, start);
        }
        if (byte >= 0x80U) {
            return fail(p, REGEX_ERR_RAW_IN_CLASS, start);
        }
        item->cp = byte;
        return STATUS_OK;
    }
    if (is_ascii_alnum(e.codepoint)) {
        return fail(p, REGEX_ERR_BAD_ESCAPE, start);
    }
    item->cp = e.codepoint;
    return STATUS_OK;
}

static bool class_range_follows(const Parser* p) {
    if (p->i + 1 >= p->pat.len || p->pat.ptr[p->i] != '-') {
        return false;
    }
    return p->pat.ptr[p->i + 1] != ']';
}

static ExecStatus parse_class_body(Parser* p, uint64_t at, HeapBuf* tmp, bool* negate) {
    *negate = false;
    if (p->i < p->pat.len && p->pat.ptr[p->i] == '^') {
        *negate = true;
        p->i += 1;
    }
    bool first = true;
    for (;;) {
        if (p->i >= p->pat.len) {
            return fail(p, REGEX_ERR_UNCLOSED_CLASS, at);
        }
        if (p->pat.ptr[p->i] == ']' && !first) {
            p->i += 1;
            return STATUS_OK;
        }
        first = false;
        uint64_t item_off = p->i;
        ClassItem lo = { 0 };
        ExecStatus st = parse_class_item(p, tmp, &lo);
        if (st != STATUS_OK) {
            return st;
        }
        if (lo.is_set) {
            continue;
        }
        uint32_t hi_cp = lo.cp;
        if (class_range_follows(p)) {
            p->i += 1;
            ClassItem hi = { 0 };
            st = parse_class_item(p, tmp, &hi);
            if (st != STATUS_OK) {
                return st;
            }
            if (hi.is_set || hi.cp < lo.cp) {
                return fail(p, REGEX_ERR_BAD_RANGE, item_off);
            }
            hi_cp = hi.cp;
        }
        st = ranges_push(tmp, lo.cp, hi_cp);
        if (st != STATUS_OK) {
            return st;
        }
    }
}

static ExecStatus parse_class(Parser* p, uint64_t at, uint32_t* out_atom) {
    HeapBuf tmp;
    heap_buf_init(&tmp);
    bool negate = false;
    ExecStatus st = parse_class_body(p, at, &tmp, &negate);
    if (st == STATUS_OK) {
        st = finish_class(p, &tmp, negate, out_atom);
    }
    heap_buf_destroy(&tmp);
    return st;
}

static ExecStatus shorthand_atom(Parser* p, uint8_t letter, uint32_t* out_atom) {
    HeapBuf tmp;
    heap_buf_init(&tmp);
    ExecStatus st = push_shorthand(&tmp, letter);
    if (st == STATUS_OK) {
        st = finish_class(p, &tmp, false, out_atom);
    }
    heap_buf_destroy(&tmp);
    return st;
}

static ExecStatus assert_atom(Parser* p, RxAssertKind kind, uint32_t* out_atom) {
    ExecStatus st = make_node(p, RXN_ASSERT, 0, 0, out_atom);
    if (st != STATUS_OK) {
        return st;
    }
    RxNode* nodes = (RxNode*)(void*)p->ast->nodes.data;
    nodes[*out_atom].flag = kind;
    return STATUS_OK;
}

static ExecStatus parse_escape(Parser* p, uint64_t at, uint32_t* out_atom) {
    if (p->i >= p->pat.len) {
        return fail(p, REGEX_ERR_TRAILING_BACKSLASH, at);
    }
    TextToken e = { 0 };
    bool ok = utf8_decode_next(p->pat, p->i, &e);
    assert(ok);
    (void)ok;
    p->i += e.byte_len;
    if (e.is_raw_byte) {
        return make_node(p, RXN_RAW, e.raw_byte, 0, out_atom);
    }
    uint32_t cp = e.codepoint;
    if (is_shorthand_letter(cp)) {
        return shorthand_atom(p, u8_from_u32(cp), out_atom);
    }
    if (cp == 'b') {
        return assert_atom(p, RXA_WORD, out_atom);
    }
    if (cp == 'B') {
        return assert_atom(p, RXA_NOT_WORD, out_atom);
    }
    uint32_t simple = 0;
    if (simple_escape_value(cp, &simple)) {
        return make_node(p, RXN_CHAR, simple, 0, out_atom);
    }
    if (cp == 'x') {
        uint8_t byte = 0;
        if (!parse_hex_byte(p, &byte)) {
            return fail(p, REGEX_ERR_BAD_ESCAPE, at);
        }
        return make_node(p, byte >= 0x80U ? RXN_RAW : RXN_CHAR, byte, 0, out_atom);
    }
    if (is_ascii_alnum(cp)) {
        return fail(p, REGEX_ERR_BAD_ESCAPE, at);
    }
    return make_node(p, RXN_CHAR, cp, 0, out_atom);
}

static Braces scan_braces(const Parser* p) {
    Braces b = { .syntax_ok = false, .too_large = false, .min = 0, .max = 0, .next = p->i };
    uint64_t i = p->i + 1;
    uint32_t lo = 0;
    uint32_t hi = 0;
    uint32_t digits = 0;
    bool large = false;
    while (i < p->pat.len && p->pat.ptr[i] >= '0' && p->pat.ptr[i] <= '9') {
        lo = min_u32(lo * 10U + (uint32_t)(p->pat.ptr[i] - '0'), 100000U);
        digits += 1;
        i += 1;
    }
    if (digits == 0 || i >= p->pat.len) {
        return b;
    }
    bool open_ended = false;
    uint32_t hi_digits = 0;
    bool has_comma = p->pat.ptr[i] == ',';
    if (has_comma) {
        i += 1;
        while (i < p->pat.len && p->pat.ptr[i] >= '0' && p->pat.ptr[i] <= '9') {
            hi = min_u32(hi * 10U + (uint32_t)(p->pat.ptr[i] - '0'), 100000U);
            hi_digits += 1;
            i += 1;
        }
        open_ended = hi_digits == 0;
    } else {
        hi = lo;
    }
    if (i >= p->pat.len || p->pat.ptr[i] != '}') {
        return b;
    }
    large = lo > REGEX_MAX_REPEAT || (!open_ended && hi > REGEX_MAX_REPEAT);
    b.syntax_ok = true;
    b.too_large = large;
    b.next = i + 1;
    if (!large) {
        b.min = u16_from_u32(lo);
        b.max = open_ended ? RX_REPEAT_INF : u16_from_u32(hi);
    }
    return b;
}

static ExecStatus wrap_repeat(
    Parser* p,
    uint32_t* atom,
    uint16_t min,
    uint16_t max,
    bool greedy
) {
    uint32_t rep = 0;
    ExecStatus st = make_node(p, RXN_REPEAT, *atom, 0, &rep);
    if (st != STATUS_OK) {
        return st;
    }
    RxNode* nodes = (RxNode*)(void*)p->ast->nodes.data;
    nodes[rep].min = min;
    nodes[rep].max = max;
    nodes[rep].flag = greedy ? 1U : 0U;
    *atom = rep;
    return STATUS_OK;
}

static ExecStatus apply_quantifier(Parser* p, uint32_t* atom) {
    if (p->i >= p->pat.len) {
        return STATUS_OK;
    }
    uint64_t at = p->i;
    uint8_t c = p->pat.ptr[p->i];
    uint16_t min = 0;
    uint16_t max = 0;
    if (c == '*') {
        max = RX_REPEAT_INF;
        p->i += 1;
    } else if (c == '+') {
        min = 1;
        max = RX_REPEAT_INF;
        p->i += 1;
    } else if (c == '?') {
        max = 1;
        p->i += 1;
    } else if (c == '{') {
        Braces b = scan_braces(p);
        if (!b.syntax_ok) {
            return STATUS_OK;
        }
        if (b.too_large) {
            return fail(p, REGEX_ERR_REPEAT_TOO_LARGE, at);
        }
        if (b.max != RX_REPEAT_INF && b.max < b.min) {
            return fail(p, REGEX_ERR_BAD_REPEAT, at);
        }
        min = b.min;
        max = b.max;
        p->i = b.next;
    } else {
        return STATUS_OK;
    }
    bool greedy = true;
    if (p->i < p->pat.len && p->pat.ptr[p->i] == '?') {
        greedy = false;
        p->i += 1;
    }
    return wrap_repeat(p, atom, min, max, greedy);
}

static uint32_t finish_cat(uint32_t cat) {
    return cat == RX_NONE ? RX_EMPTY_NODE : cat;
}

static ExecStatus join(Parser* p, RxNodeKind kind, uint32_t lhs, uint32_t rhs, uint32_t* out) {
    if (lhs == RX_NONE) {
        *out = rhs;
        return STATUS_OK;
    }
    return make_node(p, kind, lhs, rhs, out);
}

static ExecStatus finish_frame(Parser* p, const Frame* f, uint32_t* out) {
    return join(p, RXN_ALT, f->alt, finish_cat(f->cat), out);
}

static ExecStatus open_group(Parser* p, uint64_t at) {
    if (p->depth >= REGEX_MAX_NEST) {
        return fail(p, REGEX_ERR_NESTING, at);
    }
    bool capturing = true;
    if (p->i < p->pat.len && p->pat.ptr[p->i] == '?') {
        if (p->i + 1 >= p->pat.len || p->pat.ptr[p->i + 1] != ':') {
            return fail(p, REGEX_ERR_BAD_GROUP_SYNTAX, at);
        }
        capturing = false;
        p->i += 2;
    }
    uint32_t slot = 0;
    if (capturing) {
        if (p->ast->group_count + 1 >= REGEX_MAX_GROUPS) {
            return fail(p, REGEX_ERR_TOO_MANY_GROUPS, at);
        }
        p->ast->group_count += 1;
        slot = p->ast->group_count;
    }
    p->depth += 1;
    p->stack[p->depth] = (Frame){
        .alt = RX_NONE,
        .cat = RX_NONE,
        .slot = slot,
        .open_off = at,
        .capturing = capturing,
    };
    return STATUS_OK;
}

static ExecStatus close_group(Parser* p, uint64_t at, uint32_t* out_atom) {
    if (p->depth == 0) {
        return fail(p, REGEX_ERR_UNMATCHED_PAREN, at);
    }
    Frame f = p->stack[p->depth];
    p->depth -= 1;
    uint32_t body = 0;
    ExecStatus st = finish_frame(p, &f, &body);
    if (st != STATUS_OK) {
        return st;
    }
    if (!f.capturing) {
        return make_node(p, RXN_GROUP, body, 0, out_atom);
    }
    st = make_node(p, RXN_GROUP, body, f.slot, out_atom);
    if (st != STATUS_OK) {
        return st;
    }
    RxNode* nodes = (RxNode*)(void*)p->ast->nodes.data;
    nodes[*out_atom].flag = 1;
    return STATUS_OK;
}

static ExecStatus alternate(Parser* p) {
    Frame* f = &p->stack[p->depth];
    ExecStatus st = join(p, RXN_ALT, f->alt, finish_cat(f->cat), &f->alt);
    f->cat = RX_NONE;
    return st;
}

static ExecStatus parse_atom(Parser* p, TextToken t, uint64_t at, uint32_t* atom) {
    if (t.is_raw_byte) {
        return make_node(p, RXN_RAW, t.raw_byte, 0, atom);
    }
    switch (t.codepoint) {
    case '(':
        return open_group(p, at);
    case ')':
        return close_group(p, at, atom);
    case '|':
        return alternate(p);
    case '*':
    case '+':
    case '?':
        return fail(p, REGEX_ERR_NOTHING_TO_REPEAT, at);
    case '{': {
        p->i = at;
        Braces b = scan_braces(p);
        p->i = at + 1;
        if (b.syntax_ok) {
            return fail(p, REGEX_ERR_NOTHING_TO_REPEAT, at);
        }
        return make_node(p, RXN_CHAR, '{', 0, atom);
    }
    case '[':
        return parse_class(p, at, atom);
    case '.':
        return make_node(p, RXN_ANY, 0, 0, atom);
    case '^':
        return assert_atom(p, RXA_BOL, atom);
    case '$':
        return assert_atom(p, RXA_EOL, atom);
    case '\\':
        return parse_escape(p, at, atom);
    default:
        return make_node(p, RXN_CHAR, t.codepoint, 0, atom);
    }
}

static ExecStatus append_atom(Parser* p, uint32_t atom) {
    Frame* f = &p->stack[p->depth];
    return join(p, RXN_CAT, f->cat, atom, &f->cat);
}

ExecStatus rx_parse(RxAst* ast, ByteSlice pat, RegexError* err) {
    assert(ast != nullptr);
    assert(err != nullptr);
    *err = (RegexError){ .kind = REGEX_ERR_NONE, .offset = 0 };
    Parser local = { .pat = pat, .i = 0, .ast = ast, .err = err, .depth = 0 };
    Parser* p = &local;
    if (pat.len > REGEX_MAX_PATTERN) {
        return fail(p, REGEX_ERR_TOO_LONG, 0);
    }
    p->stack[0] = (Frame){ .alt = RX_NONE, .cat = RX_NONE, .slot = 0, .open_off = 0 };
    uint32_t empty = 0;
    ExecStatus st = make_node(p, RXN_EMPTY, 0, 0, &empty);
    if (st != STATUS_OK) {
        return st;
    }
    assert(empty == RX_EMPTY_NODE);
    while (p->i < pat.len) {
        TextToken t = { 0 };
        bool ok = utf8_decode_next(pat, p->i, &t);
        assert(ok);
        (void)ok;
        uint64_t at = p->i;
        p->i += t.byte_len;
        uint32_t atom = RX_NONE;
        st = parse_atom(p, t, at, &atom);
        if (st != STATUS_OK) {
            return st;
        }
        if (atom == RX_NONE) {
            continue;
        }
        st = apply_quantifier(p, &atom);
        if (st == STATUS_OK) {
            st = append_atom(p, atom);
        }
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (p->depth > 0) {
        return fail(p, REGEX_ERR_UNCLOSED_GROUP, p->stack[p->depth].open_off);
    }
    return finish_frame(p, &p->stack[0], &ast->root);
}
