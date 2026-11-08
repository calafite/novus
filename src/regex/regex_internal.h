#pragma once

#include "regex/regex.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t RX_NONE = UINT32_MAX;
constexpr uint32_t RX_EMPTY_NODE = 0;
constexpr uint16_t RX_REPEAT_INF = UINT16_MAX;
constexpr uint32_t RX_MAX_CODEPOINT = 0x10FFFF;
constexpr uint64_t RX_MAX_WORK = 1ULL << 22;

typedef enum : uint8_t {
    RXN_EMPTY = 0,
    RXN_CHAR,
    RXN_RAW,
    RXN_ANY,
    RXN_CLASS,
    RXN_ASSERT,
    RXN_CAT,
    RXN_ALT,
    RXN_REPEAT,
    RXN_GROUP,
} RxNodeKind;

typedef enum : uint8_t {
    RXA_BOL = 0,
    RXA_EOL,
    RXA_WORD,
    RXA_NOT_WORD,
} RxAssertKind;

typedef enum : uint8_t {
    RXOP_CHAR = 0,
    RXOP_RAW,
    RXOP_ANY,
    RXOP_CLASS,
    RXOP_SPLIT,
    RXOP_JMP,
    RXOP_SAVE,
    RXOP_ASSERT,
    RXOP_MATCH,
} RxOp;

typedef struct {
    uint32_t a;
    uint32_t b;
    uint16_t min;
    uint16_t max;
    uint8_t kind;
    uint8_t flag;
} RxNode;

static_assert(sizeof(RxNode) == 16);

typedef struct {
    uint32_t x;
    uint32_t y;
    uint8_t op;
} RxInst;

typedef struct {
    uint32_t lo;
    uint32_t hi;
} RxRange;

typedef struct {
    uint32_t first;
    uint32_t count;
    uint64_t ascii[2];
} RxClass;

typedef struct {
    HeapBuf nodes;
    HeapBuf ranges;
    HeapBuf classes;
    uint32_t root;
    uint32_t group_count;
} RxAst;

void rx_ast_init(RxAst* ast);
void rx_ast_destroy(RxAst* ast);
[[nodiscard]] ExecStatus rx_ast_add(RxAst* ast, RxNode node, uint32_t* out_idx);
static inline const RxNode* rx_ast_node(const RxAst* ast, uint32_t idx) {
    return (const RxNode*)(const void*)ast->nodes.data + idx;
}

[[nodiscard]] ExecStatus rx_parse(RxAst* ast, ByteSlice pattern, RegexError* err);
[[nodiscard]] ExecStatus rx_compile_ast(RxAst* ast, Regex* re, RegexError* err);

static inline const RxInst* rx_prog_insts(const HeapBuf* buf) {
    return (const RxInst*)(const void*)buf->data;
}

static inline const RxClass* rx_classes(const Regex* re) {
    return (const RxClass*)(const void*)re->classes.data;
}

static inline const RxRange* rx_ranges(const Regex* re) {
    return (const RxRange*)(const void*)re->ranges.data;
}

bool rx_class_has(const Regex* re, uint32_t class_idx, uint32_t cp);
bool rx_is_word_byte(uint8_t b);
uint8_t rx_token_len_at(RegexText text, uint64_t pos);
