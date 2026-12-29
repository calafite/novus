/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-29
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

#include <stdio.h>
#include <string.h>

constexpr u32 FUZZ_SEEDS = 6;
constexpr u32 FUZZ_CASES_PER_SEED = 500;
constexpr u32 GEN_MAX_PAT = 400;
constexpr u32 GEN_MAX_CODE = 600;
constexpr u32 GEN_MAX_FRAGS = 10;
constexpr u32 TEXT_MAX = 40;
constexpr u32 REF_NONE = UINT32_MAX;
constexpr u32 SLOT_NONE_COUNT = 20;

typedef enum : u8 {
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
    u8 op;
    i32 first;
    i32 second;
} RefInst;

typedef enum : u8 {
    KIND_ATOM = 0,
    KIND_SEQ,
    KIND_ALT,
} FragKind;

typedef struct {
    u8 pat[GEN_MAX_PAT];
    u32 pat_len;
    RefInst fcode[GEN_MAX_CODE];
    u32 flen;
    RefInst rcode[GEN_MAX_CODE];
    u32 rlen;
    u32 gids[10];
    u32 gid_count;
    FragKind kind;
} Frag;

typedef struct {
    Frag frags[GEN_MAX_FRAGS];
    u32 count;
    u32 next_uid;
} Gen;

typedef struct {
    u8 bytes[TEXT_MAX + 1];
    u32 length;
    u8 tlen[TEXT_MAX + 2];
    u32 tcp[TEXT_MAX + 2];
    bool traw[TEXT_MAX + 2];
    u8 plen[TEXT_MAX + 2];
    u32 pcp[TEXT_MAX + 2];
    bool praw[TEXT_MAX + 2];
} RefText;

typedef struct {
    u32 pc;
    u32 pos;
    u32 slot;
    u64 val;
} RefEnt;

typedef struct {
    ByteBuffer* visited;
    ByteBuffer* stack;
} RefScratch;

typedef struct {
    RefInst fwd[GEN_MAX_CODE + 4];
    u32 flen;
    RefInst rev[GEN_MAX_CODE + 4];
    u32 rlen;
    u32 groups;
} RefProg;

/**
 * advance a splitmix64 PRNG state and return the next pseudo-random word.
 *
 * @param state non-null generator state
 * @return next 64-bit pseudo-random value
 */
static u64 splitmix64(u64* state) {
    u64 value = (*state += 0x9E3779B97F4A7C15ULL);
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31);
}

/**
 * sample a pseudo-random 32-bit integer strictly below bound.
 *
 * @param rng non-null generator state
 * @param bound positive exclusive upper bound
 * @return sampled integer in [0, bound)
 */
static u32 rng_below(u64* rng, u32 bound) {
    return static_cast(u32, splitmix64(rng) % bound);
}

/**
 * allocate a zero-filled byte buffer of size bytes and return its mutable pointer.
 *
 * @param mem output receiving the owning byte buffer handle
 * @param size requested byte count
 * @return mutable pointer to zero-initialized storage
 */
static void* zeroed_alloc(ByteBuffer** mem, u64 size) {
    *mem = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, mem) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(*mem, size) == STATUS_OK);
    return byte_buffer_mutable_data(*mem);
}

/**
 * append a literal pattern substring to a regex fragment.
 *
 * @param frag target regex fragment
 * @param text null-terminated pattern slice to append
 */
static void put_pat(Frag* frag, const char* text) {
    u32 length = static_cast(u32, strlen(text));
    TEST_ASSERT(frag->pat_len + length <= GEN_MAX_PAT);
    memcpy(frag->pat + frag->pat_len, text, length);
    frag->pat_len += length;
}

/**
 * append one reference VM instruction to code and increment its length.
 *
 * @param code instruction array
 * @param length pointer to current instruction count
 * @param op instruction opcode
 * @param first first operand
 * @param second second operand
 */
static void put_inst(RefInst* code, u32* length, RefOp op, i32 first, i32 second) {
    TEST_ASSERT(*length < GEN_MAX_CODE);
    code[*length] = (RefInst){ .op = op, .first = first, .second = second };
    *length += 1U;
}

/**
 * append the same instruction to both forward and reverse bytecode buffers of frag.
 *
 * @param frag target regex fragment
 * @param op instruction opcode
 * @param operand first instruction operand
 */
static void put_both(Frag* frag, RefOp op, i32 operand) {
    put_inst(frag->fcode, &frag->flen, op, operand, 0);
    put_inst(frag->rcode, &frag->rlen, op, operand, 0);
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
constexpr u32 CLASS_COUNT = 10;

/**
 * evaluate a built-in reference character class against a decoded Unicode codepoint.
 *
 * @param class_id index into CLASS_PATS
 * @param codepoint decoded Unicode scalar value
 * @return true when codepoint belongs to the class
 */
static bool ref_class(u32 class_id, u32 codepoint) {
    bool digit = codepoint >= '0' && codepoint <= '9';
    bool lower = codepoint >= 'a' && codepoint <= 'z';
    bool upper = codepoint >= 'A' && codepoint <= 'Z';
    bool word = digit || lower || upper || codepoint == '_';
    bool space = codepoint == ' ' || (codepoint >= 9U && codepoint <= 13U);
    switch (class_id) {
    case 0:
        return codepoint == 'a' || codepoint == 'b';
    case 1:
        return codepoint != 'a' && codepoint != 'b';
    case 2:
        return digit;
    case 3:
        return word;
    case 4:
        return space;
    case 5:
        return !digit;
    case 6:
        return (codepoint >= 'a' && codepoint <= 'c') || codepoint == 0x65E5U;
    case 7:
        return codepoint != 0x65E5U && codepoint != '\n';
    case 8:
        return !word;
    default:
        return codepoint >= 0xE9U && codepoint <= 0x65E5U;
    }
}

/**
 * populate a fragment with a literal character, raw byte, or anchor atom.
 *
 * @param frag output fragment
 * @param roll random selector in [0, 22)
 * @param rng non-null generator state
 */
static void gen_atom_kind(Frag* frag, u32 roll, u64* rng) {
    typedef struct {
        const char* pat;
        RefOp op;
        i32 operand;
    } AtomDef;
    static const AtomDef ATOMS[] = {
        { "a", R_CHAR, 'a' },
        { "b", R_CHAR, 'b' },
        { "c", R_CHAR, 'c' },
        { "a", R_CHAR, 'a' },
        { "\xE6\x97\xA5", R_CHAR, 0x65E5 },
        { "\xC3\xA9", R_CHAR, 0xE9 },
        { "\\x80", R_RAW, 0x80 },
        { "\\xE6", R_RAW, 0xE6 },
        { "\xFF", R_RAW, 0xFF },
        { ".", R_ANY, 0 },
        { ".", R_ANY, 0 },
        { ".", R_ANY, 0 },
        { "", R_CLASS, 0 },
        { "", R_CLASS, 0 },
        { "", R_CLASS, 0 },
        { "^", R_ASSERT, 0 },
        { "$", R_ASSERT, 1 },
        { "\\b", R_ASSERT, 2 },
        { "\\B", R_ASSERT, 3 },
        { "\\n", R_CHAR, '\n' },
        { "1", R_CHAR, '1' },
        { "_", R_CHAR, '_' },
    };
    if (roll >= 12U && roll <= 14U) {
        u32 class_id = rng_below(rng, CLASS_COUNT);
        put_pat(frag, CLASS_PATS[class_id]);
        put_both(frag, R_CLASS, static_cast(i32, class_id));
        return;
    }
    put_pat(frag, ATOMS[roll].pat);
    put_both(frag, ATOMS[roll].op, ATOMS[roll].operand);
}

/**
 * generate a random atomic regex fragment and matching reference bytecode.
 *
 * @param frag output fragment
 * @param rng non-null generator state
 */
static void gen_atom(Frag* frag, u64* rng) {
    *frag = (Frag){ 0 };
    frag->kind = KIND_ATOM;
    gen_atom_kind(frag, rng_below(rng, 22U), rng);
}

/**
 * append a fragment pattern to target, optionally wrapping it in a non-capturing group.
 *
 * @param target destination fragment
 * @param source fragment pattern to copy
 * @param need_wrap true to enclose in (?:...)
 */
static void put_wrapped(Frag* target, const Frag* source, bool need_wrap) {
    if (need_wrap) {
        put_pat(target, "(?:");
    }
    TEST_ASSERT(target->pat_len + source->pat_len <= GEN_MAX_PAT);
    memcpy(target->pat + target->pat_len, source->pat, source->pat_len);
    target->pat_len += source->pat_len;
    if (need_wrap) {
        put_pat(target, ")");
    }
}

/**
 * concatenate second onto first for both pattern text and reference bytecode.
 *
 * @param first left operand fragment replaced with the concatenated result
 * @param second right operand fragment
 */
static void gen_concat(Frag* first, const Frag* second) {
    Frag out = { 0 };
    put_wrapped(&out, first, first->kind == KIND_ALT);
    put_wrapped(&out, second, second->kind == KIND_ALT);
    memcpy(out.fcode, first->fcode, first->flen * sizeof(RefInst));
    out.flen = first->flen;
    memcpy(out.fcode + out.flen, second->fcode, second->flen * sizeof(RefInst));
    out.flen += second->flen;
    memcpy(out.rcode, second->rcode, second->rlen * sizeof(RefInst));
    out.rlen = second->rlen;
    memcpy(out.rcode + out.rlen, first->rcode, first->rlen * sizeof(RefInst));
    out.rlen += first->rlen;
    memcpy(out.gids, first->gids, first->gid_count * sizeof(u32));
    memcpy(out.gids + first->gid_count, second->gids, second->gid_count * sizeof(u32));
    out.gid_count = first->gid_count + second->gid_count;
    out.kind = KIND_SEQ;
    *first = out;
}

/**
 * combine first and second as an alternation branch in pattern and reference bytecode.
 *
 * @param first left branch fragment replaced with the alternation result
 * @param second right branch fragment
 */
static void gen_alt(Frag* first, const Frag* second) {
    Frag out = { 0 };
    put_wrapped(&out, first, false);
    put_pat(&out, "|");
    put_wrapped(&out, second, false);
    put_inst(out.fcode, &out.flen, R_SPLIT, 1, static_cast(i32, first->flen) + 2);
    memcpy(out.fcode + out.flen, first->fcode, first->flen * sizeof(RefInst));
    out.flen += first->flen;
    put_inst(out.fcode, &out.flen, R_JMP, static_cast(i32, second->flen) + 1, 0);
    memcpy(out.fcode + out.flen, second->fcode, second->flen * sizeof(RefInst));
    out.flen += second->flen;
    put_inst(out.rcode, &out.rlen, R_SPLIT, 1, static_cast(i32, first->rlen) + 2);
    memcpy(out.rcode + out.rlen, first->rcode, first->rlen * sizeof(RefInst));
    out.rlen += first->rlen;
    put_inst(out.rcode, &out.rlen, R_JMP, static_cast(i32, second->rlen) + 1, 0);
    memcpy(out.rcode + out.rlen, second->rcode, second->rlen * sizeof(RefInst));
    out.rlen += second->rlen;
    memcpy(out.gids, first->gids, first->gid_count * sizeof(u32));
    memcpy(out.gids + first->gid_count, second->gids, second->gid_count * sizeof(u32));
    out.gid_count = first->gid_count + second->gid_count;
    out.kind = KIND_ALT;
    *first = out;
}

typedef struct {
    const RefInst* child;
    u32 child_len;
    u32 min_count;
    u32 max_count;
    bool greedy;
} RepeatSpec;

/**
 * emit reference VM bytecode for a bounded or unbounded quantifier.
 *
 * @param out destination instruction array
 * @param out_len current instruction count updated in place
 * @param spec quantifier bounds, greediness, and child bytecode
 */
static void repeat_code(RefInst* out, u32* out_len, RepeatSpec spec) {
    bool infinite = spec.max_count == UINT32_MAX;
    u32 copies = spec.min_count;
    if (infinite && spec.min_count > 0U) {
        copies = spec.min_count - 1U;
    }
    for (u32 index = 0U; index < copies; index += 1U) {
        memcpy(out + *out_len, spec.child, spec.child_len * sizeof(RefInst));
        *out_len += spec.child_len;
    }
    i32 span = static_cast(i32, spec.child_len);
    if (infinite && spec.min_count == 0U) {
        i32 first = span + 2;
        i32 second = 1;
        if (spec.greedy) {
            first = 1;
            second = span + 2;
        }
        put_inst(out, out_len, R_SPLIT, first, second);
        memcpy(out + *out_len, spec.child, spec.child_len * sizeof(RefInst));
        *out_len += spec.child_len;
        put_inst(out, out_len, R_JMP, -(span + 1), 0);
        return;
    }
    if (infinite) {
        memcpy(out + *out_len, spec.child, spec.child_len * sizeof(RefInst));
        *out_len += spec.child_len;
        i32 first = 1;
        i32 second = -span;
        if (spec.greedy) {
            first = -span;
            second = 1;
        }
        put_inst(out, out_len, R_SPLIT, first, second);
        return;
    }
    u32 splits[8];
    u32 split_count = 0U;
    for (u32 index = spec.min_count; index < spec.max_count; index += 1U) {
        splits[split_count] = *out_len;
        split_count += 1U;
        put_inst(out, out_len, R_SPLIT, 0, 0);
        memcpy(out + *out_len, spec.child, spec.child_len * sizeof(RefInst));
        *out_len += spec.child_len;
    }
    for (u32 index = 0U; index < split_count; index += 1U) {
        i32 to_end = static_cast(i32, *out_len - splits[index]);
        if (spec.greedy) {
            out[splits[index]].first = 1;
            out[splits[index]].second = to_end;
        } else {
            out[splits[index]].first = to_end;
            out[splits[index]].second = 1;
        }
    }
}

/**
 * wrap a fragment in a randomly chosen greedy or lazy quantifier.
 *
 * @param target fragment replaced with the quantified result
 * @param rng non-null generator state
 */
static void gen_quant(Frag* target, u64* rng) {
    static const char* const SIMPLE[] = { "*", "+", "?" };
    u32 form = rng_below(rng, 6U);
    u32 min_count = 0U;
    u32 max_count = UINT32_MAX;
    char quant[16] = { 0 };
    if (form < 3U) {
        if (form == 1U) {
            min_count = 1U;
        }
        if (form == 2U) {
            max_count = 1U;
        }
        snprintf(quant, sizeof(quant), "%s", SIMPLE[form]);
    } else {
        min_count = rng_below(rng, 4U);
        u32 shape = rng_below(rng, 3U);
        if (shape == 0U) {
            max_count = min_count;
            snprintf(quant, sizeof(quant), "{%u}", min_count);
        } else if (shape == 1U) {
            snprintf(quant, sizeof(quant), "{%u,}", min_count);
        } else {
            max_count = min_count + rng_below(rng, 3U);
            snprintf(quant, sizeof(quant), "{%u,%u}", min_count, max_count);
        }
    }
    bool greedy = rng_below(rng, 3U) != 0U;
    Frag out = { 0 };
    put_wrapped(&out, target, target->kind != KIND_ATOM);
    put_pat(&out, quant);
    if (!greedy) {
        put_pat(&out, "?");
    }
    RepeatSpec fwd_spec = {
        target->fcode, target->flen, min_count, max_count, greedy,
    };
    RepeatSpec rev_spec = {
        target->rcode, target->rlen, min_count, max_count, greedy,
    };
    repeat_code(out.fcode, &out.flen, fwd_spec);
    repeat_code(out.rcode, &out.rlen, rev_spec);
    memcpy(out.gids, target->gids, target->gid_count * sizeof(u32));
    out.gid_count = target->gid_count;
    out.kind = KIND_SEQ;
    *target = out;
}

/**
 * enclose a fragment in a capturing or non-capturing group.
 *
 * @param gen generator state tracking unique capture group identifiers
 * @param target fragment replaced with the grouped result
 * @param capture true to emit a capturing group
 */
static void gen_group(Gen* gen, Frag* target, bool capture) {
    Frag out = { 0 };
    if (capture) {
        put_pat(&out, "(");
        u32 uid = gen->next_uid;
        gen->next_uid += 1U;
        put_inst(out.fcode, &out.flen, R_SAVE, static_cast(i32, uid * 2U), 0);
        memcpy(out.fcode + out.flen, target->fcode, target->flen * sizeof(RefInst));
        out.flen += target->flen;
        put_inst(out.fcode, &out.flen, R_SAVE, static_cast(i32, uid * 2U + 1U), 0);
        out.gids[0] = uid;
        memcpy(out.gids + 1, target->gids, target->gid_count * sizeof(u32));
        out.gid_count = target->gid_count + 1U;
    } else {
        put_pat(&out, "(?:");
        memcpy(out.fcode, target->fcode, target->flen * sizeof(RefInst));
        out.flen = target->flen;
        memcpy(out.gids, target->gids, target->gid_count * sizeof(u32));
        out.gid_count = target->gid_count;
    }
    put_wrapped(&out, target, false);
    put_pat(&out, ")");
    memcpy(out.rcode, target->rcode, target->rlen * sizeof(RefInst));
    out.rlen = target->rlen;
    out.kind = KIND_ATOM;
    *target = out;
}

/**
 * report whether expanding frag by factor stays within fixed generator buffer limits.
 *
 * @param frag candidate regex fragment
 * @param factor expansion multiplier
 * @return true when pattern and bytecode capacities remain safe
 */
static bool frag_fits(const Frag* frag, u32 factor) {
    if (frag->pat_len * 2U + 16U >= GEN_MAX_PAT) {
        return false;
    }
    if (frag->flen * factor + 8U >= GEN_MAX_CODE) {
        return false;
    }
    return frag->rlen * factor + 8U < GEN_MAX_CODE;
}

/**
 * apply one randomized stack-based regex construction step to gen.
 *
 * @param gen generator stack state
 * @param rng non-null generator state
 */
static void gen_step(Gen* gen, u64* rng) {
    u32 op = rng_below(rng, 10U);
    if (op <= 3U || gen->count == 0U) {
        if (gen->count < GEN_MAX_FRAGS) {
            gen_atom(&gen->frags[gen->count], rng);
            gen->count += 1U;
        }
        return;
    }
    Frag* top = &gen->frags[gen->count - 1U];
    if (op == 4U || op == 5U) {
        if (gen->count >= 2U && frag_fits(top, 2U)) {
            Frag* below = top - 1;
            if (frag_fits(below, 2U)) {
                if (op == 4U) {
                    gen_concat(below, top);
                } else {
                    gen_alt(below, top);
                }
                gen->count -= 1U;
            }
        }
        return;
    }
    if (op <= 7U) {
        if (frag_fits(top, 8U) && top->gid_count < 3U) {
            gen_quant(top, rng);
        }
        return;
    }
    if (frag_fits(top, 2U)) {
        bool capture = op == 8U && gen->next_uid < 9U;
        capture = capture && top->gid_count < 8U;
        gen_group(gen, top, capture);
    }
}

/**
 * collapse remaining stack fragments into a single root pattern.
 *
 * @param gen generator stack state
 * @param rng non-null generator state
 */
static void gen_finish(Gen* gen, u64* rng) {
    while (gen->count > 1U) {
        Frag* top = &gen->frags[gen->count - 1U];
        Frag* below = top - 1;
        if (!frag_fits(top, 2U) || !frag_fits(below, 2U)) {
            gen_concat(below, top);
        } else if (rng_below(rng, 3U) == 0U) {
            gen_alt(below, top);
        } else {
            gen_concat(below, top);
        }
        gen->count -= 1U;
    }
}

/**
 * decode forward and backward UTF-8 token tables for reference matching.
 *
 * @param text output reference text tables
 * @param bytes source byte sequence
 * @param length byte count in bytes
 */
static void ref_text_init(RefText* text, const u8* bytes, u32 length) {
    memset(text, 0, sizeof(*text));
    memcpy(text->bytes, bytes, length);
    text->length = length;
    u32 offset = 0U;
    while (offset < length) {
        TextToken token = { 0 };
        TEST_ASSERT(utf8_decode_next(slice_from_parts(bytes, length), offset, &token));
        u32 codepoint = token.codepoint;
        if (token.is_raw_byte) {
            codepoint = token.raw_byte;
        }
        text->tlen[offset] = token.byte_len;
        text->tcp[offset] = codepoint;
        text->traw[offset] = token.is_raw_byte;
        u32 end = offset + token.byte_len;
        text->plen[end] = token.byte_len;
        text->pcp[end] = codepoint;
        text->praw[end] = token.is_raw_byte;
        offset = end;
    }
}

/**
 * report whether byte qualifies as an ASCII word character.
 *
 * @param byte input byte
 * @return true for ASCII alphanumeric or underscore bytes
 */
static bool is_word_byte(u8 byte) {
    bool digit = byte >= '0' && byte <= '9';
    bool lower = byte >= 'a' && byte <= 'z';
    bool upper = byte >= 'A' && byte <= 'Z';
    return digit || lower || upper || byte == '_';
}

/**
 * evaluate a zero-width line or word boundary assertion at offset.
 *
 * @param text decoded reference text
 * @param kind assertion kind: 0 BOL, 1 EOL, 2 word boundary, 3 non-word boundary
 * @param offset byte offset within text
 * @return true when the assertion holds
 */
static bool ref_assert(const RefText* text, i32 kind, u32 offset) {
    bool prev_word = offset > 0U && is_word_byte(text->bytes[offset - 1U]);
    bool next_word = offset < text->length && is_word_byte(text->bytes[offset]);
    switch (kind) {
    case 0:
        return offset == 0U || text->bytes[offset - 1U] == '\n';
    case 1:
        return offset == text->length || text->bytes[offset] == '\n';
    case 2:
        return prev_word != next_word;
    default:
        return prev_word == next_word;
    }
}

/**
 * match one reference token instruction against a decoded codepoint or raw byte.
 *
 * @param inst reference VM instruction
 * @param codepoint decoded scalar value or raw byte value
 * @param raw true when the token originated from an invalid UTF-8 byte
 * @return true when the instruction matches
 */
static bool ref_token_matches(const RefInst* inst, u32 codepoint, bool raw) {
    switch (static_cast(RefOp, inst->op)) {
    case R_CHAR:
        return !raw && codepoint == static_cast(u32, inst->first);
    case R_RAW:
        return raw && codepoint == static_cast(u32, inst->first);
    case R_ANY:
        return raw || codepoint != '\n';
    case R_CLASS:
        return !raw && ref_class(static_cast(u32, inst->first), codepoint);
    case R_SPLIT:
    case R_JMP:
    case R_SAVE:
    case R_ASSERT:
    case R_MATCH:
        return false;
    }
    return false;
}

typedef struct {
    const RefInst* code;
    u32 code_len;
    const RefText* text;
    bool backward;
    u32 start;
    u32 bound;
    u32 must_end;
} RefRunSpec;

/**
 * attempt to consume one token at offset in forward or reverse mode.
 *
 * @param spec reference execution parameters
 * @param inst current VM instruction
 * @param offset current byte offset updated on match
 * @return true when a token was matched and consumed
 */
static bool ref_consume_token(const RefRunSpec* spec, const RefInst* inst, u32* offset) {
    const RefText* text = spec->text;
    u32 cursor = *offset;
    if (!spec->backward) {
        if (cursor >= text->length || text->tlen[cursor] == 0U) {
            return false;
        }
        if (cursor + text->tlen[cursor] > spec->bound) {
            return false;
        }
        if (!ref_token_matches(inst, text->tcp[cursor], text->traw[cursor])) {
            return false;
        }
        *offset = cursor + text->tlen[cursor];
        return true;
    }
    if (cursor == 0U || text->plen[cursor] == 0U) {
        return false;
    }
    if (cursor - text->plen[cursor] < spec->bound) {
        return false;
    }
    if (!ref_token_matches(inst, text->pcp[cursor], text->praw[cursor])) {
        return false;
    }
    *offset = cursor - text->plen[cursor];
    return true;
}

typedef struct {
    RefEnt* stack;
    u32* stack_ptr;
    u8* visited;
    u64* caps;
} RefVmState;

/**
 * follow one thread path in the reference backtracking VM until it finishes or matches.
 *
 * @param spec reference execution parameters
 * @param vm_state mutable stack, visited table, and capture slots
 * @param entry starting VM state
 * @param out_pos output receiving matching end offset
 * @return true when a full match succeeded
 */
static bool ref_run_thread(
    const RefRunSpec* spec,
    RefVmState* vm_state,
    RefEnt entry,
    u32* out_pos
) {
    u32 pc = entry.pc;
    u32 offset = entry.pos;
    u32 stride = spec->text->length + 1U;
    while (vm_state->visited[static_cast(u64, pc) * stride + offset] == 0U) {
        vm_state->visited[static_cast(u64, pc) * stride + offset] = 1U;
        const RefInst* inst = &spec->code[pc];
        RefOp op = static_cast(RefOp, inst->op);
        if (op == R_JMP) {
            pc = static_cast(u32, static_cast(i32, pc) + inst->first);
            continue;
        }
        if (op == R_SPLIT) {
            u32 alt_pc = static_cast(u32, static_cast(i32, pc) + inst->second);
            vm_state->stack[*vm_state->stack_ptr] =
                (RefEnt){ .pc = alt_pc, .pos = offset, .slot = REF_NONE, .val = 0U };
            *vm_state->stack_ptr += 1U;
            pc = static_cast(u32, static_cast(i32, pc) + inst->first);
            continue;
        }
        if (op == R_SAVE) {
            u32 slot = static_cast(u32, inst->first);
            vm_state->stack[*vm_state->stack_ptr] =
                (RefEnt){ .pc = 0U, .pos = 0U, .slot = slot, .val = vm_state->caps[slot] };
            *vm_state->stack_ptr += 1U;
            vm_state->caps[slot] = offset;
            pc += 1U;
            continue;
        }
        if (op == R_ASSERT) {
            if (!ref_assert(spec->text, inst->first, offset)) {
                return false;
            }
            pc += 1U;
            continue;
        }
        if (op == R_MATCH) {
            if (spec->must_end == REF_NONE || spec->must_end == offset) {
                *out_pos = offset;
                return true;
            }
            return false;
        }
        if (!ref_consume_token(spec, inst, &offset)) {
            return false;
        }
        pc += 1U;
    }
    return false;
}

/**
 * execute the memoized reference backtracking VM for a single start position.
 *
 * @param scratch reusable visited and stack buffers
 * @param spec reference execution parameters
 * @param caps capture slot array
 * @param out_pos output receiving matching endpoint
 * @return true when a match succeeded
 */
static bool ref_run(RefScratch* scratch, const RefRunSpec* spec, u64* caps, u32* out_pos) {
    u64 cells = static_cast(u64, spec->code_len) * (spec->text->length + 1U);
    TEST_ASSERT(byte_buffer_resize(scratch->visited, cells) == STATUS_OK);
    u8* visited = byte_buffer_mutable_data(scratch->visited);
    memset(visited, 0, cells);
    u64 stack_bytes = (cells * 2U + 4U) * static_cast(u64, sizeof(RefEnt));
    TEST_ASSERT(byte_buffer_resize(scratch->stack, stack_bytes) == STATUS_OK);
    RefEnt* stack = reinterpret_cast(RefEnt*, byte_buffer_mutable_data(scratch->stack));
    u32 stack_ptr = 0U;
    RefVmState vm_state = {
        .stack = stack,
        .stack_ptr = &stack_ptr,
        .visited = visited,
        .caps = caps,
    };
    stack[stack_ptr] = (RefEnt){ .pc = 0U, .pos = spec->start, .slot = REF_NONE, .val = 0U };
    stack_ptr += 1U;
    while (stack_ptr > 0U) {
        stack_ptr -= 1U;
        RefEnt entry = stack[stack_ptr];
        if (entry.slot != REF_NONE) {
            caps[entry.slot] = entry.val;
            continue;
        }
        if (ref_run_thread(spec, &vm_state, entry, out_pos)) {
            return true;
        }
    }
    return false;
}

/**
 * reset all reference capture slots to the unset sentinel.
 *
 * @param caps capture slot array of length SLOT_NONE_COUNT
 */
static void ref_caps_clear(u64* caps) {
    for (u32 index = 0U; index < SLOT_NONE_COUNT; index += 1U) {
        caps[index] = UINT64_MAX;
    }
}

typedef struct {
    const RefProg* prog;
    const RefText* text;
    u32 from;
    u32 bound;
    u32 must_end;
    bool anchored;
} RefQuery;

/**
 * search forward with the reference VM according to query bounds.
 *
 * @param scratch reusable VM scratch buffers
 * @param query search range and anchoring options
 * @param caps output capture slot array
 * @return true when a match was found
 */
static bool ref_find_fwd(RefScratch* scratch, const RefQuery* query, u64* caps) {
    if (query->from > query->bound) {
        return false;
    }
    u32 start = query->from;
    for (;;) {
        ref_caps_clear(caps);
        u32 end = 0U;
        RefRunSpec spec = {
            .code = query->prog->fwd,
            .code_len = query->prog->flen,
            .text = query->text,
            .backward = false,
            .start = start,
            .bound = query->bound,
            .must_end = query->must_end,
        };
        if (ref_run(scratch, &spec, caps, &end)) {
            caps[0] = start;
            caps[1] = end;
            return true;
        }
        bool cannot_advance = query->anchored || start >= query->text->length;
        u32 step = query->text->tlen[start];
        if (cannot_advance || step == 0U) {
            return false;
        }
        if (start + step > query->bound) {
            return false;
        }
        start += step;
    }
}

/**
 * search backward with the reference VM and recover canonical forward capture groups.
 *
 * @param scratch reusable VM scratch buffers
 * @param query search range where from is upper bound and bound is lower bound
 * @param caps output capture slot array
 * @return true when a match was found
 */
static bool ref_find_back(RefScratch* scratch, const RefQuery* query, u64* caps) {
    if (query->from < query->bound) {
        return false;
    }
    u32 end = query->from;
    for (;;) {
        u64 temp_caps[SLOT_NONE_COUNT];
        ref_caps_clear(temp_caps);
        u32 start = 0U;
        RefRunSpec spec = {
            .code = query->prog->rev,
            .code_len = query->prog->rlen,
            .text = query->text,
            .backward = true,
            .start = end,
            .bound = query->bound,
            .must_end = REF_NONE,
        };
        if (ref_run(scratch, &spec, temp_caps, &start)) {
            RefQuery fwd_query = {
                .prog = query->prog,
                .text = query->text,
                .from = start,
                .bound = end,
                .must_end = end,
                .anchored = true,
            };
            TEST_ASSERT(ref_find_fwd(scratch, &fwd_query, caps));
            return true;
        }
        bool cannot_advance = end == 0U || query->text->plen[end] == 0U;
        if (cannot_advance || end - query->text->plen[end] < query->bound) {
            return false;
        }
        end -= query->text->plen[end];
    }
}

/**
 * finalize the root fragment into forward and reverse reference programs with dense group slots.
 *
 * @param gen completed generator state
 * @param prog output reference program
 */
static void build_prog(const Gen* gen, RefProg* prog) {
    const Frag* frag = &gen->frags[0];
    prog->groups = frag->gid_count;
    prog->flen = 0U;
    for (u32 index = 0U; index < frag->flen; index += 1U) {
        RefInst inst = frag->fcode[index];
        if (inst.op == R_SAVE) {
            u32 uid = static_cast(u32, inst.first) >> 1;
            u32 group_idx = 0U;
            while (frag->gids[group_idx] != uid) {
                group_idx += 1U;
                TEST_ASSERT(group_idx < frag->gid_count);
            }
            u32 slot_bit = static_cast(u32, inst.first) & 1U;
            inst.first = static_cast(i32, 2U * (group_idx + 1U) + slot_bit);
        }
        prog->fwd[prog->flen] = inst;
        prog->flen += 1U;
    }
    prog->fwd[prog->flen] = (RefInst){ .op = R_MATCH, .first = 0, .second = 0 };
    prog->flen += 1U;
    memcpy(prog->rev, frag->rcode, frag->rlen * sizeof(RefInst));
    prog->rlen = frag->rlen;
    prog->rev[prog->rlen] = (RefInst){ .op = R_MATCH, .first = 0, .second = 0 };
    prog->rlen += 1U;
}

static const char* const TEXT_PIECES[] = {
    "a",    "b",    "c",    "1",    " ",    "\n", "_", "\xE6\x97\xA5", "\xC3\xA9", "\x80",
    "\xE6", "\x97", "\xFF", "\xC3", "\xA9", "a",  "b", "\xA5",         "\xE6\x97",
};
constexpr u32 TEXT_PIECE_COUNT = 19;

/**
 * generate a random byte string containing valid ASCII, UTF-8, and invalid byte fragments.
 *
 * @param out destination buffer of at least TEXT_MAX bytes
 * @param rng non-null generator state
 * @return number of bytes written
 */
static u32 gen_text(u8* out, u64* rng) {
    u32 target = rng_below(rng, 24U);
    u32 length = 0U;
    while (length < target) {
        const char* piece = TEXT_PIECES[rng_below(rng, TEXT_PIECE_COUNT)];
        u32 piece_len = static_cast(u32, strlen(piece));
        if (length + piece_len > TEXT_MAX) {
            break;
        }
        memcpy(out + length, piece, piece_len);
        length += piece_len;
    }
    return length;
}

/**
 * load bytes into a buffer across multiple small random piece edits.
 *
 * @param fx regex fixture receiving the populated buffer
 * @param bytes source bytes
 * @param length byte count in bytes
 * @param rng non-null generator state
 */
static void build_fragmented(RegexFixture* fx, const u8* bytes, u32 length, u64* rng) {
    TEST_ASSERT(buffer_create_empty(test_allocator(), &fx->buf) == STATUS_OK);
    u32 starts[TEXT_MAX + 2];
    u32 count = 0U;
    u32 offset = 0U;
    while (offset < length) {
        starts[count] = offset;
        count += 1U;
        offset += 1U + rng_below(rng, 4U);
    }
    starts[count] = length;
    for (u32 index = count; index > 0U; index -= 1U) {
        UndoId id = UNDO_NULL;
        u32 low = starts[index - 1U];
        ByteSlice piece = slice_from_parts(bytes + low, starts[index] - low);
        TEST_ASSERT(
            buffer_apply_edit(fx->buf, (BufferApplySpec){ .text = piece }, &id) == STATUS_OK
        );
    }
    TEST_ASSERT(buffer_total_bytes(fx->buf) == length);
    u8 back[TEXT_MAX + 1];
    if (length > 0U) {
        TEST_ASSERT(buffer_read(fx->buf, 0U, length, back) == STATUS_OK);
        TEST_ASSERT(memcmp(back, bytes, length) == 0);
    }
    fx->text = buffer_text_source(fx->buf);
}

/**
 * choose a random decoded token boundary offset in text.
 *
 * @param text decoded reference text
 * @param rng non-null generator state
 * @return byte offset on a token boundary
 */
static u32 random_boundary(const RefText* text, u64* rng) {
    u32 bounds[TEXT_MAX + 2];
    u32 count = 0U;
    bounds[count] = 0U;
    count += 1U;
    u32 offset = 0U;
    while (offset < text->length) {
        offset += text->tlen[offset];
        bounds[count] = offset;
        count += 1U;
    }
    return bounds[rng_below(rng, count)];
}

/**
 * compare a RegexMatch capture array against reference capture slot pairs.
 *
 * @param match engine match result
 * @param caps reference capture slot array
 * @param groups number of capturing groups excluding group 0
 * @return true when every group matches identically
 */
static bool same_match(const RegexMatch* match, const u64* caps, u32 groups) {
    for (u32 group = 0U; group <= groups; group += 1U) {
        bool is_set = caps[2U * group] != UINT64_MAX && caps[2U * group + 1U] != UINT64_MAX;
        if (match->group[group].set != is_set) {
            return false;
        }
        if (is_set) {
            bool start_ok = match->group[group].start == caps[2U * group];
            bool end_ok = match->group[group].end == caps[2U * group + 1U];
            if (!start_ok || !end_ok) {
                return false;
            }
        }
    }
    for (u32 group = groups + 1U; group < REGEX_MAX_GROUPS; group += 1U) {
        if (match->group[group].set) {
            return false;
        }
    }
    return true;
}

/**
 * print a failing pattern and hex-encoded input text to stderr.
 *
 * @param frag root regex fragment
 * @param text decoded reference text
 */
static void dump_case(const Frag* frag, const RefText* text) {
    fprintf(
        stderr, "pattern: %.*s\ntext:", static_cast(int, frag->pat_len),
        reinterpret_cast(const char*, frag->pat)
    );
    for (u32 index = 0U; index < text->length; index += 1U) {
        fprintf(stderr, " %02X", text->bytes[index]);
    }
    fprintf(stderr, "\n");
}

/**
 * step a regex search repeatedly with budget_bytes until it terminates.
 *
 * @param search active regex search handle
 * @param text buffer text source
 * @param budget_bytes maximum bytes processed per step
 * @param out output receiving the match when found
 * @return terminal search step result
 */
static RegexStep drive(RegexSearch* search, TextSource text, u64 budget_bytes, RegexMatch* out) {
    RegexBudget budget = { .max_bytes = budget_bytes, .deadline_ns = 0U };
    RegexStep step = REGEX_STEP_MORE;
    u32 guard = 0U;
    while (step == REGEX_STEP_MORE) {
        step = regex_search_step(search, text, budget);
        guard += 1U;
        TEST_ASSERT(guard < 100000U);
    }
    if (step == REGEX_STEP_FOUND) {
        *out = regex_search_match(search);
    }
    return step;
}

typedef struct {
    const Regex* compiled;
    const RefProg* prog;
    RefScratch* scratch;
    const RefText* text;
    TextSource source;
} CheckCtx;

/**
 * cross-check one forward regex search against the reference VM.
 *
 * @param context shared check context
 * @param rng non-null generator state
 * @param ok cumulative match flag cleared on mismatch
 */
static void check_forward(const CheckCtx* context, u64* rng, bool* ok) {
    u32 from = random_boundary(context->text, rng);
    u32 bound = random_boundary(context->text, rng);
    if (rng_below(rng, 3U) == 0U) {
        bound = context->text->length;
    }
    u64 caps[SLOT_NONE_COUNT];
    RefQuery query = {
        .prog = context->prog,
        .text = context->text,
        .from = from,
        .bound = bound,
        .must_end = REF_NONE,
        .anchored = false,
    };
    bool want = ref_find_fwd(context->scratch, &query, caps);
    RegexSearch* search = nullptr;
    RegexSearchSpec spec = {
        .direction = REGEX_DIR_FORWARD,
        .from_offset = from,
        .bound_offset = bound,
        .anchored = false,
    };
    TEST_ASSERT(
        regex_search_create(test_allocator(), context->compiled, spec, &search) == STATUS_OK
    );
    RegexMatch match = { 0 };
    RegexStep step = drive(search, context->source, 1U + rng_below(rng, 9U), &match);
    bool found_match = (step == REGEX_STEP_FOUND) == want;
    bool caps_ok = !want || same_match(&match, caps, context->prog->groups);
    if (!found_match || !caps_ok) {
        *ok = false;
    }
    regex_search_destroy(search);
}

/**
 * cross-check one backward regex search against the reference VM.
 *
 * @param context shared check context
 * @param rng non-null generator state
 * @param ok cumulative match flag cleared on mismatch
 */
static void check_backward(const CheckCtx* context, u64* rng, bool* ok) {
    u32 from = random_boundary(context->text, rng);
    u32 low = random_boundary(context->text, rng);
    if (rng_below(rng, 3U) == 0U) {
        low = 0U;
    }
    u64 caps[SLOT_NONE_COUNT];
    RefQuery query = {
        .prog = context->prog,
        .text = context->text,
        .from = from,
        .bound = low,
        .must_end = REF_NONE,
        .anchored = false,
    };
    bool want = ref_find_back(context->scratch, &query, caps);
    RegexSearch* search = nullptr;
    RegexSearchSpec spec = {
        .direction = REGEX_DIR_BACKWARD,
        .from_offset = from,
        .bound_offset = low,
        .anchored = false,
    };
    TEST_ASSERT(
        regex_search_create(test_allocator(), context->compiled, spec, &search) == STATUS_OK
    );
    RegexMatch match = { 0 };
    RegexStep step = drive(search, context->source, 1U + rng_below(rng, 9U), &match);
    bool found_match = (step == REGEX_STEP_FOUND) == want;
    bool caps_ok = !want || same_match(&match, caps, context->prog->groups);
    if (!found_match || !caps_ok) {
        *ok = false;
    }
    regex_search_destroy(search);
}

typedef struct {
    u32 next_from;
    u32 end;
    u32 last_end;
    bool has_last;
    bool done;
} RefIterState;

/**
 * advance the reference match iterator by one non-overlapping match.
 *
 * @param context shared check context
 * @param state iterator state updated in place
 * @param caps output capture slots when a match is returned
 * @return true when another reference match was produced
 */
static bool ref_iter_next(const CheckCtx* context, RefIterState* state, u64* caps) {
    while (!state->done) {
        RefQuery query = {
            .prog = context->prog,
            .text = context->text,
            .from = state->next_from,
            .bound = state->end,
            .must_end = REF_NONE,
            .anchored = false,
        };
        if (!ref_find_fwd(context->scratch, &query, caps)) {
            state->done = true;
            return false;
        }
        u32 match_start = static_cast(u32, caps[0]);
        u32 match_end = static_cast(u32, caps[1]);
        bool empty = match_start == match_end;
        u32 skip = 0U;
        if (empty && match_end < context->text->length) {
            skip = context->text->tlen[match_end];
        }
        bool dup_empty = empty && state->has_last;
        if (dup_empty && match_start == state->last_end) {
            if (skip == 0U || match_end >= state->end) {
                state->done = true;
                return false;
            }
            state->next_from = match_end + skip;
            continue;
        }
        state->has_last = true;
        state->last_end = match_end;
        state->next_from = match_end + skip;
        bool at_limit = skip == 0U || match_end >= state->end;
        if (empty && at_limit) {
            state->done = true;
        }
        return true;
    }
    return false;
}

/**
 * cross-check full regex iteration over a random sub-range against the reference VM.
 *
 * @param context shared check context
 * @param rng non-null generator state
 * @param ok cumulative match flag cleared on mismatch
 */
static void check_iteration(const CheckCtx* context, u64* rng, bool* ok) {
    u32 from = random_boundary(context->text, rng);
    u32 end = random_boundary(context->text, rng);
    if (rng_below(rng, 2U) == 0U) {
        from = 0U;
        end = context->text->length;
    }
    RegexIter* iter = nullptr;
    TEST_ASSERT(
        regex_iter_create(test_allocator(), context->compiled, from, end, &iter) == STATUS_OK
    );
    RegexBudget budget = { .max_bytes = 1U + rng_below(rng, 9U), .deadline_ns = 0U };
    RefIterState state = { .next_from = from, .end = end };
    u32 emitted = 0U;
    for (;;) {
        u64 caps[SLOT_NONE_COUNT];
        bool want = ref_iter_next(context, &state, caps);
        RegexMatch match = { 0 };
        RegexStep step = REGEX_STEP_MORE;
        u32 guard = 0U;
        while (step == REGEX_STEP_MORE) {
            step = regex_iter_next(iter, context->source, budget, &match);
            guard += 1U;
            TEST_ASSERT(guard < 100000U);
        }
        bool found_match = (step == REGEX_STEP_FOUND) == want;
        bool caps_ok = !want || same_match(&match, caps, context->prog->groups);
        if (!found_match || !caps_ok) {
            *ok = false;
            break;
        }
        if (!want) {
            break;
        }
        emitted += 1U;
        TEST_ASSERT(emitted < 200U);
    }
    regex_iter_destroy(iter);
}

/**
 * exercise forward, backward, and iterator matching across random trials on one text sample.
 *
 * @param gen_frag root regex fragment for failure diagnostics
 * @param compiled compiled regex under test
 * @param prog reference bytecode program
 * @param scratch reusable reference VM scratch buffers
 * @param rng non-null generator state
 */
static void run_text_round(
    const Frag* gen_frag,
    const Regex* compiled,
    const RefProg* prog,
    RefScratch* scratch,
    u64* rng
) {
    u8 bytes[TEXT_MAX + 1];
    u32 length = gen_text(bytes, rng);
    ByteBuffer* text_mem = nullptr;
    RefText* text = static_cast(RefText*, zeroed_alloc(&text_mem, sizeof(RefText)));
    ref_text_init(text, bytes, length);
    RegexFixture fx = { 0 };
    build_fragmented(&fx, bytes, length, rng);
    CheckCtx context = {
        .compiled = compiled,
        .prog = prog,
        .scratch = scratch,
        .text = text,
        .source = fx.text,
    };
    bool ok = true;
    for (u32 trial = 0U; trial < 3U; trial += 1U) {
        check_forward(&context, rng, &ok);
        check_backward(&context, rng, &ok);
        check_iteration(&context, rng, &ok);
    }
    if (!ok) {
        dump_case(gen_frag, text);
    }
    TEST_ASSERT(ok);
    regex_fixture_destroy(&fx);
    byte_buffer_destroy(text_mem);
}

/**
 * generate one random regex, compile it, and compare against the reference VM on random texts.
 *
 * @param seed seed identifier
 * @param case_idx case index within seed
 */
static void run_case(u64 seed, u32 case_idx) {
    u64 rng = seed * 0x100000001B3ULL + case_idx;
    ByteBuffer* gen_mem = nullptr;
    Gen* gen = static_cast(Gen*, zeroed_alloc(&gen_mem, sizeof(Gen)));
    u32 steps = 1U + rng_below(&rng, 14U);
    for (u32 index = 0U; index < steps; index += 1U) {
        gen_step(gen, &rng);
    }
    if (gen->count == 0U) {
        gen_atom(&gen->frags[0], &rng);
        gen->count = 1U;
    }
    gen_finish(gen, &rng);
    ByteBuffer* prog_mem = nullptr;
    RefProg* prog = static_cast(RefProg*, zeroed_alloc(&prog_mem, sizeof(RefProg)));
    build_prog(gen, prog);

    Regex* compiled = nullptr;
    RegexError error = { 0 };
    ByteSlice pattern = slice_from_parts(gen->frags[0].pat, gen->frags[0].pat_len);
    ExecStatus status = regex_compile(test_allocator(), pattern, &compiled, &error);
    if (status != STATUS_OK) {
        fprintf(
            stderr, "compile failed kind=%d off=%llu pattern: %.*s\n", static_cast(int, error.kind),
            static_cast(unsigned long long, error.offset), static_cast(int, gen->frags[0].pat_len),
            reinterpret_cast(const char*, gen->frags[0].pat)
        );
    }
    TEST_ASSERT(status == STATUS_OK);
    TEST_ASSERT(regex_group_count(compiled) == prog->groups + 1U);

    RefScratch scratch = { 0 };
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &scratch.visited) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &scratch.stack) == STATUS_OK);
    for (u32 round = 0U; round < 3U; round += 1U) {
        run_text_round(&gen->frags[0], compiled, prog, &scratch, &rng);
    }
    byte_buffer_destroy(scratch.visited);
    byte_buffer_destroy(scratch.stack);
    regex_destroy(compiled);
    byte_buffer_destroy(prog_mem);
    byte_buffer_destroy(gen_mem);
}

/**
 * run the regex differential fuzz test suite across all configured seeds.
 *
 * @return exit status code
 */
int main(void) {
    for (u32 seed = 1U; seed <= FUZZ_SEEDS; seed += 1U) {
        for (u32 case_idx = 0U; case_idx < FUZZ_CASES_PER_SEED; case_idx += 1U) {
            run_case(seed, case_idx);
        }
        fprintf(stdout, "PASS fuzz_regex seed %u\n", seed);
    }
    return 0;
}
