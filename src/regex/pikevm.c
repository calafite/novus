#include "regex/regex.h"

#include "buffer/piece_tree.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "regex/regex_internal.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t STACK_EXPLORE = UINT32_MAX;
constexpr uint32_t DEADLINE_CHECK_MASK = 63;

typedef enum : uint8_t {
    LOAD_NONE = 0,
    LOAD_FORWARD,
    LOAD_BACKWARD,
} LoadKind;

typedef struct {
    const PieceTree* tree;
    NodeId root;
    uint64_t total;
    PieceCursor cur;
    ByteSlice chunk;
    uint64_t base;
    LoadKind loaded;
} Reader;

typedef struct {
    uint32_t cp;
    uint8_t len;
    bool raw;
    uint8_t first;
    uint8_t last;
} Tok;

typedef struct {
    bool has_prev;
    bool has_next;
    uint8_t prev;
    uint8_t next;
} Ctx;

typedef struct {
    uint32_t pc;
    uint32_t slot;
    uint64_t val;
} StackEnt;

typedef enum : uint8_t {
    SKIP_FOUND = 0,
    SKIP_NONE,
    SKIP_BUDGET,
} SkipResult;

static void reader_init(Reader* r, RegexText text) {
    r->tree = text.tree;
    r->root = text.root;
    r->total = piece_tree_total_bytes(text.tree, text.root);
    r->chunk = slice_empty();
    r->base = 0;
    r->loaded = LOAD_NONE;
}

static uint32_t read_window(const Reader* r, uint64_t pos, uint32_t n, uint8_t* out) {
    if (pos >= r->total) {
        return 0;
    }
    PieceCursor cur;
    piece_cursor_seek(&cur, r->tree, r->root, pos);
    ByteSlice chunk = slice_empty();
    uint32_t got = 0;
    while (got < n && piece_cursor_next_chunk(&cur, &chunk)) {
        uint32_t take = u32_from_u64(min_u64(chunk.len, (uint64_t)(n - got)));
        core_memcpy(out + got, chunk.ptr, take);
        got += take;
    }
    return got;
}

static void load_forward(Reader* r, uint64_t pos) {
    assert(pos < r->total);
    if (r->loaded != LOAD_NONE && pos >= r->base && pos - r->base < r->chunk.len) {
        return;
    }
    bool ok = false;
    if (r->loaded == LOAD_FORWARD && r->cur.pos == pos) {
        ok = piece_cursor_next_chunk(&r->cur, &r->chunk);
    } else {
        piece_cursor_seek(&r->cur, r->tree, r->root, pos);
        ok = piece_cursor_next_chunk(&r->cur, &r->chunk);
    }
    assert(ok);
    (void)ok;
    r->base = pos;
    r->loaded = LOAD_FORWARD;
}

static void load_backward(Reader* r, uint64_t pos) {
    assert(pos > 0 && pos <= r->total);
    if (r->loaded != LOAD_NONE && pos > r->base && pos - r->base <= r->chunk.len) {
        return;
    }
    bool ok = false;
    if (r->loaded == LOAD_BACKWARD && r->cur.pos == pos) {
        ok = piece_cursor_prev_chunk(&r->cur, &r->chunk);
    } else {
        piece_cursor_seek(&r->cur, r->tree, r->root, pos);
        ok = piece_cursor_prev_chunk(&r->cur, &r->chunk);
    }
    assert(ok);
    (void)ok;
    r->base = pos - r->chunk.len;
    r->loaded = LOAD_BACKWARD;
}

static Tok make_tok(const TextToken* tt, ByteSlice src, uint64_t start) {
    return (Tok){
        .cp = tt->is_raw_byte ? (uint32_t)tt->raw_byte : tt->codepoint,
        .len = tt->byte_len,
        .raw = tt->is_raw_byte,
        .first = src.ptr[start],
        .last = src.ptr[start + tt->byte_len - 1U],
    };
}

static Tok decode_forward(Reader* r, uint64_t pos) {
    load_forward(r, pos);
    uint64_t off = pos - r->base;
    uint64_t avail = r->chunk.len - off;
    ByteSlice src = r->chunk;
    uint8_t win[4] = { 0 };
    if (avail < 4 && pos + avail < r->total) {
        uint32_t n = read_window(r, pos, 4, win);
        src = slice_from_parts(win, n);
        off = 0;
    }
    TextToken tt = { 0 };
    bool ok = utf8_decode_next(src, off, &tt);
    assert(ok);
    (void)ok;
    return make_tok(&tt, src, off);
}

static Tok decode_backward(Reader* r, uint64_t pos) {
    load_backward(r, pos);
    uint64_t off = pos - r->base;
    ByteSlice src = r->chunk;
    uint8_t win[4] = { 0 };
    if (off < 4 && r->base > 0) {
        uint64_t start = pos > 4 ? pos - 4 : 0;
        uint32_t n = read_window(r, start, u32_from_u64(pos - start), win);
        src = slice_from_parts(win, n);
        off = n;
    }
    TextToken tt = { 0 };
    bool ok = utf8_decode_prev(src, off, &tt);
    assert(ok);
    (void)ok;
    return make_tok(&tt, src, off - tt.byte_len);
}

uint8_t rx_token_len_at(RegexText text, uint64_t pos) {
    Reader r;
    reader_init(&r, text);
    if (pos >= r.total) {
        return 0;
    }
    return decode_forward(&r, pos).len;
}

static Ctx fetch_ctx(const Reader* r, uint64_t pos) {
    Ctx c = { .has_prev = false, .has_next = false, .prev = 0, .next = 0 };
    uint8_t b = 0;
    if (pos > 0 && read_window(r, pos - 1, 1, &b) == 1) {
        c.has_prev = true;
        c.prev = b;
    }
    if (pos < r->total && read_window(r, pos, 1, &b) == 1) {
        c.has_next = true;
        c.next = b;
    }
    return c;
}

static bool assertion_holds(uint8_t kind, const Ctx* c) {
    bool prev_word = c->has_prev && rx_is_word_byte(c->prev);
    bool next_word = c->has_next && rx_is_word_byte(c->next);
    switch ((RxAssertKind)kind) {
    case RXA_BOL:
        return !c->has_prev || c->prev == '\n';
    case RXA_EOL:
        return !c->has_next || c->next == '\n';
    case RXA_WORD:
        return prev_word != next_word;
    case RXA_NOT_WORD:
        return prev_word == next_word;
    }
    return false;
}

static bool token_matches(const Regex* re, const RxInst* in, const Tok* t) {
    switch ((RxOp)in->op) {
    case RXOP_CHAR:
        return !t->raw && t->cp == in->x;
    case RXOP_RAW:
        return t->raw && t->cp == in->x;
    case RXOP_ANY:
        return t->raw || t->cp != '\n';
    case RXOP_CLASS:
        return !t->raw && rx_class_has(re, in->x, t->cp);
    case RXOP_SPLIT:
    case RXOP_JMP:
    case RXOP_SAVE:
    case RXOP_ASSERT:
    case RXOP_MATCH:
        return false;
    }
    return false;
}

static uint64_t* words(HeapBuf* b) {
    return (uint64_t*)(void*)b->data;
}

static const RxInst* program_for(const RegexSearch* s) {
    if (s->dir == REGEX_DIR_BACKWARD) {
        return rx_prog_insts(&s->re->rev);
    }
    return rx_prog_insts(&s->re->fwd);
}

static void next_generation(RegexSearch* s) {
    s->gen += 1;
    if (s->gen == 0) {
        core_memset(s->marks.data, 0, s->marks.len);
        s->gen = 1;
    }
}

static void push_pending(RegexSearch* s, uint32_t pc, const uint64_t* caps) {
    uint64_t* slot = words(&s->pend) + (uint64_t)s->pend_count * s->stride;
    slot[0] = pc;
    core_memcpy(slot + 1, caps, (uint64_t)s->slots * sizeof(uint64_t));
    s->pend_count += 1;
}

static uint32_t run_closure(RegexSearch* s, const RxInst* prog, const Ctx* ctx, uint64_t pos) {
    next_generation(s);
    uint32_t* marks = (uint32_t*)(void*)s->marks.data;
    StackEnt* stack = (StackEnt*)(void*)s->stack.data;
    uint64_t* pend = words(&s->pend);
    uint64_t* live = words(&s->live);
    uint64_t* cur = s->scratch;
    uint32_t live_count = 0;
    for (uint32_t t = 0; t < s->pend_count; t += 1) {
        const uint64_t* th = pend + (uint64_t)t * s->stride;
        core_memcpy(cur, th + 1, (uint64_t)s->slots * sizeof(uint64_t));
        uint32_t sp = 0;
        stack[sp] = (StackEnt){ .pc = u32_from_u64(th[0]), .slot = STACK_EXPLORE, .val = 0 };
        sp += 1;
        while (sp > 0) {
            sp -= 1;
            StackEnt e = stack[sp];
            if (e.slot != STACK_EXPLORE) {
                cur[e.slot] = e.val;
                continue;
            }
            uint32_t pc = e.pc;
            bool go = true;
            while (go) {
                if (marks[pc] == s->gen) {
                    break;
                }
                marks[pc] = s->gen;
                const RxInst* in = &prog[pc];
                switch ((RxOp)in->op) {
                case RXOP_JMP:
                    pc = in->x;
                    break;
                case RXOP_SPLIT:
                    stack[sp] = (StackEnt){ .pc = in->y, .slot = STACK_EXPLORE, .val = 0 };
                    sp += 1;
                    pc = in->x;
                    break;
                case RXOP_SAVE:
                    stack[sp] = (StackEnt){ .pc = 0, .slot = in->x, .val = cur[in->x] };
                    sp += 1;
                    cur[in->x] = pos;
                    pc += 1;
                    break;
                case RXOP_ASSERT:
                    if (assertion_holds(u8_from_u32(in->x), ctx)) {
                        pc += 1;
                    } else {
                        go = false;
                    }
                    break;
                case RXOP_CHAR:
                case RXOP_RAW:
                case RXOP_ANY:
                case RXOP_CLASS:
                case RXOP_MATCH: {
                    uint64_t* dst = live + (uint64_t)live_count * s->stride;
                    dst[0] = pc;
                    core_memcpy(dst + 1, cur, (uint64_t)s->slots * sizeof(uint64_t));
                    live_count += 1;
                    go = false;
                    break;
                }
                }
            }
        }
    }
    return live_count;
}

static void advance_threads(
    RegexSearch* s,
    const RxInst* prog,
    uint32_t live_count,
    uint64_t pos,
    const Tok* tok,
    bool consumable
) {
    const uint64_t* live = words(&s->live);
    s->pend_count = 0;
    for (uint32_t i = 0; i < live_count; i += 1) {
        const uint64_t* th = live + (uint64_t)i * s->stride;
        uint32_t pc = u32_from_u64(th[0]);
        const RxInst* in = &prog[pc];
        if (in->op == RXOP_MATCH) {
            if (s->must_end == REGEX_NO_POS || s->must_end == pos) {
                s->matched = true;
                core_memcpy(s->best, th + 1, (uint64_t)s->slots * sizeof(uint64_t));
                return;
            }
            continue;
        }
        if (consumable && token_matches(s->re, in, tok)) {
            push_pending(s, pc + 1, th + 1);
        }
    }
}

static bool budget_hit(RegexBudget budget, uint64_t spent, uint32_t iters) {
    if (spent >= budget.max_bytes) {
        return true;
    }
    return budget.deadline_ns != 0 && (iters & DEADLINE_CHECK_MASK) == 0
        && fs_monotonic_ns() >= budget.deadline_ns;
}

static bool prefix_fits(const Reader* r, const Regex* re, uint64_t q) {
    uint64_t off = q - r->base;
    uint64_t n = min_u64(r->chunk.len - off, (uint64_t)re->prefix_len);
    for (uint64_t i = 0; i < n; i += 1) {
        if (r->chunk.ptr[off + i] != re->prefix[i]) {
            return false;
        }
    }
    return true;
}

static SkipResult skip_to_prefix(
    RegexSearch* s,
    Reader* r,
    RegexBudget budget,
    uint64_t* spent
) {
    while (s->pos < s->bound) {
        load_forward(r, s->pos);
        uint64_t off = s->pos - r->base;
        uint64_t end_off = min_u64(r->chunk.len, s->bound - r->base);
        ByteSlice hay = slice_sub(r->chunk, off, end_off);
        uint64_t idx = 0;
        if (slice_find_byte(hay, s->re->prefix[0], &idx)) {
            uint64_t q = s->pos + idx;
            *spent += idx;
            s->pos = q;
            if (prefix_fits(r, s->re, q)) {
                return SKIP_FOUND;
            }
            s->pos = q + 1;
            *spent += 1;
        } else {
            *spent += hay.len;
            s->pos += hay.len;
        }
        if (budget_hit(budget, *spent, 0)) {
            return SKIP_BUDGET;
        }
    }
    return SKIP_NONE;
}

static void fill_result(RegexSearch* s) {
    s->result = (RegexMatch){ 0 };
    for (uint32_t g = 0; g < s->re->group_count; g += 1) {
        uint64_t a = s->best[2U * g];
        uint64_t b = s->best[2U * g + 1U];
        bool set = a != REGEX_NO_POS && b != REGEX_NO_POS;
        s->result.group[g] = (RegexSpan){ .start = set ? a : 0, .end = set ? b : 0, .set = set };
    }
}

static void clear_run(RegexSearch* s) {
    s->pend_count = 0;
    s->matched = false;
    s->started = false;
    s->anchored = false;
    s->must_end = REGEX_NO_POS;
    for (uint32_t i = 0; i < REGEX_SLOT_COUNT; i += 1) {
        s->best[i] = REGEX_NO_POS;
    }
}

static void begin_recapture(RegexSearch* s) {
    s->found_end = s->best[0];
    s->found_start = s->best[1];
    clear_run(s);
    s->phase = REGEX_PHASE_RECAPTURE;
    s->dir = REGEX_DIR_FORWARD;
    s->pos = s->found_start;
    s->bound = s->found_end;
    s->must_end = s->found_end;
    s->anchored = true;
}

static RegexStep finish(RegexSearch* s, bool found) {
    s->finished = true;
    s->phase = REGEX_PHASE_DONE;
    s->matched = found;
    return found ? REGEX_STEP_FOUND : REGEX_STEP_NOT_FOUND;
}

typedef struct {
    Reader reader;
    Ctx ctx;
    uint64_t spent;
    uint32_t iters;
} Run;

typedef enum : uint8_t {
    POS_CONTINUE = 0,
    POS_DONE,
    POS_RECAPTURE,
    POS_BUDGET,
} PosOutcome;

static PosOutcome step_position(RegexSearch* s, Run* run, RegexBudget budget) {
    Reader* r = &run->reader;
    bool forward = s->dir == REGEX_DIR_FORWARD;
    if (forward && !s->anchored && !s->matched && s->pend_count == 0 && s->re->prefix_len > 0) {
        SkipResult sk = skip_to_prefix(s, r, budget, &run->spent);
        if (sk == SKIP_NONE) {
            return POS_DONE;
        }
        run->ctx = fetch_ctx(r, s->pos);
        if (sk == SKIP_BUDGET) {
            return POS_BUDGET;
        }
    }
    uint64_t pos = s->pos;
    bool have_tok = forward ? pos < r->total : pos > 0;
    Tok tok = { 0 };
    bool consumable = false;
    if (have_tok) {
        tok = forward ? decode_forward(r, pos) : decode_backward(r, pos);
        consumable = forward ? pos + tok.len <= s->bound : pos - tok.len >= s->bound;
        if (forward) {
            run->ctx.has_next = true;
            run->ctx.next = tok.first;
        } else {
            run->ctx.has_prev = true;
            run->ctx.prev = tok.last;
        }
    } else if (forward) {
        run->ctx.has_next = false;
    } else {
        run->ctx.has_prev = false;
    }
    const RxInst* prog = program_for(s);
    if (!s->matched && (!s->anchored || !s->started)) {
        uint64_t* start = words(&s->pend) + (uint64_t)s->pend_count * s->stride;
        start[0] = 0;
        for (uint32_t i = 0; i < s->slots; i += 1) {
            start[1 + i] = REGEX_NO_POS;
        }
        s->pend_count += 1;
    }
    s->started = true;
    uint32_t live_count = run_closure(s, prog, &run->ctx, pos);
    advance_threads(s, prog, live_count, pos, &tok, consumable);
    if (!consumable) {
        return POS_DONE;
    }
    run->spent += tok.len;
    if (forward) {
        s->pos = pos + tok.len;
        run->ctx.has_prev = true;
        run->ctx.prev = tok.last;
    } else {
        s->pos = pos - tok.len;
        run->ctx.has_next = true;
        run->ctx.next = tok.first;
    }
    if (s->pend_count == 0 && (s->matched || s->anchored)) {
        return POS_DONE;
    }
    run->iters += 1;
    return budget_hit(budget, run->spent, run->iters) ? POS_BUDGET : POS_CONTINUE;
}

static RegexStep conclude(RegexSearch* s) {
    if (s->phase == REGEX_PHASE_RECAPTURE) {
        assert(s->matched);
        fill_result(s);
        return finish(s, s->matched);
    }
    if (!s->matched) {
        return finish(s, false);
    }
    if (s->dir == REGEX_DIR_FORWARD) {
        fill_result(s);
        return finish(s, true);
    }
    return REGEX_STEP_MORE;
}

static bool range_is_empty(const RegexSearch* s) {
    if (s->dir == REGEX_DIR_FORWARD) {
        return s->pos > s->bound;
    }
    return s->pos < s->bound;
}

RegexStep regex_search_step(RegexSearch* s, RegexText text, RegexBudget budget) {
    assert(s != nullptr);
    if (s->finished) {
        return s->matched ? REGEX_STEP_FOUND : REGEX_STEP_NOT_FOUND;
    }
    Run run = { .spent = 0, .iters = 0 };
    reader_init(&run.reader, text);
    uint64_t total = run.reader.total;
    s->pos = min_u64(s->pos, total);
    s->bound = min_u64(s->bound, total);
    if (range_is_empty(s)) {
        return finish(s, false);
    }
    run.ctx = fetch_ctx(&run.reader, s->pos);
    for (;;) {
        PosOutcome oc = step_position(s, &run, budget);
        if (oc == POS_BUDGET) {
            return REGEX_STEP_MORE;
        }
        if (oc == POS_CONTINUE) {
            continue;
        }
        RegexStep result = conclude(s);
        if (result != REGEX_STEP_MORE) {
            return result;
        }
        begin_recapture(s);
        run.ctx = fetch_ctx(&run.reader, s->pos);
    }
}

RegexMatch regex_search_match(const RegexSearch* s) {
    assert(s->finished && s->matched);
    return s->result;
}

static ExecStatus alloc_arrays(RegexSearch* s) {
    uint64_t cap = (uint64_t)s->thread_cap + 1U;
    uint64_t thread_bytes = cap * (uint64_t)s->stride * (uint64_t)sizeof(uint64_t);
    ExecStatus st = heap_buf_resize(&s->pend, thread_bytes);
    if (st != STATUS_OK) {
        return st;
    }
    st = heap_buf_resize(&s->live, thread_bytes);
    if (st != STATUS_OK) {
        return st;
    }
    st = heap_buf_resize(&s->marks, (uint64_t)s->thread_cap * (uint64_t)sizeof(uint32_t));
    if (st != STATUS_OK) {
        return st;
    }
    core_memset(s->marks.data, 0, s->marks.len);
    return heap_buf_resize(
        &s->stack, ((uint64_t)s->thread_cap * 2U + 2U) * (uint64_t)sizeof(StackEnt)
    );
}

void regex_search_reset(RegexSearch* s, RegexDir dir, uint64_t from, uint64_t bound) {
    clear_run(s);
    s->dir = dir;
    s->phase = REGEX_PHASE_MAIN;
    s->pos = from;
    s->bound = bound;
    s->finished = false;
}

ExecStatus regex_search_init(
    RegexSearch* s,
    const Regex* re,
    RegexDir dir,
    uint64_t from,
    uint64_t bound
) {
    assert(s != nullptr);
    assert(re != nullptr);
    *s = (RegexSearch){ .re = re };
    heap_buf_init(&s->pend);
    heap_buf_init(&s->live);
    heap_buf_init(&s->marks);
    heap_buf_init(&s->stack);
    s->thread_cap = max_u32(re->fwd_len, re->rev_len);
    s->slots = 2U * re->group_count;
    s->stride = 1U + s->slots;
    ExecStatus st = alloc_arrays(s);
    if (st != STATUS_OK) {
        regex_search_destroy(s);
        return st;
    }
    regex_search_reset(s, dir, from, bound);
    return STATUS_OK;
}

void regex_search_destroy(RegexSearch* s) {
    heap_buf_destroy(&s->pend);
    heap_buf_destroy(&s->live);
    heap_buf_destroy(&s->marks);
    heap_buf_destroy(&s->stack);
    s->re = nullptr;
}
