/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/text_source.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "regex/regex.h"

#include <stdint.h>

constexpr u32 RX_NONE = UINT32_MAX;
constexpr u32 RX_EMPTY_NODE = 0;
constexpr u16 RX_REPEAT_INF = UINT16_MAX;
constexpr u32 RX_MAX_CODEPOINT = 0x10FFFF;
constexpr u64 RX_MAX_WORK = 1ULL << 22;

typedef enum : u8 {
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

typedef enum : u8 {
    RXA_BOL = 0,
    RXA_EOL,
    RXA_WORD,
    RXA_NOT_WORD,
} RxAssertKind;

typedef enum : u8 {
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
    u32 first;
    u32 second;
    u16 minimum;
    u16 maximum;
    u8 kind;
    u8 flag;
} RxNode;

static_assert(sizeof(RxNode) == 16);

typedef struct {
    u32 first;
    u32 second;
    u8 opcode;
} RxInst;

typedef struct {
    u32 low;
    u32 high;
} RxRange;

typedef struct {
    u32 first;
    u32 count;
    u64 ascii[2];
} RxClass;

struct Regex {
    Allocator allocator;
    ByteBuffer* forward;
    ByteBuffer* reverse;
    ByteBuffer* ranges;
    ByteBuffer* classes;
    u32 forward_count;
    u32 reverse_count;
    u32 group_count;
    u8 prefix[REGEX_PREFIX_MAX];
    u8 prefix_length;
};

typedef struct {
    Allocator allocator;
    ByteBuffer* nodes;
    ByteBuffer* ranges;
    ByteBuffer* classes;
    u32 root;
    u32 group_count;
} RxAst;

/**
 * initialize an empty syntax tree backed by allocator.
 *
 * @param ast non-null syntax tree to initialize
 * @param allocator valid allocator owning the syntax tree buffers
 * @return execution status; STATUS_OK on success or an allocation error
 */
[[nodiscard]] ExecStatus rx_ast_init(RxAst* ast, Allocator allocator);

/**
 * release all buffers owned by a syntax tree.
 *
 * @param ast non-null syntax tree to destroy
 */
void rx_ast_destroy(RxAst* ast);

/**
 * append a node to a syntax tree and return its node index.
 *
 * @param ast non-null target syntax tree
 * @param node node payload to append
 * @param out_index non-null output receiving the appended node index
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus rx_ast_add(RxAst* ast, RxNode node, u32* out_index);

/**
 * return a read-only pointer to a syntax tree node by index.
 *
 * @param ast non-null syntax tree
 * @param node_index valid node index inside ast
 * @return read-only pointer to the requested node
 */
[[nodiscard]] static inline const RxNode* rx_ast_node(const RxAst* ast, u32 node_index) {
    return reinterpret_cast(const RxNode*, static_cast(const void*, byte_buffer_data(ast->nodes)))
           + node_index;
}

/**
 * return a mutable pointer to a syntax tree node by index.
 *
 * @param ast non-null syntax tree
 * @param node_index valid node index inside ast
 * @return mutable pointer to the requested node
 */
[[nodiscard]] static inline RxNode* rx_ast_node_mut(RxAst* ast, u32 node_index) {
    return reinterpret_cast(RxNode*, static_cast(void*, byte_buffer_mutable_data(ast->nodes)))
           + node_index;
}

/**
 * append raw bytes from an arbitrary value pointer into a byte buffer.
 *
 * @param buffer non-null destination byte buffer
 * @param data pointer to source bytes
 * @param size byte count to append
 * @return execution status from byte_buffer_append
 */
[[nodiscard]] static inline ExecStatus rx_buffer_append(
    ByteBuffer* buffer,
    const void* data,
    u64 size
) {
    return byte_buffer_append(buffer, slice_from_parts(reinterpret_cast(const u8*, data), size));
}

/**
 * parse a pattern slice into an initialized syntax tree.
 *
 * @param ast non-null initialized syntax tree
 * @param pattern pattern bytes to parse
 * @param out_error non-null output receiving parse errors
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus rx_parse(RxAst* ast, ByteSlice pattern, RegexError* out_error);

/**
 * compile a parsed syntax tree into forward and reverse bytecode programs.
 *
 * transfers ownership of ast ranges and classes into regex on success.
 *
 * @param ast non-null parsed syntax tree
 * @param regex non-null destination compiled regex handle
 * @param out_error non-null output receiving compilation errors
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus rx_compile_ast(RxAst* ast, Regex* regex, RegexError* out_error);

/**
 * return a read-only pointer to compiled bytecode instructions.
 *
 * @param buffer non-null byte buffer holding RxInst entries
 * @return pointer to the first instruction
 */
[[nodiscard]] static inline const RxInst* rx_program_insts(const ByteBuffer* buffer) {
    return reinterpret_cast(const RxInst*, static_cast(const void*, byte_buffer_data(buffer)));
}

/**
 * return a read-only pointer to compiled character class descriptors.
 *
 * @param regex non-null compiled regex handle
 * @return pointer to the first class descriptor
 */
[[nodiscard]] static inline const RxClass* rx_classes(const Regex* regex) {
    return reinterpret_cast(
        const RxClass*, static_cast(const void*, byte_buffer_data(regex->classes))
    );
}

/**
 * return a read-only pointer to compiled character class ranges.
 *
 * @param regex non-null compiled regex handle
 * @return pointer to the first range entry
 */
[[nodiscard]] static inline const RxRange* rx_ranges(const Regex* regex) {
    return reinterpret_cast(
        const RxRange*, static_cast(const void*, byte_buffer_data(regex->ranges))
    );
}

/**
 * test whether a Unicode codepoint belongs to a compiled character class.
 *
 * @param regex non-null compiled regex handle
 * @param class_index index into the regex class table
 * @param codepoint Unicode scalar value to test
 * @return true when codepoint is contained in the class
 */
[[nodiscard]] bool rx_class_has(const Regex* regex, u32 class_index, u32 codepoint);

/**
 * test whether an ASCII byte counts as a regex word character.
 *
 * @param byte byte value to classify
 * @return true for ASCII digits, letters, and underscore
 */
[[nodiscard]] bool rx_is_word_byte(u8 byte);

/**
 * return the byte length of the UTF-8 token or raw invalid byte at offset.
 *
 * @param source valid text source
 * @param offset byte offset within source
 * @return token length in bytes, or zero when offset is at or past end
 */
[[nodiscard]] u8 rx_token_len_at(TextSource source, u64 offset);
