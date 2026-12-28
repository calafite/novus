/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-28
 */
#include "grammar/grammar.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/dl.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/highlight.h"
#include "grammar_internal.h"
#include "regex/regex.h"

#include <assert.h>
#include <tree_sitter/api.h>

typedef const TSLanguage* (*LanguageFn)(void);

static constexpr u32 SYMBOL_PREFIX_MAX = 12;

typedef enum : u8 {
    PRED_PARSED = 0,
    PRED_IGNORED,
    PRED_UNSUPPORTED,
} PredOutcome;

typedef struct {
    GrammarQuery* hl;
    const TSQuery* query;
    GrammarReport* report;
} QueryCompile;

/**
 * allocate memory for the Tree-sitter runtime via Novus core allocation.
 *
 * @param length byte count requested by Tree-sitter
 * @return allocated pointer, or null on failure
 */
[[nodiscard]] static void* hook_malloc(usize length) {
    return core_alloc(static_cast(u64, length));
}

/**
 * allocate zero-initialized array memory for the Tree-sitter runtime.
 *
 * @param count element count requested by Tree-sitter
 * @param size element byte size requested by Tree-sitter
 * @return allocated zeroed pointer, or null on failure
 */
[[nodiscard]] static void* hook_calloc(usize count, usize size) {
    return core_calloc(static_cast(u64, count), static_cast(u64, size));
}

/**
 * reallocate memory for the Tree-sitter runtime via Novus core reallocation.
 *
 * @param memory previously allocated pointer, or null
 * @param length new byte count requested by Tree-sitter
 * @return reallocated pointer, or null on failure
 */
[[nodiscard]] static void* hook_realloc(void* memory, usize length) {
    return core_realloc(memory, static_cast(u64, length));
}

/**
 * release memory allocated by the Tree-sitter runtime hooks.
 *
 * @param memory previously allocated pointer, or null
 */
static void hook_free(void* memory) {
    core_free(memory);
}

/**
 * report whether Tree-sitter grammar loading and parsing are compiled into this build.
 *
 * @return true when Tree-sitter support is enabled
 */
[[nodiscard]] bool grammar_supported(void) {
    return true;
}

/**
 * install the process-wide allocator hooks used by the Tree-sitter runtime.
 */
void grammar_runtime_init(void) {
    ts_set_allocator(hook_malloc, hook_calloc, hook_realloc, hook_free);
}

/**
 * initialize all backing byte buffers of a compiled grammar query.
 *
 * @param allocator valid allocator owning the query buffers
 * @param query compiled tree-sitter query handle to adopt on success
 * @param out_hl query record to populate
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus query_init_buffers(
    Allocator allocator,
    TSQuery* query,
    GrammarQuery* out_hl
) {
    *out_hl = (GrammarQuery){ .allocator = allocator, .query = query };
    ExecStatus status = STATUS_OK;
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &out_hl->captures));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &out_hl->patterns));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &out_hl->preds));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &out_hl->strs));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &out_hl->pool));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &out_hl->regexes));
    return STATUS_OK;

cleanup:
    out_hl->query = nullptr;
    grammar_query_destroy(out_hl);
    return status;
}

/**
 * release all resources held by a compiled grammar query.
 *
 * @param query grammar query handle to destroy, or null for a no-op
 */
void grammar_query_destroy(GrammarQuery* query) {
    if (query == nullptr) {
        return;
    }
    if (query->query != nullptr) {
        ts_query_delete(query->query);
    }
    if (query->regexes != nullptr) {
        u64 regex_count = byte_buffer_length(query->regexes) / static_cast(u64, sizeof(Regex*));
        Regex* const* regexes = reinterpret_cast(Regex* const*, byte_buffer_data(query->regexes));
        for (u64 index = 0; index < regex_count; index += 1U) {
            regex_destroy(regexes[index]);
        }
    }
    byte_buffer_destroy(query->captures);
    byte_buffer_destroy(query->patterns);
    byte_buffer_destroy(query->preds);
    byte_buffer_destroy(query->strs);
    byte_buffer_destroy(query->pool);
    byte_buffer_destroy(query->regexes);
    *query = (GrammarQuery){ 0 };
}

/**
 * build the expected tree_sitter_<name> symbol slice replacing hyphens with underscores.
 *
 * @param language non-null language entry supplying the grammar name
 * @param storage output buffer of at least SYMBOL_PREFIX_MAX + GRAMMAR_NAME_MAX bytes
 * @return slice holding the constructed symbol name
 */
[[nodiscard]] static ByteSlice build_symbol_name(const GrammarLang* language, u8* storage) {
    ByteSlice prefix = SLICE_LIT("tree_sitter_");
    core_memcpy(storage, prefix.ptr, prefix.len);
    for (u32 index = 0; index < language->name_len; index += 1U) {
        u8 ch = language->name[index];
        if (ch == '-') {
            ch = static_cast(u8, '_');
        }
        storage[prefix.len + index] = ch;
    }
    return slice_from_parts(storage, prefix.len + language->name_len);
}

/**
 * open the grammar shared object and translate loader failures into GrammarReport entries.
 *
 * @param allocator allocator backing the dynamic library handle
 * @param scratch scratch arena for path conversion
 * @param path filesystem path slice to the shared object
 * @param report output report populated on error
 * @param out_handle output receiving the opened library handle on success
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for loader errors, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus open_grammar_dl(
    Allocator allocator,
    Arena* scratch,
    ByteSlice path,
    GrammarReport* report,
    DynamicLib** out_handle
) {
    ExecStatus status = dynamic_lib_open(allocator, scratch, path, out_handle, &report->loader);
    if (status == STATUS_ERR_NOT_FOUND) {
        report->error = GRAMMAR_ERR_MISSING_FILE;
        return STATUS_ERR_INVALID;
    }
    if (status == STATUS_ERR_IO) {
        report->error = GRAMMAR_ERR_LOADER;
        return STATUS_ERR_INVALID;
    }
    return status;
}

/**
 * load a grammar shared object, resolve its language entry point, and validate ABI compatibility.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier
 * @param scratch non-null scratch arena for loader path formatting
 * @param path shared object filesystem path slice
 * @param report non-null output receiving structured error details
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for recoverable errors, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus grammar_load_library(
    GrammarRegistry* registry,
    GrammarId id,
    Arena* scratch,
    ByteSlice path,
    GrammarReport* report
) {
    assert(registry != nullptr);
    assert(report != nullptr);
    *report = (GrammarReport){ .error = GRAMMAR_OK };
    GrammarLang* lang = grammar_lang_mut(registry, id);
    if (lang->loaded) {
        report->error = GRAMMAR_ERR_ALREADY_LOADED;
        return STATUS_ERR_INVALID;
    }
    DynamicLib* handle = nullptr;
    TRY(open_grammar_dl(registry->allocator, scratch, path, report, &handle));
    u8 symbol_buf[SYMBOL_PREFIX_MAX + GRAMMAR_NAME_MAX];
    ByteSlice symbol = build_symbol_name(lang, symbol_buf);
    DlFn entry = nullptr;
    ExecStatus status = dynamic_lib_symbol(handle, scratch, symbol, &entry);
    if (status != STATUS_OK) {
        dynamic_lib_close(handle);
        if (status == STATUS_ERR_NOT_FOUND) {
            report->error = GRAMMAR_ERR_SYMBOL;
            return STATUS_ERR_INVALID;
        }
        return status;
    }
    const TSLanguage* language = reinterpret_cast(LanguageFn, entry)();
    u32 abi = 0;
    if (language != nullptr) {
        abi = ts_language_abi_version(language);
    }
    if (abi < TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION || abi > TREE_SITTER_LANGUAGE_VERSION) {
        dynamic_lib_close(handle);
        report->error = GRAMMAR_ERR_ABI;
        report->abi = abi;
        report->abi_min = TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION;
        report->abi_max = TREE_SITTER_LANGUAGE_VERSION;
        return STATUS_ERR_INVALID;
    }
    lang->dl = handle;
    lang->language = language;
    lang->loaded = true;
    return STATUS_OK;
}

/**
 * return the byte slice for a string operand inside the compiled Tree-sitter query.
 *
 * @param compile query compilation state
 * @param string_id string identifier from a predicate step
 * @return borrowed byte slice viewing the operand text
 */
[[nodiscard]] static ByteSlice string_value(const QueryCompile* compile, u32 string_id) {
    u32 length = 0;
    const char* text = ts_query_string_value_for_id(compile->query, string_id, &length);
    return slice_from_parts(reinterpret_cast(const u8*, text), length);
}

/**
 * intern a literal predicate operand string into the query pool and record its index.
 *
 * @param compile query compilation state
 * @param text literal string slice to store
 * @param out_index output receiving the assigned StrRef index
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus push_string(QueryCompile* compile, ByteSlice text, u32* out_index) {
    StrRef ref = {
        .off = narrow_u32(byte_buffer_length(compile->hl->pool)),
        .len = narrow_u32(text.len),
    };
    TRY(byte_buffer_append(compile->hl->pool, text));
    *out_index =
        narrow_u32(byte_buffer_length(compile->hl->strs) / static_cast(u64, sizeof(StrRef)));
    return byte_buffer_append(
        compile->hl->strs, slice_from_parts(reinterpret_cast(const u8*, &ref), sizeof(ref))
    );
}

/**
 * report whether a regex pattern contains an ungrouped top-level alternation operator.
 *
 * @param pattern regex pattern slice to inspect
 * @return true when a top-level vertical bar is present
 */
[[nodiscard]] static bool has_top_level_alternation(ByteSlice pattern) {
    u32 depth = 0;
    bool in_class = false;
    for (u64 index = 0; index < pattern.len; index += 1U) {
        u8 ch = pattern.ptr[index];
        if (ch == '\\') {
            index += 1U;
        } else if (in_class) {
            in_class = ch != ']';
        } else if (ch == '[') {
            in_class = true;
        } else if (ch == '(') {
            depth += 1U;
        } else if (ch == ')' && depth > 0) {
            depth -= 1U;
        } else if (ch == '|' && depth == 0) {
            return true;
        }
    }
    return false;
}

/**
 * report whether pattern ends with an unescaped dollar anchor.
 *
 * @param pattern regex pattern slice to inspect
 * @return true when trailing dollar is not escaped
 */
[[nodiscard]] static bool ends_with_anchor(ByteSlice pattern) {
    if (pattern.len == 0 || pattern.ptr[pattern.len - 1U] != '$') {
        return false;
    }
    u64 slashes = 0;
    for (u64 index = pattern.len - 1U; index > 0 && pattern.ptr[index - 1U] == '\\'; index -= 1U) {
        slashes += 1U;
    }
    return slashes % 2U == 0;
}

/**
 * compile a regex predicate operand and strip outer node anchors into flags.
 *
 * @param compile query compilation state
 * @param pattern regex pattern slice
 * @param rec predicate record to populate with anchor flags and regex index
 * @param outcome output receiving PRED_UNSUPPORTED when the pattern cannot be compiled
 * @return execution status; STATUS_OK on success or unsupported pattern, or an allocation error
 */
[[nodiscard]] static ExecStatus compile_regex(
    QueryCompile* compile,
    ByteSlice pattern,
    PredRec* rec,
    PredOutcome* outcome
) {
    bool anchor_start = pattern.len > 0 && pattern.ptr[0] == '^';
    bool anchor_end = ends_with_anchor(pattern);
    bool anchored = anchor_start || anchor_end;
    if (anchored && has_top_level_alternation(pattern)) {
        *outcome = PRED_UNSUPPORTED;
        return STATUS_OK;
    }
    ByteSlice body = pattern;
    if (anchor_start) {
        body = slice_drop(body, 1U);
    }
    if (anchor_end) {
        body = slice_take(body, body.len - 1U);
    }
    Regex* regex = nullptr;
    RegexError err = { 0 };
    ExecStatus status = regex_compile(compile->hl->allocator, body, &regex, &err);
    if (status == STATUS_ERR_INVALID) {
        *outcome = PRED_UNSUPPORTED;
        return STATUS_OK;
    }
    if (status != STATUS_OK) {
        return status;
    }
    rec->anchor_start = anchor_start;
    rec->anchor_end = anchor_end;
    rec->rhs_first =
        narrow_u32(byte_buffer_length(compile->hl->regexes) / static_cast(u64, sizeof(Regex*)));
    rec->rhs_count = 1U;
    status = byte_buffer_append(
        compile->hl->regexes, slice_from_parts(reinterpret_cast(const u8*, &regex), sizeof(Regex*))
    );
    if (status != STATUS_OK) {
        regex_destroy(regex);
    }
    return status;
}

/**
 * report whether a predicate name is a directive or query hint that can be ignored.
 *
 * @param name predicate operator name slice
 * @return true when the predicate is safely ignored
 */
[[nodiscard]] static bool is_ignorable(ByteSlice name) {
    bool directive = name.len > 0 && name.ptr[name.len - 1U] == '!';
    if (directive) {
        return true;
    }
    return slice_eq(name, SLICE_LIT("is?")) || slice_eq(name, SLICE_LIT("is-not?"));
}

/**
 * map a supported predicate operator name to its PredKind tag.
 *
 * @param name predicate operator name slice
 * @param out_kind output receiving the parsed kind on success
 * @return true when name matches a supported predicate
 */
[[nodiscard]] static bool parse_kind(ByteSlice name, PredKind* out_kind) {
    static const struct {
        const char* text;
        PredKind kind;
    } NAMES[] = {
        { "eq?", PRED_EQ },         { "not-eq?", PRED_NOT_EQ },
        { "match?", PRED_MATCH },   { "not-match?", PRED_NOT_MATCH },
        { "any-of?", PRED_ANY_OF }, { "not-any-of?", PRED_NOT_ANY_OF },
    };
    constexpr u32 COUNT = static_cast(u32, sizeof(NAMES) / sizeof(NAMES[0]));
    for (u32 index = 0; index < COUNT; index += 1U) {
        if (slice_eq(name, slice_from_cstr(NAMES[index].text))) {
            *out_kind = NAMES[index].kind;
            return true;
        }
    }
    return false;
}

/**
 * parse and store string operands for an any-of or not-any-of predicate.
 *
 * @param compile query compilation state
 * @param steps slice of predicate steps starting at the operator
 * @param count total number of predicate steps
 * @param rec predicate record receiving rhs_first and rhs_count
 * @param outcome output set to PRED_UNSUPPORTED on non-string operands
 * @return execution status; STATUS_OK on success or unsupported operand, or an allocation error
 */
[[nodiscard]] static ExecStatus parse_any_of_operands(
    QueryCompile* compile,
    const TSQueryPredicateStep* steps,
    u32 count,
    PredRec* rec,
    PredOutcome* outcome
) {
    rec->rhs_count = count - 2U;
    for (u32 index = 2U; index < count; index += 1U) {
        if (steps[index].type != TSQueryPredicateStepTypeString) {
            *outcome = PRED_UNSUPPORTED;
            return STATUS_OK;
        }
        u32 str_index = 0;
        TRY(push_string(compile, string_value(compile, steps[index].value_id), &str_index));
        if (index == 2U) {
            rec->rhs_first = str_index;
        }
    }
    return STATUS_OK;
}

/**
 * parse and store operands for an eq or not-eq predicate.
 *
 * @param compile query compilation state
 * @param steps slice of predicate steps starting at the operator
 * @param count total number of predicate steps
 * @param rec predicate record receiving rhs_capture or rhs_first
 * @param outcome output set to PRED_UNSUPPORTED on arity mismatch
 * @return execution status; STATUS_OK on success or unsupported form, or an allocation error
 */
[[nodiscard]] static ExecStatus parse_eq_operands(
    QueryCompile* compile,
    const TSQueryPredicateStep* steps,
    u32 count,
    PredRec* rec,
    PredOutcome* outcome
) {
    if (count != 3U) {
        *outcome = PRED_UNSUPPORTED;
        return STATUS_OK;
    }
    rec->rhs_count = 1U;
    if (steps[2].type == TSQueryPredicateStepTypeCapture) {
        rec->rhs_capture = steps[2].value_id;
        return STATUS_OK;
    }
    return push_string(compile, string_value(compile, steps[2].value_id), &rec->rhs_first);
}

/**
 * compile one Tree-sitter predicate step slice and append its record when supported.
 *
 * @param compile query compilation state
 * @param steps predicate step array starting at the operator
 * @param count number of steps before TSQueryPredicateStepTypeDone
 * @param outcome output reporting parsed, ignored, or unsupported status
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus build_pred(
    QueryCompile* compile,
    const TSQueryPredicateStep* steps,
    u32 count,
    PredOutcome* outcome
) {
    *outcome = PRED_UNSUPPORTED;
    if (count < 1U || steps[0].type != TSQueryPredicateStepTypeString) {
        return STATUS_OK;
    }
    ByteSlice name = string_value(compile, steps[0].value_id);
    if (is_ignorable(name)) {
        *outcome = PRED_IGNORED;
        return STATUS_OK;
    }
    PredRec rec = { .rhs_capture = GRAMMAR_NONE_INDEX };
    if (count < 3U || !parse_kind(name, &rec.kind)) {
        return STATUS_OK;
    }
    if (steps[1].type != TSQueryPredicateStepTypeCapture) {
        return STATUS_OK;
    }
    rec.capture = steps[1].value_id;
    *outcome = PRED_PARSED;
    if (rec.kind == PRED_MATCH || rec.kind == PRED_NOT_MATCH) {
        if (count != 3U || steps[2].type != TSQueryPredicateStepTypeString) {
            *outcome = PRED_UNSUPPORTED;
            return STATUS_OK;
        }
        TRY(compile_regex(compile, string_value(compile, steps[2].value_id), &rec, outcome));
    } else if (rec.kind == PRED_ANY_OF || rec.kind == PRED_NOT_ANY_OF) {
        TRY(parse_any_of_operands(compile, steps, count, &rec, outcome));
    } else {
        TRY(parse_eq_operands(compile, steps, count, &rec, outcome));
    }
    if (*outcome != PRED_PARSED) {
        return STATUS_OK;
    }
    return byte_buffer_append(
        compile->hl->preds, slice_from_parts(reinterpret_cast(const u8*, &rec), sizeof(rec))
    );
}

/**
 * record the first unsupported predicate name and increment the ignored pattern count.
 *
 * @param compile query compilation state
 * @param name unsupported predicate name slice
 */
static void note_ignored(QueryCompile* compile, ByteSlice name) {
    if (compile->report->ignored_patterns == 0) {
        u64 length = min_u64(name.len, GRAMMAR_IGNORED_NAME_MAX);
        core_memcpy(compile->report->ignored_name, name.ptr, length);
        compile->report->ignored_name_len = narrow_u32(length);
    }
    compile->report->ignored_patterns += 1U;
}

/**
 * compile all predicates belonging to a single query pattern.
 *
 * @param compile query compilation state
 * @param pattern zero-based pattern index
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus build_pattern(QueryCompile* compile, u32 pattern) {
    u32 step_count = 0;
    const TSQueryPredicateStep* steps =
        ts_query_predicates_for_pattern(compile->query, pattern, &step_count);
    PatternPreds rec = {
        .first =
            narrow_u32(byte_buffer_length(compile->hl->preds) / static_cast(u64, sizeof(PredRec))),
    };
    u32 begin = 0;
    for (u32 index = 0; index < step_count; index += 1U) {
        if (steps[index].type != TSQueryPredicateStepTypeDone) {
            continue;
        }
        PredOutcome outcome = PRED_PARSED;
        TRY(build_pred(compile, steps + begin, index - begin, &outcome));
        if (outcome == PRED_UNSUPPORTED && !rec.disabled) {
            rec.disabled = true;
            ByteSlice name = slice_empty();
            if (steps[begin].type == TSQueryPredicateStepTypeString) {
                name = string_value(compile, steps[begin].value_id);
            }
            note_ignored(compile, name);
        }
        begin = index + 1U;
    }
    u32 pred_end =
        narrow_u32(byte_buffer_length(compile->hl->preds) / static_cast(u64, sizeof(PredRec)));
    rec.count = pred_end - rec.first;
    return byte_buffer_append(
        compile->hl->patterns, slice_from_parts(reinterpret_cast(const u8*, &rec), sizeof(rec))
    );
}

/**
 * populate capture mappings and compiled predicates for the entire query.
 *
 * @param compile query compilation state
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus build_query(QueryCompile* compile) {
    u32 captures = ts_query_capture_count(compile->query);
    for (u32 index = 0; index < captures; index += 1U) {
        u32 length = 0;
        const char* name = ts_query_capture_name_for_id(compile->query, index, &length);
        CaptureMap map =
            ghl_capture_map(slice_from_parts(reinterpret_cast(const u8*, name), length));
        TRY(byte_buffer_append(
            compile->hl->captures, slice_from_parts(reinterpret_cast(const u8*, &map), sizeof(map))
        ));
    }
    u32 patterns = ts_query_pattern_count(compile->query);
    for (u32 index = 0; index < patterns; index += 1U) {
        TRY(build_pattern(compile, index));
    }
    return STATUS_OK;
}

/**
 * convert a query byte offset into one-based line and column coordinates.
 *
 * @param source query source text slice
 * @param offset byte offset within source
 * @param out_line output receiving the one-based line number
 * @param out_column output receiving the one-based column number
 */
static void locate(ByteSlice source, u64 offset, u32* out_line, u32* out_column) {
    u32 row = 1U;
    u64 line_start = 0;
    for (u64 index = 0; index < source.len && index < offset; index += 1U) {
        if (source.ptr[index] == '\n') {
            row += 1U;
            line_start = index + 1U;
        }
    }
    *out_line = row;
    *out_column = narrow_u32(min_u64(offset, source.len) - line_start) + 1U;
}

/**
 * translate a Tree-sitter query error enum into QueryErrorKind.
 *
 * @param error_code tree-sitter query error code
 * @return matching QueryErrorKind tag
 */
[[nodiscard]] static QueryErrorKind query_kind(TSQueryError error_code) {
    switch (error_code) {
    case TSQueryErrorNodeType:
        return QUERY_ERR_NODE_TYPE;
    case TSQueryErrorField:
        return QUERY_ERR_FIELD;
    case TSQueryErrorCapture:
        return QUERY_ERR_CAPTURE;
    case TSQueryErrorStructure:
        return QUERY_ERR_STRUCTURE;
    case TSQueryErrorLanguage:
        return QUERY_ERR_LANGUAGE;
    case TSQueryErrorNone:
    case TSQueryErrorSyntax:
        return QUERY_ERR_SYNTAX;
    }
    return QUERY_ERR_SYNTAX;
}

/**
 * compile a Tree-sitter highlights query against a loaded language, replacing any prior query.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier whose library is already loaded
 * @param source query source text slice
 * @param report non-null output receiving structured error and warning details
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for recoverable errors, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus grammar_load_highlights(
    GrammarRegistry* registry,
    GrammarId id,
    ByteSlice source,
    GrammarReport* report
) {
    assert(registry != nullptr);
    assert(report != nullptr);
    *report = (GrammarReport){ .error = GRAMMAR_OK };
    GrammarLang* lang = grammar_lang_mut(registry, id);
    if (!lang->loaded) {
        report->error = GRAMMAR_ERR_NOT_LOADED;
        return STATUS_ERR_INVALID;
    }
    if (source.len > UINT32_MAX) {
        report->error = GRAMMAR_ERR_UNREADABLE;
        return STATUS_ERR_INVALID;
    }
    u32 err_offset = 0;
    TSQueryError err_type = TSQueryErrorNone;
    TSQuery* query = ts_query_new(
        lang->language, reinterpret_cast(const char*, source.ptr), narrow_u32(source.len),
        &err_offset, &err_type
    );
    if (query == nullptr) {
        report->error = GRAMMAR_ERR_QUERY;
        report->query_kind = query_kind(err_type);
        report->query_offset = err_offset;
        locate(source, err_offset, &report->query_line, &report->query_column);
        return STATUS_ERR_INVALID;
    }
    GrammarQuery hl = { 0 };
    ExecStatus status = query_init_buffers(registry->allocator, query, &hl);
    if (status != STATUS_OK) {
        ts_query_delete(query);
        return status;
    }
    QueryCompile compile = { .hl = &hl, .query = query, .report = report };
    status = build_query(&compile);
    if (status != STATUS_OK) {
        grammar_query_destroy(&hl);
        return status;
    }
    grammar_query_destroy(&lang->hl);
    lang->hl = hl;
    return STATUS_OK;
}
