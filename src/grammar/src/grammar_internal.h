/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-30
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/text_source.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/dl.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "grammar/parse.h"

typedef struct TSParser TSParser;
typedef struct TSTree TSTree;
typedef struct TSQueryCursor TSQueryCursor;

typedef enum : u8 {
    PRED_EQ = 0,
    PRED_NOT_EQ,
    PRED_MATCH,
    PRED_NOT_MATCH,
    PRED_ANY_OF,
    PRED_NOT_ANY_OF,
} PredKind;

typedef struct {
    u32 off;
    u32 len;
} StrRef;

typedef struct {
    PredKind kind;
    bool anchor_start;
    bool anchor_end;
    u32 capture;
    u32 rhs_capture;
    u32 rhs_first;
    u32 rhs_count;
} PredRec;

typedef struct {
    u32 first;
    u32 count;
    bool disabled;
} PatternPreds;

typedef struct {
    GrammarId lang;
    GrammarRuleKind kind;
    bool catalog_default;
    u8 len;
    u8 text[GRAMMAR_RULE_MAX];
} GrammarRule;

struct GrammarQuery {
    Allocator allocator;
    TSQuery* query;
    ByteBuffer* captures;
    ByteBuffer* patterns;
    ByteBuffer* preds;
    ByteBuffer* strs;
    ByteBuffer* pool;
    ByteBuffer* regexes;
};

struct GrammarLang {
    u8 name[GRAMMAR_NAME_MAX];
    u8 name_len;
    bool loaded;
    DynamicLib* dl;
    const TSLanguage* language;
    GrammarQuery hl;
    ByteBuffer* highlights_path;
};

struct GrammarRegistry {
    Allocator allocator;
    ByteBuffer* langs;
    ByteBuffer* rules;
};

typedef struct {
    Allocator allocator;
    ByteBuffer* intervals;
    ByteBuffer* heap;
    ByteBuffer* text_a;
    ByteBuffer* text_b;
    ByteBuffer* out;
} GhlScratch;

struct GrammarParse {
    Allocator allocator;
    TSParser* parser;
    TSTree* tree;
    TSQueryCursor* cursor;
    GrammarId lang;
    const GrammarRegistry* bound_registry;
    const Buffer* bound_buffer;
    ByteBuffer* lines;
    ByteBuffer* lines_next;
    ByteBuffer* edits;
    ByteBuffer* newlines;
    GhlScratch* hl;
    TextSource input_source;
    ByteSlice input_chunk;
    u64 input_chunk_start;
    u64 input_total;
    u64 text_len;
    u64 want;
    u64 deadline_ns;
    bool needs_parse;
    bool in_progress;
    bool mirror_valid;
};

typedef struct {
    GhlScratch* scratch;
    const GrammarQuery* query;
    TSQueryCursor* cursor;
    const TSTree* tree;
    TextSource source;
    ByteRange range;
} GhlCollectSpec;

/**
 * return a mutable pointer to the language record for id inside registry.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return mutable pointer to the language entry
 */
[[nodiscard]] GrammarLang* grammar_lang_mut(GrammarRegistry* registry, GrammarId id);

/**
 * allocate scratch storage reused across highlight collection calls.
 *
 * @param allocator valid allocator owning the scratch handle and backing buffers
 * @param out_scratch non-null output receiving the created scratch handle
 * @return STATUS_OK on success, or an invalid argument or allocation error
 */
[[nodiscard]] ExecStatus ghl_scratch_create(Allocator allocator, GhlScratch** out_scratch);

/**
 * release scratch storage allocated by ghl_scratch_create.
 *
 * safely ignores a null pointer.
 *
 * @param scratch scratch handle to destroy, or null for a no-op
 */
void ghl_scratch_destroy(GhlScratch* scratch);

/**
 * run a highlight query over spec.range and emit flattened UTF-8-safe spans.
 *
 * @param spec query, tree, text source, scratch buffers, and byte range
 * @param out_spans non-null output receiving borrowed span slice and count
 * @return STATUS_OK on success, or an allocation or text source error
 */
[[nodiscard]] ExecStatus ghl_collect(GhlCollectSpec spec, GrammarSpanList* out_spans);
