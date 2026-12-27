/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-27
 */
#include "grammar/grammar.h"

#include "core/allocator.h"
#include "core/dl.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/highlight.h"
#include "regex/regex.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <tree_sitter/api.h>

typedef const TSLanguage* (*LanguageFn)(void);

constexpr uint32_t SYMBOL_PREFIX_MAX = 12;

static void* hook_malloc(size_t len) {
    return core_alloc((uint64_t)len);
}

static void* hook_calloc(size_t count, size_t size) {
    return core_calloc((uint64_t)count, (uint64_t)size);
}

static void* hook_realloc(void* ptr, size_t len) {
    return core_realloc(ptr, (uint64_t)len);
}

static void hook_free(void* ptr) {
    core_free(ptr);
}

bool grammar_supported(void) {
    return true;
}

void grammar_runtime_init(void) {
    ts_set_allocator(hook_malloc, hook_calloc, hook_realloc, hook_free);
}

void grammar_query_destroy(GrammarQuery* hl) {
    assert(hl != nullptr);
    if (hl->query != nullptr) {
        ts_query_delete(hl->query);
    }
    uint64_t regex_count = hl->regexes.len / (uint64_t)sizeof(Regex*);
    for (uint64_t i = 0; i < regex_count; i += 1U) {
        regex_destroy(((Regex**)hl->regexes.data)[i]);
    }
    heap_buf_destroy(&hl->captures);
    heap_buf_destroy(&hl->patterns);
    heap_buf_destroy(&hl->preds);
    heap_buf_destroy(&hl->strs);
    heap_buf_destroy(&hl->pool);
    heap_buf_destroy(&hl->regexes);
    *hl = (GrammarQuery){ 0 };
}

[[nodiscard]] ExecStatus grammar_load_library(
    GrammarRegistry* reg,
    GrammarId id,
    Arena* scratch,
    ByteSlice path,
    GrammarReport* rep
) {
    assert(reg != nullptr);
    assert(rep != nullptr);
    *rep = (GrammarReport){ .error = GRAMMAR_OK };
    GrammarLang* lang = grammar_lang_mut(reg, id);
    if (lang->loaded) {
        rep->error = GRAMMAR_ERR_ALREADY_LOADED;
        return STATUS_ERR_INVALID;
    }
    DynamicLib* handle = nullptr;
    ExecStatus st = dynamic_lib_open(allocator_heap(), scratch, path, &handle, &rep->loader);
    if (st == STATUS_ERR_NOT_FOUND) {
        rep->error = GRAMMAR_ERR_MISSING_FILE;
        return STATUS_ERR_INVALID;
    }
    if (st == STATUS_ERR_IO) {
        rep->error = GRAMMAR_ERR_LOADER;
        return STATUS_ERR_INVALID;
    }
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t symbol[SYMBOL_PREFIX_MAX + GRAMMAR_NAME_MAX];
    ByteSlice prefix = slice_from_cstr("tree_sitter_");
    core_memcpy(symbol, prefix.ptr, prefix.len);
    for (uint32_t i = 0; i < lang->name_len; i += 1U) {
        uint8_t ch = lang->name[i];
        symbol[prefix.len + i] = ch == '-' ? (uint8_t)'_' : ch;
    }
    DlFn fn = nullptr;
    st = dynamic_lib_symbol(
        handle, scratch, slice_from_parts(symbol, prefix.len + lang->name_len), &fn
    );
    if (st != STATUS_OK) {
        dynamic_lib_close(handle);
        if (st == STATUS_ERR_NOT_FOUND) {
            rep->error = GRAMMAR_ERR_SYMBOL;
            return STATUS_ERR_INVALID;
        }
        return st;
    }
    const TSLanguage* language = ((LanguageFn)fn)();
    uint32_t abi = language == nullptr ? 0 : ts_language_abi_version(language);
    if (abi < TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION || abi > TREE_SITTER_LANGUAGE_VERSION) {
        dynamic_lib_close(handle);
        rep->error = GRAMMAR_ERR_ABI;
        rep->abi = abi;
        rep->abi_min = TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION;
        rep->abi_max = TREE_SITTER_LANGUAGE_VERSION;
        return STATUS_ERR_INVALID;
    }
    lang->dl = handle;
    lang->language = language;
    lang->loaded = true;
    return STATUS_OK;
}

typedef struct {
    GrammarQuery* hl;
    const TSQuery* query;
    GrammarReport* rep;
} Compile;

static ByteSlice string_value(const Compile* c, uint32_t id) {
    uint32_t len = 0;
    const char* text = ts_query_string_value_for_id(c->query, id, &len);
    return slice_from_parts((const uint8_t*)text, len);
}

static ExecStatus push_string(Compile* c, ByteSlice text, uint32_t* out_index) {
    StrRef ref = { .off = u32_from_u64(c->hl->pool.len), .len = u32_from_u64(text.len) };
    ExecStatus st = heap_buf_append(&c->hl->pool, text.ptr, text.len);
    if (st != STATUS_OK) {
        return st;
    }
    *out_index = u32_from_u64(c->hl->strs.len / (uint64_t)sizeof(StrRef));
    return heap_buf_append(&c->hl->strs, &ref, sizeof(ref));
}

static bool has_top_level_alternation(ByteSlice pat) {
    uint32_t depth = 0;
    bool in_class = false;
    for (uint64_t i = 0; i < pat.len; i += 1U) {
        uint8_t ch = pat.ptr[i];
        if (ch == '\\') {
            i += 1U;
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

static bool ends_with_anchor(ByteSlice pat) {
    if (pat.len == 0 || pat.ptr[pat.len - 1U] != '$') {
        return false;
    }
    uint64_t slashes = 0;
    for (uint64_t i = pat.len - 1U; i > 0 && pat.ptr[i - 1U] == '\\'; i -= 1U) {
        slashes += 1U;
    }
    return slashes % 2U == 0;
}

typedef enum : uint8_t {
    PRED_PARSED = 0,
    PRED_IGNORED,
    PRED_UNSUPPORTED,
} PredOutcome;

static ExecStatus compile_regex(Compile* c, ByteSlice pattern, PredRec* rec, PredOutcome* outcome) {
    bool anchor_start = pattern.len > 0 && pattern.ptr[0] == '^';
    bool anchor_end = ends_with_anchor(pattern);
    if ((anchor_start || anchor_end) && has_top_level_alternation(pattern)) {
        *outcome = PRED_UNSUPPORTED;
        return STATUS_OK;
    }
    ByteSlice body = pattern;
    if (anchor_start) {
        body = slice_drop(body, 1);
    }
    if (anchor_end) {
        body = slice_take(body, body.len - 1U);
    }
    Regex* re = nullptr;
    RegexError err = { 0 };
    ExecStatus st = regex_compile(allocator_heap(), body, &re, &err);
    if (st == STATUS_ERR_INVALID) {
        *outcome = PRED_UNSUPPORTED;
        return STATUS_OK;
    }
    if (st != STATUS_OK) {
        return st;
    }
    rec->anchor_start = anchor_start;
    rec->anchor_end = anchor_end;
    rec->rhs_first = u32_from_u64(c->hl->regexes.len / (uint64_t)sizeof(Regex*));
    rec->rhs_count = 1;
    st = heap_buf_append(&c->hl->regexes, &re, sizeof(re));
    if (st != STATUS_OK) {
        regex_destroy(re);
        return st;
    }
    return STATUS_OK;
}

static bool is_directive(ByteSlice name) {
    return name.len > 0 && name.ptr[name.len - 1U] == '!';
}

static bool is_ignorable(ByteSlice name) {
    return is_directive(name) || slice_eq(name, slice_from_cstr("is?"))
           || slice_eq(name, slice_from_cstr("is-not?"));
}

static bool parse_kind(ByteSlice name, PredKind* out) {
    static const struct {
        const char* text;
        PredKind kind;
    } NAMES[] = {
        { "eq?", PRED_EQ },         { "not-eq?", PRED_NOT_EQ },
        { "match?", PRED_MATCH },   { "not-match?", PRED_NOT_MATCH },
        { "any-of?", PRED_ANY_OF }, { "not-any-of?", PRED_NOT_ANY_OF },
    };
    for (uint32_t i = 0; i < (uint32_t)(sizeof(NAMES) / sizeof(NAMES[0])); i += 1U) {
        if (slice_eq(name, slice_from_cstr(NAMES[i].text))) {
            *out = NAMES[i].kind;
            return true;
        }
    }
    return false;
}

static ExecStatus build_pred(
    Compile* c,
    const TSQueryPredicateStep* steps,
    uint32_t count,
    PredOutcome* outcome
) {
    *outcome = PRED_UNSUPPORTED;
    if (count < 1U || steps[0].type != TSQueryPredicateStepTypeString) {
        return STATUS_OK;
    }
    ByteSlice name = string_value(c, steps[0].value_id);
    if (is_ignorable(name)) {
        *outcome = PRED_IGNORED;
        return STATUS_OK;
    }
    if (count < 3U) {
        return STATUS_OK;
    }
    PredRec rec = { .rhs_capture = GRAMMAR_NONE_INDEX };
    if (!parse_kind(name, &rec.kind) || steps[1].type != TSQueryPredicateStepTypeCapture) {
        return STATUS_OK;
    }
    rec.capture = steps[1].value_id;
    bool is_match = rec.kind == PRED_MATCH || rec.kind == PRED_NOT_MATCH;
    bool is_any = rec.kind == PRED_ANY_OF || rec.kind == PRED_NOT_ANY_OF;
    ExecStatus st = STATUS_OK;
    *outcome = PRED_PARSED;
    if (is_match) {
        if (count != 3U || steps[2].type != TSQueryPredicateStepTypeString) {
            *outcome = PRED_UNSUPPORTED;
            return STATUS_OK;
        }
        st = compile_regex(c, string_value(c, steps[2].value_id), &rec, outcome);
    } else if (is_any) {
        rec.rhs_count = count - 2U;
        for (uint32_t i = 2; i < count && st == STATUS_OK; i += 1U) {
            if (steps[i].type != TSQueryPredicateStepTypeString) {
                *outcome = PRED_UNSUPPORTED;
                return STATUS_OK;
            }
            uint32_t index = 0;
            st = push_string(c, string_value(c, steps[i].value_id), &index);
            rec.rhs_first = i == 2U ? index : rec.rhs_first;
        }
    } else {
        if (count != 3U) {
            *outcome = PRED_UNSUPPORTED;
            return STATUS_OK;
        }
        rec.rhs_count = 1;
        if (steps[2].type == TSQueryPredicateStepTypeCapture) {
            rec.rhs_capture = steps[2].value_id;
        } else {
            st = push_string(c, string_value(c, steps[2].value_id), &rec.rhs_first);
        }
    }
    if (st != STATUS_OK || *outcome != PRED_PARSED) {
        return st;
    }
    return heap_buf_append(&c->hl->preds, &rec, sizeof(rec));
}

static void note_ignored(Compile* c, ByteSlice name) {
    if (c->rep->ignored_patterns == 0) {
        uint64_t len = min_u64(name.len, GRAMMAR_IGNORED_NAME_MAX);
        core_memcpy(c->rep->ignored_name, name.ptr, len);
        c->rep->ignored_name_len = u32_from_u64(len);
    }
    c->rep->ignored_patterns += 1U;
}

static ExecStatus build_pattern(Compile* c, uint32_t pattern) {
    uint32_t step_count = 0;
    const TSQueryPredicateStep* steps =
        ts_query_predicates_for_pattern(c->query, pattern, &step_count);
    PatternPreds rec = {
        .first = u32_from_u64(c->hl->preds.len / (uint64_t)sizeof(PredRec)),
    };
    uint32_t begin = 0;
    for (uint32_t i = 0; i < step_count; i += 1U) {
        if (steps[i].type != TSQueryPredicateStepTypeDone) {
            continue;
        }
        PredOutcome outcome = PRED_PARSED;
        ExecStatus st = build_pred(c, steps + begin, i - begin, &outcome);
        if (st != STATUS_OK) {
            return st;
        }
        if (outcome == PRED_UNSUPPORTED && !rec.disabled) {
            rec.disabled = true;
            ByteSlice name = steps[begin].type == TSQueryPredicateStepTypeString
                                 ? string_value(c, steps[begin].value_id)
                                 : slice_empty();
            note_ignored(c, name);
        }
        begin = i + 1U;
    }
    rec.count = u32_from_u64(c->hl->preds.len / (uint64_t)sizeof(PredRec)) - rec.first;
    return heap_buf_append(&c->hl->patterns, &rec, sizeof(rec));
}

static ExecStatus build_query(Compile* c) {
    uint32_t captures = ts_query_capture_count(c->query);
    for (uint32_t i = 0; i < captures; i += 1U) {
        uint32_t len = 0;
        const char* name = ts_query_capture_name_for_id(c->query, i, &len);
        CaptureMap map = ghl_capture_map(slice_from_parts((const uint8_t*)name, len));
        ExecStatus st = heap_buf_append(&c->hl->captures, &map, sizeof(map));
        if (st != STATUS_OK) {
            return st;
        }
    }
    uint32_t patterns = ts_query_pattern_count(c->query);
    for (uint32_t i = 0; i < patterns; i += 1U) {
        ExecStatus st = build_pattern(c, i);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static void locate(ByteSlice source, uint64_t offset, uint32_t* line, uint32_t* column) {
    uint32_t row = 1;
    uint64_t line_start = 0;
    for (uint64_t i = 0; i < source.len && i < offset; i += 1U) {
        if (source.ptr[i] == '\n') {
            row += 1U;
            line_start = i + 1U;
        }
    }
    *line = row;
    *column = u32_from_u64(min_u64(offset, source.len) - line_start) + 1U;
}

static QueryErrorKind query_kind(TSQueryError err) {
    switch (err) {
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

[[nodiscard]] ExecStatus grammar_load_highlights(
    GrammarRegistry* reg,
    GrammarId id,
    ByteSlice source,
    GrammarReport* rep
) {
    assert(reg != nullptr);
    assert(rep != nullptr);
    *rep = (GrammarReport){ .error = GRAMMAR_OK };
    GrammarLang* lang = grammar_lang_mut(reg, id);
    if (!lang->loaded) {
        rep->error = GRAMMAR_ERR_NOT_LOADED;
        return STATUS_ERR_INVALID;
    }
    if (source.len > UINT32_MAX) {
        rep->error = GRAMMAR_ERR_UNREADABLE;
        return STATUS_ERR_INVALID;
    }
    uint32_t err_offset = 0;
    TSQueryError err_type = TSQueryErrorNone;
    TSQuery* query = ts_query_new(
        lang->language, (const char*)source.ptr, u32_from_u64(source.len), &err_offset, &err_type
    );
    if (query == nullptr) {
        rep->error = GRAMMAR_ERR_QUERY;
        rep->query_kind = query_kind(err_type);
        rep->query_offset = err_offset;
        locate(source, err_offset, &rep->query_line, &rep->query_column);
        return STATUS_ERR_INVALID;
    }
    GrammarQuery hl = { .query = query };
    heap_buf_init(&hl.captures);
    heap_buf_init(&hl.patterns);
    heap_buf_init(&hl.preds);
    heap_buf_init(&hl.strs);
    heap_buf_init(&hl.pool);
    heap_buf_init(&hl.regexes);
    Compile c = { .hl = &hl, .query = query, .rep = rep };
    ExecStatus st = build_query(&c);
    if (st != STATUS_OK) {
        grammar_query_destroy(&hl);
        return st;
    }
    grammar_query_destroy(&lang->hl);
    lang->hl = hl;
    return STATUS_OK;
}
