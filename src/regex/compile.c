#include "regex/regex_internal.h"

#include "core/mem.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>

typedef enum : uint8_t {
    TK_EMIT = 0,
    TK_ALT_MID,
    TK_PATCH_X,
    TK_SAVE,
    TK_COPIES,
    TK_OPT,
    TK_STAR_END,
    TK_PLUS,
    TK_PLUS_END,
} TaskKind;

typedef struct {
    uint32_t node;
    uint32_t a;
    uint32_t b;
    uint8_t kind;
    uint8_t greedy;
} Task;

typedef struct {
    const RxAst* ast;
    HeapBuf insts;
    HeapBuf tasks;
    uint32_t len;
    uint64_t work;
    bool reverse;
} Emitter;

static RxInst* inst_at(Emitter* e, uint32_t idx) {
    return (RxInst*)(void*)e->insts.data + idx;
}

static ExecStatus emit(Emitter* e, RxOp op, uint32_t x, uint32_t y, uint32_t* out_idx) {
    if (e->len >= REGEX_MAX_INSTS) {
        return STATUS_ERR_OVERFLOW;
    }
    RxInst inst = { .x = x, .y = y, .op = op };
    ExecStatus st = heap_buf_append(&e->insts, &inst, (uint64_t)sizeof(RxInst));
    if (st != STATUS_OK) {
        return st;
    }
    if (out_idx != nullptr) {
        *out_idx = e->len;
    }
    e->len += 1;
    return STATUS_OK;
}

static ExecStatus push_task(
    Emitter* e,
    TaskKind kind,
    uint32_t node,
    uint32_t a,
    uint32_t b,
    bool greedy
) {
    Task t = { .node = node, .a = a, .b = b, .kind = kind, .greedy = greedy ? 1U : 0U };
    return heap_buf_append(&e->tasks, &t, (uint64_t)sizeof(Task));
}

static ExecStatus emit_leaf(Emitter* e, const RxNode* n) {
    switch ((RxNodeKind)n->kind) {
    case RXN_CHAR:
        return emit(e, RXOP_CHAR, n->a, 0, nullptr);
    case RXN_RAW:
        return emit(e, RXOP_RAW, n->a, 0, nullptr);
    case RXN_ANY:
        return emit(e, RXOP_ANY, 0, 0, nullptr);
    case RXN_CLASS:
        return emit(e, RXOP_CLASS, n->a, 0, nullptr);
    case RXN_ASSERT:
        return emit(e, RXOP_ASSERT, n->flag, 0, nullptr);
    case RXN_EMPTY:
    case RXN_CAT:
    case RXN_ALT:
    case RXN_REPEAT:
    case RXN_GROUP:
        break;
    }
    assert(false);
    return STATUS_ERR_INVALID;
}

static ExecStatus expand_repeat(Emitter* e, const RxNode* n) {
    bool greedy = n->flag != 0;
    uint32_t child = n->a;
    ExecStatus st = STATUS_OK;
    if (n->max == RX_REPEAT_INF && n->min == 0) {
        uint32_t split = 0;
        uint32_t next = e->len + 1;
        st = emit(e, RXOP_SPLIT, greedy ? next : RX_NONE, greedy ? RX_NONE : next, &split);
        if (st != STATUS_OK) {
            return st;
        }
        st = push_task(e, TK_STAR_END, 0, split, 0, greedy);
        if (st != STATUS_OK) {
            return st;
        }
        return push_task(e, TK_EMIT, child, 0, 0, false);
    }
    if (n->max == RX_REPEAT_INF) {
        st = push_task(e, TK_PLUS, child, 0, 0, greedy);
        if (st != STATUS_OK) {
            return st;
        }
        return push_task(e, TK_COPIES, child, (uint32_t)n->min - 1U, 0, false);
    }
    if (n->max > n->min) {
        st = push_task(e, TK_OPT, child, (uint32_t)(n->max - n->min), RX_NONE, greedy);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return push_task(e, TK_COPIES, child, n->min, 0, false);
}

static ExecStatus expand_node(Emitter* e, uint32_t idx) {
    const RxNode* n = rx_ast_node(e->ast, idx);
    switch ((RxNodeKind)n->kind) {
    case RXN_EMPTY:
        return STATUS_OK;
    case RXN_CHAR:
    case RXN_RAW:
    case RXN_ANY:
    case RXN_CLASS:
    case RXN_ASSERT:
        return emit_leaf(e, n);
    case RXN_CAT: {
        uint32_t first = e->reverse ? n->b : n->a;
        uint32_t second = e->reverse ? n->a : n->b;
        ExecStatus st = push_task(e, TK_EMIT, second, 0, 0, false);
        if (st != STATUS_OK) {
            return st;
        }
        return push_task(e, TK_EMIT, first, 0, 0, false);
    }
    case RXN_ALT: {
        uint32_t split = 0;
        ExecStatus st = emit(e, RXOP_SPLIT, e->len + 1, RX_NONE, &split);
        if (st != STATUS_OK) {
            return st;
        }
        st = push_task(e, TK_ALT_MID, n->b, split, 0, false);
        if (st != STATUS_OK) {
            return st;
        }
        return push_task(e, TK_EMIT, n->a, 0, 0, false);
    }
    case RXN_REPEAT:
        return expand_repeat(e, n);
    case RXN_GROUP: {
        if (n->flag == 0 || e->reverse) {
            return push_task(e, TK_EMIT, n->a, 0, 0, false);
        }
        ExecStatus st = emit(e, RXOP_SAVE, n->b * 2U, 0, nullptr);
        if (st != STATUS_OK) {
            return st;
        }
        st = push_task(e, TK_SAVE, 0, n->b * 2U + 1U, 0, false);
        if (st != STATUS_OK) {
            return st;
        }
        return push_task(e, TK_EMIT, n->a, 0, 0, false);
    }
    }
    assert(false);
    return STATUS_ERR_INVALID;
}

static ExecStatus run_opt(Emitter* e, const Task* t) {
    bool greedy = t->greedy != 0;
    if (t->a > 0) {
        uint32_t split = 0;
        uint32_t next = e->len + 1;
        ExecStatus st = emit(
            e, RXOP_SPLIT, greedy ? next : t->b, greedy ? t->b : next, &split
        );
        if (st != STATUS_OK) {
            return st;
        }
        st = push_task(e, TK_OPT, t->node, t->a - 1U, split, greedy);
        if (st != STATUS_OK) {
            return st;
        }
        return push_task(e, TK_EMIT, t->node, 0, 0, false);
    }
    uint32_t cur = t->b;
    while (cur != RX_NONE) {
        RxInst* inst = inst_at(e, cur);
        uint32_t* field = greedy ? &inst->y : &inst->x;
        uint32_t next = *field;
        *field = e->len;
        cur = next;
    }
    return STATUS_OK;
}

static ExecStatus run_task(Emitter* e, const Task* t) {
    switch ((TaskKind)t->kind) {
    case TK_EMIT:
        return expand_node(e, t->node);
    case TK_ALT_MID: {
        uint32_t jmp = 0;
        ExecStatus st = emit(e, RXOP_JMP, RX_NONE, 0, &jmp);
        if (st != STATUS_OK) {
            return st;
        }
        inst_at(e, t->a)->y = e->len;
        st = push_task(e, TK_PATCH_X, 0, jmp, 0, false);
        if (st != STATUS_OK) {
            return st;
        }
        return push_task(e, TK_EMIT, t->node, 0, 0, false);
    }
    case TK_PATCH_X:
        inst_at(e, t->a)->x = e->len;
        return STATUS_OK;
    case TK_SAVE:
        return emit(e, RXOP_SAVE, t->a, 0, nullptr);
    case TK_COPIES: {
        if (t->a == 0) {
            return STATUS_OK;
        }
        ExecStatus st = push_task(e, TK_COPIES, t->node, t->a - 1U, 0, false);
        if (st != STATUS_OK) {
            return st;
        }
        return push_task(e, TK_EMIT, t->node, 0, 0, false);
    }
    case TK_OPT:
        return run_opt(e, t);
    case TK_STAR_END: {
        ExecStatus st = emit(e, RXOP_JMP, t->a, 0, nullptr);
        if (st != STATUS_OK) {
            return st;
        }
        if (t->greedy != 0) {
            inst_at(e, t->a)->y = e->len;
        } else {
            inst_at(e, t->a)->x = e->len;
        }
        return STATUS_OK;
    }
    case TK_PLUS: {
        ExecStatus st = push_task(e, TK_PLUS_END, 0, e->len, 0, t->greedy != 0);
        if (st != STATUS_OK) {
            return st;
        }
        return push_task(e, TK_EMIT, t->node, 0, 0, false);
    }
    case TK_PLUS_END: {
        uint32_t next = e->len + 1;
        if (t->greedy != 0) {
            return emit(e, RXOP_SPLIT, t->a, next, nullptr);
        }
        return emit(e, RXOP_SPLIT, next, t->a, nullptr);
    }
    }
    assert(false);
    return STATUS_ERR_INVALID;
}

static ExecStatus drain_tasks(Emitter* e) {
    while (e->tasks.len > 0) {
        if (e->work >= RX_MAX_WORK) {
            return STATUS_ERR_OVERFLOW;
        }
        e->work += 1;
        e->tasks.len -= (uint64_t)sizeof(Task);
        Task t = *(const Task*)(const void*)(e->tasks.data + e->tasks.len);
        ExecStatus st = run_task(e, &t);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus build_program(const RxAst* ast, bool reverse, HeapBuf* out, uint32_t* out_len) {
    Emitter e = { .ast = ast, .len = 0, .work = 0, .reverse = reverse };
    heap_buf_init(&e.insts);
    heap_buf_init(&e.tasks);
    ExecStatus st = emit(&e, RXOP_SAVE, 0, 0, nullptr);
    if (st == STATUS_OK) {
        st = push_task(&e, TK_EMIT, ast->root, 0, 0, false);
    }
    if (st == STATUS_OK) {
        st = drain_tasks(&e);
    }
    if (st == STATUS_OK) {
        st = emit(&e, RXOP_SAVE, 1, 0, nullptr);
    }
    if (st == STATUS_OK) {
        st = emit(&e, RXOP_MATCH, 0, 0, nullptr);
    }
    heap_buf_destroy(&e.tasks);
    if (st != STATUS_OK) {
        heap_buf_destroy(&e.insts);
        return st;
    }
    *out = e.insts;
    *out_len = e.len;
    return STATUS_OK;
}

static void extract_prefix(Regex* re) {
    const RxInst* prog = rx_prog_insts(&re->fwd);
    re->prefix_len = 0;
    for (uint32_t pc = 0; pc < re->fwd_len; pc += 1) {
        if (prog[pc].op == RXOP_SAVE) {
            continue;
        }
        if (prog[pc].op != RXOP_CHAR) {
            return;
        }
        uint8_t enc[4] = { 0 };
        uint8_t n = utf8_encode(prog[pc].x, enc);
        if (n == 0 || (uint32_t)re->prefix_len + n > REGEX_PREFIX_MAX) {
            return;
        }
        for (uint8_t i = 0; i < n; i += 1) {
            re->prefix[re->prefix_len + i] = enc[i];
        }
        re->prefix_len = u8_from_u32((uint32_t)re->prefix_len + n);
    }
}

ExecStatus rx_compile_ast(RxAst* ast, Regex* re, RegexError* err) {
    ExecStatus st = build_program(ast, false, &re->fwd, &re->fwd_len);
    if (st == STATUS_OK) {
        st = build_program(ast, true, &re->rev, &re->rev_len);
        if (st != STATUS_OK) {
            heap_buf_destroy(&re->fwd);
        }
    }
    if (st == STATUS_ERR_OVERFLOW) {
        *err = (RegexError){ .kind = REGEX_ERR_TOO_LARGE, .offset = 0 };
        return STATUS_ERR_INVALID;
    }
    if (st != STATUS_OK) {
        return st;
    }
    re->ranges = ast->ranges;
    re->classes = ast->classes;
    heap_buf_init(&ast->ranges);
    heap_buf_init(&ast->classes);
    re->group_count = ast->group_count + 1U;
    extract_prefix(re);
    return STATUS_OK;
}

ExecStatus regex_compile(Regex* re, ByteSlice pattern, RegexError* err) {
    assert(re != nullptr);
    assert(err != nullptr);
    *re = (Regex){ 0 };
    heap_buf_init(&re->fwd);
    heap_buf_init(&re->rev);
    heap_buf_init(&re->ranges);
    heap_buf_init(&re->classes);
    RxAst ast;
    rx_ast_init(&ast);
    ExecStatus st = rx_parse(&ast, pattern, err);
    if (st == STATUS_OK) {
        st = rx_compile_ast(&ast, re, err);
    }
    rx_ast_destroy(&ast);
    if (st != STATUS_OK) {
        regex_destroy(re);
    }
    return st;
}

void regex_destroy(Regex* re) {
    assert(re != nullptr);
    heap_buf_destroy(&re->fwd);
    heap_buf_destroy(&re->rev);
    heap_buf_destroy(&re->ranges);
    heap_buf_destroy(&re->classes);
    re->fwd_len = 0;
    re->rev_len = 0;
    re->group_count = 0;
    re->prefix_len = 0;
}

void rx_ast_init(RxAst* ast) {
    heap_buf_init(&ast->nodes);
    heap_buf_init(&ast->ranges);
    heap_buf_init(&ast->classes);
    ast->root = 0;
    ast->group_count = 0;
}

void rx_ast_destroy(RxAst* ast) {
    heap_buf_destroy(&ast->nodes);
    heap_buf_destroy(&ast->ranges);
    heap_buf_destroy(&ast->classes);
}

ExecStatus rx_ast_add(RxAst* ast, RxNode node, uint32_t* out_idx) {
    uint64_t count = ast->nodes.len / (uint64_t)sizeof(RxNode);
    if (count >= RX_NONE - 1) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus st = heap_buf_append(&ast->nodes, &node, (uint64_t)sizeof(RxNode));
    if (st != STATUS_OK) {
        return st;
    }
    *out_idx = u32_from_u64(count);
    return STATUS_OK;
}

bool rx_class_has(const Regex* re, uint32_t class_idx, uint32_t cp) {
    const RxClass* cls = &rx_classes(re)[class_idx];
    if (cp < 128) {
        return ((cls->ascii[cp >> 6] >> (cp & 63U)) & 1ULL) != 0;
    }
    const RxRange* r = rx_ranges(re) + cls->first;
    uint32_t lo = 0;
    uint32_t hi = cls->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (cp < r[mid].lo) {
            hi = mid;
        } else if (cp > r[mid].hi) {
            lo = mid + 1;
        } else {
            return true;
        }
    }
    return false;
}

bool rx_is_word_byte(uint8_t b) {
    return (b >= '0' && b <= '9') || (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || b == '_';
}
