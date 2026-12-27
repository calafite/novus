/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/dl.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "regex/regex.h"
#include "syntax/lex.h"

#include <stdint.h>

typedef struct TSLanguage TSLanguage;
typedef struct TSQuery TSQuery;

constexpr uint32_t GRAMMAR_NAME_MAX = 32;
constexpr uint32_t GRAMMAR_RULE_MAX = 31;
constexpr uint32_t GRAMMAR_LANGS_MAX = 64;
constexpr uint32_t GRAMMAR_RULES_MAX = 512;
constexpr uint32_t GRAMMAR_SHEBANG_LINE_MAX = 128;
constexpr uint32_t GRAMMAR_IGNORED_NAME_MAX = 24;
constexpr uint32_t GRAMMAR_NONE_INDEX = UINT32_MAX;

typedef struct {
    uint32_t raw;
} GrammarId;

constexpr GrammarId GRAMMAR_NULL = { .raw = 0 };

static inline bool grammar_id_is_null(GrammarId id) {
    return id.raw == 0;
}

static inline bool grammar_id_eq(GrammarId a, GrammarId b) {
    return a.raw == b.raw;
}

typedef enum : uint8_t {
    GRAMMAR_RULE_EXT = 0,
    GRAMMAR_RULE_NAME,
    GRAMMAR_RULE_SHEBANG,
} GrammarRuleKind;

typedef struct {
    GrammarId lang;
    GrammarRuleKind kind;
    uint8_t len;
    uint8_t text[GRAMMAR_RULE_MAX];
} GrammarRule;

typedef enum : uint8_t {
    PRED_EQ = 0,
    PRED_NOT_EQ,
    PRED_MATCH,
    PRED_NOT_MATCH,
    PRED_ANY_OF,
    PRED_NOT_ANY_OF,
} PredKind;

typedef struct {
    uint32_t off;
    uint32_t len;
} StrRef;

/*
 * One predicate of a pattern. rhs_capture names the right operand when it is a capture
 * (GRAMMAR_NONE_INDEX otherwise). For the string forms rhs_first indexes GrammarQuery.strs and
 * rhs_count counts the operands (one except for any-of); for the match forms rhs_first indexes
 * GrammarQuery.regexes. A pattern anchored with ^ or $ had the anchor stripped into the flags,
 * because the regex engine anchors at line boundaries while a predicate anchors at its node.
 */
typedef struct {
    PredKind kind;
    bool anchor_start;
    bool anchor_end;
    uint32_t capture;
    uint32_t rhs_capture;
    uint32_t rhs_first;
    uint32_t rhs_count;
} PredRec;

typedef struct {
    uint32_t first;
    uint32_t count;
    bool disabled;
} PatternPreds;

typedef struct {
    TokenKind kind;
    bool active;
} CaptureMap;

/* A compiled highlight query with everything the collector needs, owned by its language. */
typedef struct {
    TSQuery* query;
    HeapBuf captures;
    HeapBuf patterns;
    HeapBuf preds;
    HeapBuf strs;
    HeapBuf pool;
    HeapBuf regexes;
} GrammarQuery;

typedef struct {
    uint8_t name[GRAMMAR_NAME_MAX];
    uint8_t name_len;
    bool loaded;
    DynamicLib* dl;
    const TSLanguage* language;
    GrammarQuery hl;
    HeapBuf highlights_path;
} GrammarLang;

typedef struct {
    HeapBuf langs;
    HeapBuf rules;
} GrammarRegistry;

typedef enum : uint8_t {
    GRAMMAR_OK = 0,
    GRAMMAR_ERR_UNSUPPORTED,
    GRAMMAR_ERR_ALREADY_LOADED,
    GRAMMAR_ERR_NOT_LOADED,
    GRAMMAR_ERR_MISSING_FILE,
    GRAMMAR_ERR_LOADER,
    GRAMMAR_ERR_SYMBOL,
    GRAMMAR_ERR_ABI,
    GRAMMAR_ERR_QUERY,
    GRAMMAR_ERR_UNREADABLE,
} GrammarError;

typedef enum : uint8_t {
    QUERY_ERR_SYNTAX = 0,
    QUERY_ERR_NODE_TYPE,
    QUERY_ERR_FIELD,
    QUERY_ERR_CAPTURE,
    QUERY_ERR_STRUCTURE,
    QUERY_ERR_LANGUAGE,
} QueryErrorKind;

/* The recoverable details of a failed or noteworthy load, for the caller to word. */
typedef struct {
    GrammarError error;
    QueryErrorKind query_kind;
    uint32_t abi;
    uint32_t abi_min;
    uint32_t abi_max;
    uint32_t ignored_patterns;
    uint32_t query_line;
    uint32_t query_column;
    uint64_t query_offset;
    DlError loader;
    uint8_t ignored_name[GRAMMAR_IGNORED_NAME_MAX];
    uint32_t ignored_name_len;
} GrammarReport;

void grammar_registry_init(GrammarRegistry* reg);

/* Frees every query and closes every library; no parser may still use a language. */
void grammar_registry_destroy(GrammarRegistry* reg);

uint32_t grammar_count(const GrammarRegistry* reg);
GrammarId grammar_next_id(const GrammarRegistry* reg, GrammarId after);
const GrammarLang* grammar_lang(const GrammarRegistry* reg, GrammarId id);
GrammarLang* grammar_lang_mut(GrammarRegistry* reg, GrammarId id);
ByteSlice grammar_name(const GrammarRegistry* reg, GrammarId id);
GrammarId grammar_find(const GrammarRegistry* reg, ByteSlice name);
bool grammar_name_valid(ByteSlice name);

/* Finds or creates the language; STATUS_ERR_OVERFLOW once GRAMMAR_LANGS_MAX exist. */
[[nodiscard]] ExecStatus grammar_declare(GrammarRegistry* reg, ByteSlice name, GrammarId* out);

/*
 * Replaces the detection rules of one kind for the language. Every item must be non-empty and
 * at most GRAMMAR_RULE_MAX bytes (STATUS_ERR_INVALID otherwise).
 */
[[nodiscard]] ExecStatus grammar_set_rules(
    GrammarRegistry* reg,
    GrammarId lang,
    GrammarRuleKind kind,
    const ByteSlice* items,
    uint32_t count
);

/* Forgets every detection rule, keeping the declared languages and what is loaded. */
void grammar_clear_rules(GrammarRegistry* reg);

bool grammar_has_rules(const GrammarRegistry* reg, GrammarId lang, GrammarRuleKind kind);

/*
 * Like grammar_detect, but a language takes part once declared, loaded or not. The language
 * server client names a buffer's language with it, because a server needs no grammar.
 */
GrammarId grammar_detect_declared(const GrammarRegistry* reg, ByteSlice path, ByteSlice first_line);

/*
 * User rules win over the built-in tables: the base name against name rules, then the extension
 * after the last dot against extension rules, then the "#!" interpreter on first_line. Only
 * languages with a loaded grammar take part. Returns GRAMMAR_NULL when nothing matches.
 */
GrammarId grammar_detect(const GrammarRegistry* reg, ByteSlice path, ByteSlice first_line);

bool grammar_supported(void);

/*
 * Installs the process-wide allocator of the tree-sitter runtime. Called once from main (and
 * from each test's main) before any parser, query or tree exists.
 */
void grammar_runtime_init(void);

/*
 * Loads the shared object, resolves tree_sitter_<name> and checks its ABI version. On success
 * the language is usable. Recoverable failures return STATUS_ERR_INVALID with rep->error set.
 */
[[nodiscard]] ExecStatus grammar_load_library(
    GrammarRegistry* reg,
    GrammarId id,
    Arena* scratch,
    ByteSlice path,
    GrammarReport* rep
);

/*
 * Compiles highlights source against the loaded grammar, replacing any earlier query. Patterns
 * with unsupported predicates are disabled and counted in rep->ignored_patterns.
 */
[[nodiscard]] ExecStatus grammar_load_highlights(
    GrammarRegistry* reg,
    GrammarId id,
    ByteSlice source,
    GrammarReport* rep
);

void grammar_query_destroy(GrammarQuery* hl);
