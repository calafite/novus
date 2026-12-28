/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-28
 */
#include "../unit/regex_test_util.h"
#include "../unit/test_harness.h"
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "regex/regex.h"
#include "text/utf8.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

constexpr uint32_t FUZZ_SEEDS = 6;
constexpr uint32_t FUZZ_CASES_PER_SEED = 500;
constexpr uint32_t GEN_MAX_PAT = 400;
constexpr uint32_t GEN_MAX_CODE = 600;
constexpr uint32_t GEN_MAX_FRAGS = 10;
constexpr uint32_t TEXT_MAX = 40;
constexpr uint32_t REF_NONE = UINT32_MAX;

typedef enum : uint8_t {
    R_CHAR = 0,
    R_RAW,
    R_ANY,
    R_CLASS,
    R_SPLIT,
    R_JMP,
    R_SAVE,
    R_ASSERT,
    R_MATCH,
} RefOp;

typedef struct {
    uint8_t op;
    int32_t x;
    int32_t y;
} RefInst;

typedef enum : uint8_t {
    KIND_ATOM = 0,
    KIND_SEQ,
    KIND_ALT,
} FragKind;

typedef struct {
    uint8_t pat[GEN_MAX_PAT];
    uint32_t pat_len;
    RefInst fcode[GEN_MAX_CODE];
    uint32_t flen;
    RefInst rcode[GEN_MAX_CODE];
    uint32_t rlen;
    uint32_t gids[10];
    uint32_t gid_count;
    FragKind kind;
} Frag;

typedef struct {
    Frag frags[GEN_MAX_FRAGS];
    uint32_t count;
    uint32_t next_uid;
} Gen;

static uint64_t splitmix64(uint64_t* state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static uint32_t rng_below(uint64_t* rng, uint32_t bound) {
    return (uint32_t)(splitmix64(rng) % bound);
}

static void* zeroed_alloc(ByteBuffer** mem, uint64_t size) {
    *mem = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, mem) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(*mem, size) == STATUS_OK);
    return byte_buffer_mutable_data(*mem);
}

static void put_pat(Frag* f, const char* s) {
    uint32_t n = (uint32_t)strlen(s);
    TEST_ASSERT(f->pat_len + n <= GEN_MAX_PAT);
    memcpy(f->pat + f->pat_len, s, n);
    f->pat_len += n;
}

static void put_inst(RefInst* code, uint32_t* len, RefOp op, int32_t x, int32_t y) {
    TEST_ASSERT(*len < GEN_MAX_CODE);
    code[*len] = (RefInst){ .op = op, .x = x, .y = y };
    *len += 1;
}

static void put_both(Frag* f, RefOp op, int32_t x) {
    put_inst(f->fcode, &f->flen, op, x, 0);
    put_inst(f->rcode, &f->rlen, op, x, 0);
}

static const char* const CLASS_PATS[] = {
    "[ab]",
    "[^ab]",
    "\\d",
    "\\w",
    "\\s",
    "\\D",
    "[a-c\xE6\x97\xA5]",
    "[^\xE6\x97\xA5\n]",
    "\\W",
    "[\xC3\xA9-\xE6\x97\xA5]",
};
constexpr uint32_t CLASS_COUNT = 10;

static bool ref_class(uint32_t id, uint32_t cp) {
    bool digit = cp >= '0' && cp <= '9';
    bool word = digit || (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || cp == '_';
    bool space = cp == ' ' || (cp >= 9 && cp <= 13);
    switch (id) {
    case 0:
        return cp == 'a' || cp == 'b';
    case 1:
        return cp != 'a' && cp != 'b';
    case 2:
        return digit;
    case 3:
        return word;
    case 4:
        return space;
    case 5:
        return !digit;
    case 6:
        return (cp >= 'a' && cp <= 'c') || cp == 0x65E5;
    case 7:
        return cp != 0x65E5 && cp != '\n';
    case 8:
        return !word;
    default:
        return cp >= 0xE9 && cp <= 0x65E5;
    }
}

static void gen_atom(Frag* f, uint64_t* rng) {
    *f = (Frag){ 0 };
    f->kind = KIND_ATOM;
    uint32_t r = rng_below(rng, 22);
    switch (r) {
    case 0:
    case 1:
    case 2:
        put_pat(f, r == 0 ? "a" : (r == 1 ? "b" : "c"));
        put_both(f, R_CHAR, r == 0 ? 'a' : (r == 1 ? 'b' : 'c'));
        break;
    case 3:
        put_pat(f, "a");
        put_both(f, R_CHAR, 'a');
        break;
    case 4:
        put_pat(f, "\xE6\x97\xA5");
        put_both(f, R_CHAR, 0x65E5);
        break;
    case 5:
        put_pat(f, "\xC3\xA9");
        put_both(f, R_CHAR, 0xE9);
        break;
    case 6:
        put_pat(f, "\\x80");
        put_both(f, R_RAW, 0x80);
        break;
    case 7:
        put_pat(f, "\\xE6");
        put_both(f, R_RAW, 0xE6);
        break;
    case 8:
        put_pat(f, "\xFF");
        put_both(f, R_RAW, 0xFF);
        break;
    case 9:
    case 10:
    case 11:
        put_pat(f, ".");
        put_both(f, R_ANY, 0);
        break;
    case 12:
    case 13:
    case 14: {
        uint32_t id = rng_below(rng, CLASS_COUNT);
        put_pat(f, CLASS_PATS[id]);
        put_both(f, R_CLASS, (int32_t)id);
        break;
    }
    case 15:
        put_pat(f, "^");
        put_both(f, R_ASSERT, 0);
        break;
    case 16:
        put_pat(f, "$");
        put_both(f, R_ASSERT, 1);
        break;
    case 17:
        put_pat(f, "\\b");
        put_both(f, R_ASSERT, 2);
        break;
    case 18:
        put_pat(f, "\\B");
        put_both(f, R_ASSERT, 3);
        break;
    case 19:
        put_pat(f, "\\n");
        put_both(f, R_CHAR, '\n');
        break;
    case 20:
        put_pat(f, "1");
        put_both(f, R_CHAR, '1');
        break;
    default:
        put_pat(f, "_");
        put_both(f, R_CHAR, '_');
        break;
    }
}

static void put_wrapped(Frag* dst, const Frag* src, bool need_wrap) {
    if (need_wrap) {
        put_pat(dst, "(?:");
    }
    TEST_ASSERT(dst->pat_len + src->pat_len <= GEN_MAX_PAT);
    memcpy(dst->pat + dst->pat_len, src->pat, src->pat_len);
    dst->pat_len += src->pat_len;
    if (need_wrap) {
        put_pat(dst, ")");
    }
}

static void gen_concat(Frag* a, const Frag* b) {
    Frag out = { 0 };
    put_wrapped(&out, a, a->kind == KIND_ALT);
    put_wrapped(&out, b, b->kind == KIND_ALT);
    memcpy(out.fcode, a->fcode, a->flen * sizeof(RefInst));
    out.flen = a->flen;
    memcpy(out.fcode + out.flen, b->fcode, b->flen * sizeof(RefInst));
    out.flen += b->flen;
    memcpy(out.rcode, b->rcode, b->rlen * sizeof(RefInst));
    out.rlen = b->rlen;
    memcpy(out.rcode + out.rlen, a->rcode, a->rlen * sizeof(RefInst));
    out.rlen += a->rlen;
    memcpy(out.gids, a->gids, a->gid_count * sizeof(uint32_t));
    memcpy(out.gids + a->gid_count, b->gids, b->gid_count * sizeof(uint32_t));
    out.gid_count = a->gid_count + b->gid_count;
    out.kind = KIND_SEQ;
    *a = out;
}

static void gen_alt(Frag* a, const Frag* b) {
    Frag out = { 0 };
    put_wrapped(&out, a, false);
    put_pat(&out, "|");
    put_wrapped(&out, b, false);
    put_inst(out.fcode, &out.flen, R_SPLIT, 1, (int32_t)a->flen + 2);
    memcpy(out.fcode + out.flen, a->fcode, a->flen * sizeof(RefInst));
    out.flen += a->flen;
    put_inst(out.fcode, &out.flen, R_JMP, (int32_t)b->flen + 1, 0);
    memcpy(out.fcode + out.flen, b->fcode, b->flen * sizeof(RefInst));
    out.flen += b->flen;
    put_inst(out.rcode, &out.rlen, R_SPLIT, 1, (int32_t)a->rlen + 2);
    memcpy(out.rcode + out.rlen, a->rcode, a->rlen * sizeof(RefInst));
    out.rlen += a->rlen;
    put_inst(out.rcode, &out.rlen, R_JMP, (int32_t)b->rlen + 1, 0);
    memcpy(out.rcode + out.rlen, b->rcode, b->rlen * sizeof(RefInst));
    out.rlen += b->rlen;
    memcpy(out.gids, a->gids, a->gid_count * sizeof(uint32_t));
    memcpy(out.gids + a->gid_count, b->gids, b->gid_count * sizeof(uint32_t));
    out.gid_count = a->gid_count + b->gid_count;
    out.kind = KIND_ALT;
    *a = out;
}

static void repeat_code(
    RefInst* out,
    uint32_t* out_len,
    const RefInst* child,
    uint32_t len,
    uint32_t min,
    uint32_t max,
    bool greedy
) {
    bool inf = max == UINT32_MAX;
    uint32_t copies = (inf && min > 0) ? min - 1 : min;
    for (uint32_t i = 0; i < copies; i += 1) {
        memcpy(out + *out_len, child, len * sizeof(RefInst));
        *out_len += len;
    }
    if (inf && min == 0) {
        int32_t l = (int32_t)len;
        put_inst(out, out_len, R_SPLIT, greedy ? 1 : l + 2, greedy ? l + 2 : 1);
        memcpy(out + *out_len, child, len * sizeof(RefInst));
        *out_len += len;
        put_inst(out, out_len, R_JMP, -(l + 1), 0);
        return;
    }
    if (inf) {
        memcpy(out + *out_len, child, len * sizeof(RefInst));
        *out_len += len;
        int32_t l = (int32_t)len;
        put_inst(out, out_len, R_SPLIT, greedy ? -l : 1, greedy ? 1 : -l);
        return;
    }
    uint32_t splits[8];
    uint32_t nsplit = 0;
    for (uint32_t i = min; i < max; i += 1) {
        splits[nsplit] = *out_len;
        nsplit += 1;
        put_inst(out, out_len, R_SPLIT, 0, 0);
        memcpy(out + *out_len, child, len * sizeof(RefInst));
        *out_len += len;
    }
    for (uint32_t i = 0; i < nsplit; i += 1) {
        int32_t to_end = (int32_t)(*out_len - splits[i]);
        out[splits[i]].x = greedy ? 1 : to_end;
        out[splits[i]].y = greedy ? to_end : 1;
    }
}

static void gen_quant(Frag* a, uint64_t* rng) {
    static const char* const SIMPLE[] = { "*", "+", "?" };
    uint32_t form = rng_below(rng, 6);
    uint32_t min = 0;
    uint32_t max = UINT32_MAX;
    char q[16] = { 0 };
    if (form < 3) {
        min = form == 1 ? 1U : 0U;
        max = form == 2 ? 1U : UINT32_MAX;
        snprintf(q, sizeof(q), "%s", SIMPLE[form]);
    } else {
        min = rng_below(rng, 4);
        uint32_t shape = rng_below(rng, 3);
        if (shape == 0) {
            max = min;
            snprintf(q, sizeof(q), "{%u}", min);
        } else if (shape == 1) {
            snprintf(q, sizeof(q), "{%u,}", min);
        } else {
            max = min + rng_below(rng, 3);
            snprintf(q, sizeof(q), "{%u,%u}", min, max);
        }
    }
    bool greedy = rng_below(rng, 3) != 0;
    Frag out = { 0 };
    put_wrapped(&out, a, a->kind != KIND_ATOM);
    put_pat(&out, q);
    if (!greedy) {
        put_pat(&out, "?");
    }
    repeat_code(out.fcode, &out.flen, a->fcode, a->flen, min, max, greedy);
    repeat_code(out.rcode, &out.rlen, a->rcode, a->rlen, min, max, greedy);
    memcpy(out.gids, a->gids, a->gid_count * sizeof(uint32_t));
    out.gid_count = a->gid_count;
    out.kind = KIND_SEQ;
    *a = out;
}

static void gen_group(Gen* g, Frag* a, bool capture) {
    Frag out = { 0 };
    if (capture) {
        put_pat(&out, "(");
        uint32_t uid = g->next_uid;
        g->next_uid += 1;
        put_inst(out.fcode, &out.flen, R_SAVE, (int32_t)(uid * 2), 0);
        memcpy(out.fcode + out.flen, a->fcode, a->flen * sizeof(RefInst));
        out.flen += a->flen;
        put_inst(out.fcode, &out.flen, R_SAVE, (int32_t)(uid * 2 + 1), 0);
        out.gids[0] = uid;
        memcpy(out.gids + 1, a->gids, a->gid_count * sizeof(uint32_t));
        out.gid_count = a->gid_count + 1;
    } else {
        put_pat(&out, "(?:");
        memcpy(out.fcode, a->fcode, a->flen * sizeof(RefInst));
        out.flen = a->flen;
        memcpy(out.gids, a->gids, a->gid_count * sizeof(uint32_t));
        out.gid_count = a->gid_count;
    }
    put_wrapped(&out, a, false);
    put_pat(&out, ")");
    memcpy(out.rcode, a->rcode, a->rlen * sizeof(RefInst));
    out.rlen = a->rlen;
    out.kind = KIND_ATOM;
    *a = out;
}

static bool frag_fits(const Frag* f, uint32_t factor) {
    return f->pat_len * 2 + 16 < GEN_MAX_PAT && f->flen * factor + 8 < GEN_MAX_CODE
           && f->rlen * factor + 8 < GEN_MAX_CODE;
}

static void gen_step(Gen* g, uint64_t* rng) {
    uint32_t op = rng_below(rng, 10);
    if (op <= 3 || g->count == 0) {
        if (g->count < GEN_MAX_FRAGS) {
            gen_atom(&g->frags[g->count], rng);
            g->count += 1;
        }
        return;
    }
    Frag* top = &g->frags[g->count - 1];
    if (op == 4 || op == 5) {
        if (g->count >= 2 && frag_fits(top, 2) && frag_fits(top - 1, 2)) {
            Frag* below = top - 1;
            if (op == 4) {
                gen_concat(below, top);
            } else {
                gen_alt(below, top);
            }
            g->count -= 1;
        }
        return;
    }
    if (op <= 7) {
        if (frag_fits(top, 8) && g->frags[g->count - 1].gid_count < 3) {
            gen_quant(top, rng);
        }
        return;
    }
    if (frag_fits(top, 2)) {
        bool capture = op == 8 && g->next_uid < 9 && top->gid_count < 8;
        gen_group(g, top, capture);
    }
}

static void gen_finish(Gen* g, uint64_t* rng) {
    while (g->count > 1) {
        Frag* top = &g->frags[g->count - 1];
        Frag* below = top - 1;
        if (!frag_fits(top, 2) || !frag_fits(below, 2)) {
            gen_concat(below, top);
        } else if (rng_below(rng, 3) == 0) {
            gen_alt(below, top);
        } else {
            gen_concat(below, top);
        }
        g->count -= 1;
    }
}

typedef struct {
    uint8_t bytes[TEXT_MAX + 1];
    uint32_t n;
    uint8_t tlen[TEXT_MAX + 2];
    uint32_t tcp[TEXT_MAX + 2];
    bool traw[TEXT_MAX + 2];
    uint8_t plen[TEXT_MAX + 2];
    uint32_t pcp[TEXT_MAX + 2];
    bool praw[TEXT_MAX + 2];
} RefText;

static void ref_text_init(RefText* t, const uint8_t* bytes, uint32_t n) {
    memset(t, 0, sizeof(*t));
    memcpy(t->bytes, bytes, n);
    t->n = n;
    uint32_t pos = 0;
    while (pos < n) {
        TextToken tok = { 0 };
        TEST_ASSERT(utf8_decode_next(slice_from_parts(bytes, n), pos, &tok));
        uint32_t cp = tok.is_raw_byte ? tok.raw_byte : tok.codepoint;
        t->tlen[pos] = tok.byte_len;
        t->tcp[pos] = cp;
        t->traw[pos] = tok.is_raw_byte;
        uint32_t end = pos + tok.byte_len;
        t->plen[end] = tok.byte_len;
        t->pcp[end] = cp;
        t->praw[end] = tok.is_raw_byte;
        pos = end;
    }
}

static bool is_word_byte(uint8_t b) {
    return (b >= '0' && b <= '9') || (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || b == '_';
}

static bool ref_assert(const RefText* t, int32_t kind, uint32_t pos) {
    bool pw = pos > 0 && is_word_byte(t->bytes[pos - 1]);
    bool nw = pos < t->n && is_word_byte(t->bytes[pos]);
    switch (kind) {
    case 0:
        return pos == 0 || t->bytes[pos - 1] == '\n';
    case 1:
        return pos == t->n || t->bytes[pos] == '\n';
    case 2:
        return pw != nw;
    default:
        return pw == nw;
    }
}

typedef struct {
    uint32_t pc;
    uint32_t pos;
    uint32_t slot;
    uint64_t val;
} RefEnt;

typedef struct {
    ByteBuffer* visited;
    ByteBuffer* stack;
} RefScratch;

static bool ref_token_matches(const RefInst* in, uint32_t cp, bool raw) {
    switch ((RefOp)in->op) {
    case R_CHAR:
        return !raw && cp == (uint32_t)in->x;
    case R_RAW:
        return raw && cp == (uint32_t)in->x;
    case R_ANY:
        return raw || cp != '\n';
    case R_CLASS:
        return !raw && ref_class((uint32_t)in->x, cp);
    case R_SPLIT:
    case R_JMP:
    case R_SAVE:
    case R_ASSERT:
    case R_MATCH:
        return false;
    }
    return false;
}

static bool ref_run(
    RefScratch* sc,
    const RefInst* code,
    uint32_t len,
    const RefText* t,
    bool back,
    uint32_t start,
    uint32_t bound,
    uint32_t must_end,
    uint64_t* caps,
    uint32_t* out_pos
) {
    uint64_t cells = (uint64_t)len * (t->n + 1U);
    TEST_ASSERT(byte_buffer_resize(sc->visited, cells) == STATUS_OK);
    uint8_t* visited = byte_buffer_mutable_data(sc->visited);
    memset(visited, 0, cells);
    TEST_ASSERT(byte_buffer_resize(sc->stack, (cells * 2 + 4) * sizeof(RefEnt)) == STATUS_OK);
    RefEnt* stack = (RefEnt*)(void*)byte_buffer_mutable_data(sc->stack);
    uint32_t sp = 0;
    stack[sp++] = (RefEnt){ .pc = 0, .pos = start, .slot = REF_NONE, .val = 0 };
    while (sp > 0) {
        RefEnt e = stack[--sp];
        if (e.slot != REF_NONE) {
            caps[e.slot] = e.val;
            continue;
        }
        uint32_t pc = e.pc;
        uint32_t pos = e.pos;
        for (;;) {
            if (visited[(uint64_t)pc * (t->n + 1U) + pos] != 0) {
                break;
            }
            visited[(uint64_t)pc * (t->n + 1U) + pos] = 1;
            const RefInst* in = &code[pc];
            bool done = false;
            switch ((RefOp)in->op) {
            case R_JMP:
                pc = (uint32_t)((int32_t)pc + in->x);
                continue;
            case R_SPLIT:
                stack[sp++] = (RefEnt){
                    .pc = (uint32_t)((int32_t)pc + in->y), .pos = pos, .slot = REF_NONE, .val = 0
                };
                pc = (uint32_t)((int32_t)pc + in->x);
                continue;
            case R_SAVE:
                stack[sp++] =
                    (RefEnt){ .pc = 0, .pos = 0, .slot = (uint32_t)in->x, .val = caps[in->x] };
                caps[in->x] = pos;
                pc += 1;
                continue;
            case R_ASSERT:
                if (ref_assert(t, in->x, pos)) {
                    pc += 1;
                    continue;
                }
                done = true;
                break;
            case R_MATCH:
                if (must_end == REF_NONE || must_end == pos) {
                    *out_pos = pos;
                    return true;
                }
                done = true;
                break;
            case R_CHAR:
            case R_RAW:
            case R_ANY:
            case R_CLASS: {
                if (!back) {
                    if (pos < t->n && t->tlen[pos] != 0 && pos + t->tlen[pos] <= bound
                        && ref_token_matches(in, t->tcp[pos], t->traw[pos])) {
                        pos += t->tlen[pos];
                        pc += 1;
                        continue;
                    }
                } else if (pos > 0 && t->plen[pos] != 0 && pos - t->plen[pos] >= bound
                           && ref_token_matches(in, t->pcp[pos], t->praw[pos])) {
                    pos -= t->plen[pos];
                    pc += 1;
                    continue;
                }
                done = true;
                break;
            }
            }
            if (done) {
                break;
            }
        }
    }
    return false;
}

constexpr uint32_t SLOT_NONE_COUNT = 20;

typedef struct {
    RefInst fwd[GEN_MAX_CODE + 4];
    uint32_t flen;
    RefInst rev[GEN_MAX_CODE + 4];
    uint32_t rlen;
    uint32_t groups;
} RefProg;

static void ref_caps_clear(uint64_t* caps) {
    for (uint32_t i = 0; i < SLOT_NONE_COUNT; i += 1) {
        caps[i] = UINT64_MAX;
    }
}

static bool ref_find_fwd(
    RefScratch* sc,
    const RefProg* p,
    const RefText* t,
    uint32_t from,
    uint32_t bound,
    uint32_t must_end,
    bool anchored,
    uint64_t* caps
) {
    if (from > bound) {
        return false;
    }
    uint32_t s = from;
    for (;;) {
        ref_caps_clear(caps);
        uint32_t end = 0;
        if (ref_run(sc, p->fwd, p->flen, t, false, s, bound, must_end, caps, &end)) {
            caps[0] = s;
            caps[1] = end;
            return true;
        }
        if (anchored || s >= t->n || t->tlen[s] == 0 || s + t->tlen[s] > bound) {
            return false;
        }
        s += t->tlen[s];
    }
}

static bool ref_find_back(
    RefScratch* sc,
    const RefProg* p,
    const RefText* t,
    uint32_t from,
    uint32_t lo,
    uint64_t* caps
) {
    if (from < lo) {
        return false;
    }
    uint32_t e = from;
    for (;;) {
        uint64_t scratch[SLOT_NONE_COUNT];
        ref_caps_clear(scratch);
        uint32_t s = 0;
        if (ref_run(sc, p->rev, p->rlen, t, true, e, lo, REF_NONE, scratch, &s)) {
            TEST_ASSERT(ref_find_fwd(sc, p, t, s, e, e, true, caps));
            return true;
        }
        if (e == 0 || t->plen[e] == 0 || e - t->plen[e] < lo) {
            return false;
        }
        e -= t->plen[e];
    }
}

static void build_prog(const Gen* g, RefProg* p) {
    const Frag* f = &g->frags[0];
    p->groups = f->gid_count;
    p->flen = 0;
    for (uint32_t i = 0; i < f->flen; i += 1) {
        RefInst in = f->fcode[i];
        if (in.op == R_SAVE) {
            uint32_t uid = (uint32_t)in.x >> 1;
            uint32_t k = 0;
            while (f->gids[k] != uid) {
                k += 1;
                TEST_ASSERT(k < f->gid_count);
            }
            in.x = (int32_t)(2 * (k + 1) + ((uint32_t)in.x & 1U));
        }
        p->fwd[p->flen++] = in;
    }
    p->fwd[p->flen++] = (RefInst){ .op = R_MATCH, .x = 0, .y = 0 };
    memcpy(p->rev, f->rcode, f->rlen * sizeof(RefInst));
    p->rlen = f->rlen;
    p->rev[p->rlen++] = (RefInst){ .op = R_MATCH, .x = 0, .y = 0 };
}

static const char* const TEXT_PIECES[] = {
    "a",    "b",    "c",    "1",    " ",    "\n", "_", "\xE6\x97\xA5", "\xC3\xA9", "\x80",
    "\xE6", "\x97", "\xFF", "\xC3", "\xA9", "a",  "b", "\xA5",         "\xE6\x97",
};
constexpr uint32_t TEXT_PIECE_COUNT = 19;

static uint32_t gen_text(uint8_t* out, uint64_t* rng) {
    uint32_t target = rng_below(rng, 24);
    uint32_t n = 0;
    while (n < target) {
        const char* p = TEXT_PIECES[rng_below(rng, TEXT_PIECE_COUNT)];
        uint32_t len = (uint32_t)strlen(p);
        if (n + len > TEXT_MAX) {
            break;
        }
        memcpy(out + n, p, len);
        n += len;
    }
    return n;
}

static void build_fragmented(RegexFixture* fx, const uint8_t* bytes, uint32_t n, uint64_t* rng) {
    TEST_ASSERT(buffer_create_empty(allocator_heap(), &fx->buf) == STATUS_OK);
    uint32_t starts[TEXT_MAX + 2];
    uint32_t count = 0;
    uint32_t pos = 0;
    while (pos < n) {
        starts[count++] = pos;
        pos += 1 + rng_below(rng, 4);
    }
    starts[count] = n;
    for (uint32_t k = count; k > 0; k -= 1) {
        UndoId id = UNDO_NULL;
        uint32_t lo = starts[k - 1];
        ByteSlice piece = slice_from_parts(bytes + lo, starts[k] - lo);
        TEST_ASSERT(
            buffer_apply_edit(fx->buf, (BufferApplySpec){ .text = piece }, &id) == STATUS_OK
        );
    }
    TEST_ASSERT(buffer_total_bytes(fx->buf) == n);
    uint8_t back[TEXT_MAX + 1];
    if (n > 0) {
        TEST_ASSERT(buffer_read(fx->buf, 0, n, back) == STATUS_OK);
        TEST_ASSERT(memcmp(back, bytes, n) == 0);
    }
    fx->text = buffer_text_source(fx->buf);
}

static uint32_t random_boundary(const RefText* t, uint64_t* rng) {
    uint32_t bounds[TEXT_MAX + 2];
    uint32_t count = 0;
    bounds[count++] = 0;
    uint32_t pos = 0;
    while (pos < t->n) {
        pos += t->tlen[pos];
        bounds[count++] = pos;
    }
    return bounds[rng_below(rng, count)];
}

static bool same_match(const RegexMatch* m, const uint64_t* caps, uint32_t groups) {
    for (uint32_t g = 0; g <= groups; g += 1) {
        bool set = caps[2 * g] != UINT64_MAX && caps[2 * g + 1] != UINT64_MAX;
        if (m->group[g].set != set) {
            return false;
        }
        if (set && (m->group[g].start != caps[2 * g] || m->group[g].end != caps[2 * g + 1])) {
            return false;
        }
    }
    for (uint32_t g = groups + 1; g < REGEX_MAX_GROUPS; g += 1) {
        if (m->group[g].set) {
            return false;
        }
    }
    return true;
}

static void dump_case(const Frag* f, const RefText* t) {
    fprintf(stderr, "pattern: %.*s\ntext:", (int)f->pat_len, (const char*)f->pat);
    for (uint32_t i = 0; i < t->n; i += 1) {
        fprintf(stderr, " %02X", t->bytes[i]);
    }
    fprintf(stderr, "\n");
}

static RegexStep drive(RegexSearch* s, TextSource text, uint64_t budget_bytes, RegexMatch* out) {
    RegexBudget budget = { .max_bytes = budget_bytes, .deadline_ns = 0 };
    RegexStep r = REGEX_STEP_MORE;
    uint32_t guard = 0;
    while (r == REGEX_STEP_MORE) {
        r = regex_search_step(s, text, budget);
        guard += 1;
        TEST_ASSERT(guard < 100000);
    }
    if (r == REGEX_STEP_FOUND) {
        *out = regex_search_match(s);
    }
    return r;
}

static void check_forward(
    const Regex* re,
    const RefProg* p,
    RefScratch* sc,
    const RefText* t,
    TextSource text,
    uint64_t* rng,
    bool* ok
) {
    uint32_t from = random_boundary(t, rng);
    uint32_t bound = random_boundary(t, rng);
    if (rng_below(rng, 3) == 0) {
        bound = t->n;
    }
    uint64_t caps[SLOT_NONE_COUNT];
    bool want = ref_find_fwd(sc, p, t, from, bound, REF_NONE, false, caps);
    RegexSearch* s = nullptr;
    RegexSearchSpec spec = {
        .direction = REGEX_DIR_FORWARD,
        .from_offset = from,
        .bound_offset = bound,
        .anchored = false,
    };
    TEST_ASSERT(regex_search_create(allocator_heap(), re, spec, &s) == STATUS_OK);
    RegexMatch m = { 0 };
    RegexStep r = drive(s, text, 1 + rng_below(rng, 9), &m);
    *ok = *ok && (r == REGEX_STEP_FOUND) == want && (!want || same_match(&m, caps, p->groups));
    regex_search_destroy(s);
}

static void check_backward(
    const Regex* re,
    const RefProg* p,
    RefScratch* sc,
    const RefText* t,
    TextSource text,
    uint64_t* rng,
    bool* ok
) {
    uint32_t from = random_boundary(t, rng);
    uint32_t lo = random_boundary(t, rng);
    if (rng_below(rng, 3) == 0) {
        lo = 0;
    }
    uint64_t caps[SLOT_NONE_COUNT];
    bool want = ref_find_back(sc, p, t, from, lo, caps);
    RegexSearch* s = nullptr;
    RegexSearchSpec spec = {
        .direction = REGEX_DIR_BACKWARD,
        .from_offset = from,
        .bound_offset = lo,
        .anchored = false,
    };
    TEST_ASSERT(regex_search_create(allocator_heap(), re, spec, &s) == STATUS_OK);
    RegexMatch m = { 0 };
    RegexStep r = drive(s, text, 1 + rng_below(rng, 9), &m);
    *ok = *ok && (r == REGEX_STEP_FOUND) == want && (!want || same_match(&m, caps, p->groups));
    regex_search_destroy(s);
}

static void check_iteration(
    const Regex* re,
    const RefProg* p,
    RefScratch* sc,
    const RefText* t,
    TextSource text,
    uint64_t* rng,
    bool* ok
) {
    uint32_t from = random_boundary(t, rng);
    uint32_t end = random_boundary(t, rng);
    if (rng_below(rng, 2) == 0) {
        from = 0;
        end = t->n;
    }
    RegexIter* it = nullptr;
    TEST_ASSERT(regex_iter_create(allocator_heap(), re, from, end, &it) == STATUS_OK);
    RegexBudget budget = { .max_bytes = 1 + rng_below(rng, 9), .deadline_ns = 0 };
    uint32_t next_from = from;
    bool has_last = false;
    uint32_t last_end = 0;
    bool ref_done = false;
    uint32_t emitted = 0;
    for (;;) {
        uint64_t caps[SLOT_NONE_COUNT];
        bool want = false;
        while (!ref_done) {
            want = ref_find_fwd(sc, p, t, next_from, end, REF_NONE, false, caps);
            if (!want) {
                break;
            }
            uint32_t ms = (uint32_t)caps[0];
            uint32_t me = (uint32_t)caps[1];
            bool empty = ms == me;
            uint32_t skip = (empty && me < t->n) ? t->tlen[me] : 0;
            if (empty && has_last && ms == last_end) {
                if (skip == 0 || me >= end) {
                    want = false;
                    break;
                }
                next_from = me + skip;
                continue;
            }
            has_last = true;
            last_end = me;
            next_from = me + skip;
            if (empty && (skip == 0 || me >= end)) {
                ref_done = true;
            }
            break;
        }
        if (!want) {
            ref_done = true;
        }
        RegexMatch m = { 0 };
        RegexStep r = REGEX_STEP_MORE;
        uint32_t guard = 0;
        while (r == REGEX_STEP_MORE) {
            r = regex_iter_next(it, text, budget, &m);
            guard += 1;
            TEST_ASSERT(guard < 100000);
        }
        if ((r == REGEX_STEP_FOUND) != want || (want && !same_match(&m, caps, p->groups))) {
            *ok = false;
            break;
        }
        if (!want) {
            break;
        }
        emitted += 1;
        TEST_ASSERT(emitted < 200);
    }
    regex_iter_destroy(it);
}

static void run_case(uint64_t seed, uint32_t case_idx) {
    uint64_t rng = seed * 0x100000001B3ULL + case_idx;
    ByteBuffer* gen_mem = nullptr;
    Gen* g = (Gen*)zeroed_alloc(&gen_mem, sizeof(Gen));
    uint32_t steps = 1 + rng_below(&rng, 14);
    for (uint32_t i = 0; i < steps; i += 1) {
        gen_step(g, &rng);
    }
    if (g->count == 0) {
        gen_atom(&g->frags[0], &rng);
        g->count = 1;
    }
    gen_finish(g, &rng);
    ByteBuffer* prog_mem = nullptr;
    RefProg* p = (RefProg*)zeroed_alloc(&prog_mem, sizeof(RefProg));
    build_prog(g, p);

    Regex* re = nullptr;
    RegexError err = { 0 };
    ByteSlice pattern = slice_from_parts(g->frags[0].pat, g->frags[0].pat_len);
    ExecStatus st = regex_compile(allocator_heap(), pattern, &re, &err);
    if (st != STATUS_OK) {
        fprintf(
            stderr, "compile failed kind=%d off=%llu pattern: %.*s\n", (int)err.kind,
            (unsigned long long)err.offset, (int)g->frags[0].pat_len, (const char*)g->frags[0].pat
        );
    }
    TEST_ASSERT(st == STATUS_OK);
    TEST_ASSERT(regex_group_count(re) == p->groups + 1);

    RefScratch sc = { 0 };
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &sc.visited) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &sc.stack) == STATUS_OK);
    for (uint32_t round = 0; round < 3; round += 1) {
        uint8_t bytes[TEXT_MAX + 1];
        uint32_t n = gen_text(bytes, &rng);
        ByteBuffer* text_mem = nullptr;
        RefText* t = (RefText*)zeroed_alloc(&text_mem, sizeof(RefText));
        ref_text_init(t, bytes, n);
        RegexFixture fx;
        build_fragmented(&fx, bytes, n, &rng);
        bool ok = true;
        for (uint32_t k = 0; k < 3; k += 1) {
            check_forward(re, p, &sc, t, fx.text, &rng, &ok);
            check_backward(re, p, &sc, t, fx.text, &rng, &ok);
            check_iteration(re, p, &sc, t, fx.text, &rng, &ok);
        }
        if (!ok) {
            dump_case(&g->frags[0], t);
        }
        TEST_ASSERT(ok);
        regex_fixture_destroy(&fx);
        byte_buffer_destroy(text_mem);
    }
    byte_buffer_destroy(sc.visited);
    byte_buffer_destroy(sc.stack);
    regex_destroy(re);
    byte_buffer_destroy(prog_mem);
    byte_buffer_destroy(gen_mem);
}

int main(void) {
    for (uint32_t seed = 1; seed <= FUZZ_SEEDS; seed += 1) {
        for (uint32_t c = 0; c < FUZZ_CASES_PER_SEED; c += 1) {
            run_case(seed, c);
        }
        fprintf(stdout, "PASS fuzz_regex seed %u\n", seed);
    }
    return 0;
}
