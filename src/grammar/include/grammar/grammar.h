/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-30
 */
#pragma once

#include "core/allocator.h"
#include "core/arena.h"
#include "core/dl.h"
#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"

typedef struct TSLanguage TSLanguage;
typedef struct TSQuery TSQuery;
typedef struct GrammarRegistry GrammarRegistry;
typedef struct GrammarLang GrammarLang;
typedef struct GrammarQuery GrammarQuery;

constexpr u32 GRAMMAR_NAME_MAX = 32;
constexpr u32 GRAMMAR_RULE_MAX = 31;
constexpr u32 GRAMMAR_LANGS_MAX = 64;
constexpr u32 GRAMMAR_RULES_MAX = 512;
constexpr u32 GRAMMAR_SHEBANG_LINE_MAX = 128;
constexpr u32 GRAMMAR_IGNORED_NAME_MAX = 24;
constexpr u32 GRAMMAR_NONE_INDEX = UINT32_MAX;

typedef struct {
    u32 raw;
} GrammarId;

constexpr GrammarId GRAMMAR_NULL = { .raw = 0 };

/**
 * report whether a grammar identifier is the null sentinel.
 *
 * @param id grammar identifier to inspect
 * @return true when id equals GRAMMAR_NULL
 */
[[nodiscard]] static inline bool grammar_id_is_null(GrammarId id) {
    return id.raw == 0;
}

/**
 * compare two grammar identifiers for equality.
 *
 * @param left first grammar identifier
 * @param right second grammar identifier
 * @return true when both identifiers share the same raw value
 */
[[nodiscard]] static inline bool grammar_id_eq(GrammarId left, GrammarId right) {
    return left.raw == right.raw;
}

typedef enum : u8 {
    GRAMMAR_RULE_EXT = 0,
    GRAMMAR_RULE_NAME,
    GRAMMAR_RULE_SHEBANG,
} GrammarRuleKind;

typedef struct {
    TokenKind kind;
    bool active;
} CaptureMap;

typedef enum : u8 {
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

typedef enum : u8 {
    QUERY_ERR_SYNTAX = 0,
    QUERY_ERR_NODE_TYPE,
    QUERY_ERR_FIELD,
    QUERY_ERR_CAPTURE,
    QUERY_ERR_STRUCTURE,
    QUERY_ERR_LANGUAGE,
} QueryErrorKind;

typedef struct {
    GrammarError error;
    QueryErrorKind query_kind;
    u32 abi;
    u32 abi_min;
    u32 abi_max;
    u32 ignored_patterns;
    u32 query_line;
    u32 query_column;
    u64 query_offset;
    DlError loader;
    u8 ignored_name[GRAMMAR_IGNORED_NAME_MAX];
    u32 ignored_name_len;
} GrammarReport;

/**
 * allocate an empty opaque grammar registry backed by allocator.
 *
 * leaves out_registry set to null on error.
 *
 * @param allocator valid allocator owning the registry and all language storage
 * @param out_registry non-null output receiving the created registry handle
 * @return execution status; STATUS_OK on success, or an invalid argument or allocation error
 */
[[nodiscard]] ExecStatus grammar_registry_create(
    Allocator allocator,
    GrammarRegistry** out_registry
);

/**
 * release a grammar registry, closing all loaded libraries and freeing all queries.
 *
 * safely ignores a null pointer. no parser may remain attached to languages in registry.
 *
 * @param registry grammar registry handle to destroy, or null for a no-op
 */
void grammar_registry_destroy(GrammarRegistry* registry);

/**
 * return the number of declared languages in registry.
 *
 * @param registry non-null grammar registry handle
 * @return number of declared language entries
 */
[[nodiscard]] u32 grammar_registry_count(const GrammarRegistry* registry);

/**
 * return the next declared grammar identifier after after, or GRAMMAR_NULL at the end.
 *
 * pass GRAMMAR_NULL to start iterating from the first declared language.
 *
 * @param registry non-null grammar registry handle
 * @param after previous grammar identifier, or GRAMMAR_NULL to begin iteration
 * @return next live grammar identifier, or GRAMMAR_NULL when exhausted
 */
[[nodiscard]] GrammarId grammar_next_id(const GrammarRegistry* registry, GrammarId after);

/**
 * return a read-only handle for a declared language entry.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return read-only pointer to the opaque language record
 */
[[nodiscard]] const GrammarLang* grammar_lang(const GrammarRegistry* registry, GrammarId id);

/**
 * return the configured name slice of a declared language.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return borrowed byte slice holding the language name
 */
[[nodiscard]] ByteSlice grammar_lang_name(const GrammarRegistry* registry, GrammarId id);

/**
 * report whether a grammar shared library has been loaded for id.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return true when the language library is loaded and usable
 */
[[nodiscard]] bool grammar_lang_is_loaded(const GrammarRegistry* registry, GrammarId id);

/**
 * report whether a compiled highlight query is currently installed for id.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return true when a compiled highlight query is attached
 */
[[nodiscard]] bool grammar_lang_has_highlights(const GrammarRegistry* registry, GrammarId id);

/**
 * return the explicit highlights query file path configured for id.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return borrowed byte slice holding the configured path, or empty when unset
 */
[[nodiscard]] ByteSlice grammar_lang_highlights_path(const GrammarRegistry* registry, GrammarId id);

/**
 * replace the explicit highlights query file path stored for id.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @param path replacement path slice, or empty to clear
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] ExecStatus grammar_set_highlights_path(
    GrammarRegistry* registry,
    GrammarId id,
    ByteSlice path
);

/**
 * find a declared language identifier by exact name.
 *
 * @param registry non-null grammar registry handle
 * @param name byte slice holding the language name to locate
 * @return matching grammar identifier, or GRAMMAR_NULL when absent
 */
[[nodiscard]] GrammarId grammar_find(const GrammarRegistry* registry, ByteSlice name);

/**
 * report whether name obeys grammar identifier rules.
 *
 * valid names contain 1 to GRAMMAR_NAME_MAX ASCII letters, digits, hyphens, or underscores.
 *
 * @param name candidate language name slice
 * @return true when name is valid
 */
[[nodiscard]] bool grammar_name_valid(ByteSlice name);

/**
 * find or create a declared language entry for name.
 *
 * @param registry non-null grammar registry handle
 * @param name valid language name slice
 * @param out_id non-null output receiving the existing or newly created identifier
 * @return STATUS_OK on success, STATUS_ERR_INVALID for bad names, STATUS_ERR_OVERFLOW at capacity,
 * or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus grammar_declare(
    GrammarRegistry* registry,
    ByteSlice name,
    GrammarId* out_id
);

/**
 * replace all detection rules of one kind for the given language.
 *
 * @param registry non-null grammar registry handle
 * @param language_id live non-null grammar identifier
 * @param kind rule category to replace
 * @param items array of non-empty rule slices, each at most GRAMMAR_RULE_MAX bytes
 * @param count number of entries in items
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad items,
 * STATUS_ERR_OVERFLOW at capacity, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus grammar_set_rules(
    GrammarRegistry* registry,
    GrammarId language_id,
    GrammarRuleKind kind,
    const ByteSlice* items,
    u32 count
);

/**
 * register fallback detection rules supplied by the built-in grammar catalog.
 */
[[nodiscard]] ExecStatus grammar_set_catalog_rules(
    GrammarRegistry* registry,
    GrammarId language_id,
    GrammarRuleKind kind,
    const ByteSlice* items,
    u32 count
);

/**
 * remove all detection rules while keeping declared languages and loaded libraries.
 *
 * @param registry non-null grammar registry handle
 */
void grammar_clear_rules(GrammarRegistry* registry);

/**
 * report whether any detection rule of kind exists for lang.
 *
 * @param registry non-null grammar registry handle
 * @param language_id live non-null grammar identifier
 * @param kind rule category to inspect
 * @return true when at least one matching rule is registered
 */
[[nodiscard]] bool grammar_has_rules(
    const GrammarRegistry* registry,
    GrammarId language_id,
    GrammarRuleKind kind
);

/**
 * report whether explicit detection rules replace a category for a language.
 */
[[nodiscard]] bool grammar_has_explicit_rules(
    const GrammarRegistry* registry,
    GrammarId language_id,
    GrammarRuleKind kind
);

/**
 * report whether an explicit extension rule matches the path.
 *
 * @param registry non-null grammar registry handle.
 * @param language_id live non-null grammar identifier.
 * @param path file path or basename slice.
 * @return true when the path extension selects this language explicitly.
 */
[[nodiscard]] bool grammar_ext_rule_matches(
    const GrammarRegistry* registry,
    GrammarId language_id,
    ByteSlice path
);

/** report whether a language has any explicit extension rules. */
[[nodiscard]] bool grammar_has_ext_rule(const GrammarRegistry* registry, GrammarId language_id);

/**
 * detect a declared language by basename, extension, and shebang regardless of load state.
 *
 * @param registry non-null grammar registry handle
 * @param path file path or basename slice
 * @param first_line first line of the file for shebang inspection
 * @return matching grammar identifier, or GRAMMAR_NULL when nothing matches
 */
[[nodiscard]] GrammarId grammar_detect_declared(
    const GrammarRegistry* registry,
    ByteSlice path,
    ByteSlice first_line
);

/**
 * detect a declared language using explicit rules and excluding catalog fallbacks.
 */
[[nodiscard]] GrammarId grammar_detect_explicit(
    const GrammarRegistry* registry,
    ByteSlice path,
    ByteSlice first_line
);

/**
 * detect a loaded language using explicit rules and excluding catalog fallbacks.
 */
[[nodiscard]] GrammarId grammar_explicit_loaded(
    const GrammarRegistry* registry,
    ByteSlice path,
    ByteSlice first_line
);

/**
 * detect a loaded language by basename, extension, and shebang.
 *
 * @param registry non-null grammar registry handle
 * @param path file path or basename slice
 * @param first_line first line of the file for shebang inspection
 * @return matching loaded grammar identifier, or GRAMMAR_NULL when nothing matches
 */
[[nodiscard]] GrammarId grammar_detect(
    const GrammarRegistry* registry,
    ByteSlice path,
    ByteSlice first_line
);

/**
 * report whether Tree-sitter grammar loading and parsing are compiled into this build.
 *
 * @return true when Tree-sitter support is enabled
 */
[[nodiscard]] bool grammar_supported(void);

/**
 * install the process-wide allocator hooks used by the Tree-sitter runtime.
 *
 * call once from main before creating any parser, query, or syntax tree.
 */
void grammar_runtime_init(void);

/**
 * load a grammar shared object, resolve its language entry point, and validate ABI compatibility.
 *
 * recoverable load errors return STATUS_ERR_INVALID with details recorded in report.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier
 * @param scratch non-null scratch arena for loader path formatting
 * @param path shared object filesystem path slice
 * @param report non-null output receiving structured error details
 * @return STATUS_OK on success, STATUS_ERR_INVALID for recoverable errors, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus grammar_load_library(
    GrammarRegistry* registry,
    GrammarId id,
    Arena* scratch,
    ByteSlice path,
    GrammarReport* report
);

/**
 * compile a Tree-sitter highlights query against a loaded language, replacing any prior query.
 *
 * patterns with unsupported predicates are disabled and counted in report->ignored_patterns.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier whose library is already loaded
 * @param source query source text slice
 * @param report non-null output receiving structured error and warning details
 * @return STATUS_OK on success, STATUS_ERR_INVALID for recoverable errors, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus grammar_load_highlights(
    GrammarRegistry* registry,
    GrammarId id,
    ByteSlice source,
    GrammarReport* report
);

/**
 * release all resources held by a compiled grammar query.
 *
 * safely ignores a null pointer.
 *
 * @param query grammar query handle to destroy, or null for a no-op
 */
void grammar_query_destroy(GrammarQuery* query);
