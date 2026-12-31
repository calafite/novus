/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-30
 */
#include "grammar/grammar.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/dl.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar_internal.h"
#include "syntax/language_defaults.h"

#include <assert.h>

/**
 * return a mutable pointer to the stored language record array.
 *
 * @param registry non-null grammar registry handle
 * @return mutable language record pointer, or null when empty
 */
[[nodiscard]] static GrammarLang* langs_mut(GrammarRegistry* registry) {
    return reinterpret_cast(GrammarLang*, byte_buffer_mutable_data(registry->langs));
}

/**
 * return a read-only pointer to the stored language record array.
 *
 * @param registry non-null grammar registry handle
 * @return const language record pointer, or null when empty
 */
[[nodiscard]] static const GrammarLang* langs_const(const GrammarRegistry* registry) {
    return reinterpret_cast(const GrammarLang*, byte_buffer_data(registry->langs));
}

/**
 * return a mutable pointer to the stored detection rule array.
 *
 * @param registry non-null grammar registry handle
 * @return mutable rule pointer, or null when empty
 */
[[nodiscard]] static GrammarRule* rules_mut(GrammarRegistry* registry) {
    return reinterpret_cast(GrammarRule*, byte_buffer_mutable_data(registry->rules));
}

/**
 * return a read-only pointer to the stored detection rule array.
 *
 * @param registry non-null grammar registry handle
 * @return const rule pointer, or null when empty
 */
[[nodiscard]] static const GrammarRule* rules_const(const GrammarRegistry* registry) {
    return reinterpret_cast(const GrammarRule*, byte_buffer_data(registry->rules));
}

/**
 * return the number of stored detection rules in registry.
 *
 * @param registry non-null grammar registry handle
 * @return rule entry count
 */
[[nodiscard]] static u32 rule_count(const GrammarRegistry* registry) {
    return narrow_u32(byte_buffer_length(registry->rules) / static_cast(u64, sizeof(GrammarRule)));
}

/**
 * allocate an empty opaque grammar registry backed by allocator.
 *
 * @param allocator valid allocator owning the registry and all language storage
 * @param out_registry non-null output receiving the created registry handle
 * @return execution status; STATUS_OK on success, or an invalid argument or allocation error
 */
[[nodiscard]] ExecStatus grammar_registry_create(
    Allocator allocator,
    GrammarRegistry** out_registry
) {
    if (out_registry == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_registry = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    GrammarRegistry* registry = nullptr;
    TRY(allocator_new(allocator, GrammarRegistry, &registry));
    registry->allocator = allocator;
    ExecStatus status = STATUS_OK;
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &registry->langs));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &registry->rules));
    *out_registry = registry;
    return STATUS_OK;

cleanup:
    grammar_registry_destroy(registry);
    return status;
}

/**
 * release a grammar registry, closing all loaded libraries and freeing all queries.
 *
 * @param registry grammar registry handle to destroy, or null for a no-op
 */
void grammar_registry_destroy(GrammarRegistry* registry) {
    if (registry == nullptr) {
        return;
    }
    Allocator allocator = registry->allocator;
    u32 count = grammar_registry_count(registry);
    GrammarLang* langs = langs_mut(registry);
    for (u32 index = 0; index < count; index += 1U) {
        GrammarLang* lang = &langs[index];
        grammar_query_destroy(&lang->hl);
        byte_buffer_destroy(lang->highlights_path);
        dynamic_lib_close(lang->dl);
        lang->dl = nullptr;
    }
    byte_buffer_destroy(registry->langs);
    byte_buffer_destroy(registry->rules);
    allocator_delete(allocator, GrammarRegistry, registry);
}

/**
 * return the number of declared languages in registry.
 *
 * @param registry non-null grammar registry handle
 * @return number of declared language entries
 */
[[nodiscard]] u32 grammar_registry_count(const GrammarRegistry* registry) {
    assert(registry != nullptr);
    return narrow_u32(byte_buffer_length(registry->langs) / static_cast(u64, sizeof(GrammarLang)));
}

/**
 * return the next declared grammar identifier after after, or GRAMMAR_NULL at the end.
 *
 * @param registry non-null grammar registry handle
 * @param after previous grammar identifier, or GRAMMAR_NULL to begin iteration
 * @return next live grammar identifier, or GRAMMAR_NULL when exhausted
 */
[[nodiscard]] GrammarId grammar_next_id(const GrammarRegistry* registry, GrammarId after) {
    assert(registry != nullptr);
    u32 next = after.raw + 1U;
    if (next <= grammar_registry_count(registry)) {
        return (GrammarId){ .raw = next };
    }
    return GRAMMAR_NULL;
}

/**
 * return a read-only handle for a declared language entry.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return read-only pointer to the opaque language record
 */
[[nodiscard]] const GrammarLang* grammar_lang(const GrammarRegistry* registry, GrammarId id) {
    assert(registry != nullptr);
    assert(id.raw >= 1U && id.raw <= grammar_registry_count(registry));
    return &langs_const(registry)[id.raw - 1U];
}

/**
 * return a mutable pointer to the language record for id inside registry.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return mutable pointer to the language entry
 */
[[nodiscard]] GrammarLang* grammar_lang_mut(GrammarRegistry* registry, GrammarId id) {
    assert(registry != nullptr);
    assert(id.raw >= 1U && id.raw <= grammar_registry_count(registry));
    return &langs_mut(registry)[id.raw - 1U];
}

/**
 * return the configured name slice of a declared language.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return borrowed byte slice holding the language name
 */
[[nodiscard]] ByteSlice grammar_lang_name(const GrammarRegistry* registry, GrammarId id) {
    const GrammarLang* lang = grammar_lang(registry, id);
    return slice_from_parts(lang->name, lang->name_len);
}

/**
 * report whether a grammar shared library has been loaded for id.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return true when the language library is loaded and usable
 */
[[nodiscard]] bool grammar_lang_is_loaded(const GrammarRegistry* registry, GrammarId id) {
    return grammar_lang(registry, id)->loaded;
}

/**
 * report whether a compiled highlight query is currently installed for id.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return true when a compiled highlight query is attached
 */
[[nodiscard]] bool grammar_lang_has_highlights(const GrammarRegistry* registry, GrammarId id) {
    return grammar_lang(registry, id)->hl.query != nullptr;
}

/**
 * return the explicit highlights query file path configured for id.
 *
 * @param registry non-null grammar registry handle
 * @param id live non-null grammar identifier in registry
 * @return borrowed byte slice holding the configured path, or empty when unset
 */
[[nodiscard]] ByteSlice grammar_lang_highlights_path(
    const GrammarRegistry* registry,
    GrammarId id
) {
    return byte_buffer_slice(grammar_lang(registry, id)->highlights_path);
}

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
) {
    GrammarLang* lang = grammar_lang_mut(registry, id);
    byte_buffer_clear(lang->highlights_path);
    return byte_buffer_append(lang->highlights_path, path);
}

/**
 * find a declared language identifier by exact name.
 *
 * @param registry non-null grammar registry handle
 * @param name byte slice holding the language name to locate
 * @return matching grammar identifier, or GRAMMAR_NULL when absent
 */
[[nodiscard]] GrammarId grammar_find(const GrammarRegistry* registry, ByteSlice name) {
    assert(registry != nullptr);
    u32 count = grammar_registry_count(registry);
    const GrammarLang* langs = langs_const(registry);
    for (u32 index = 0; index < count; index += 1U) {
        if (slice_eq(slice_from_parts(langs[index].name, langs[index].name_len), name)) {
            return (GrammarId){ .raw = index + 1U };
        }
    }
    return GRAMMAR_NULL;
}

/**
 * report whether name obeys grammar identifier rules.
 *
 * @param name candidate language name slice
 * @return true when name is valid
 */
[[nodiscard]] bool grammar_name_valid(ByteSlice name) {
    if (name.len == 0 || name.len > GRAMMAR_NAME_MAX) {
        return false;
    }
    for (u64 index = 0; index < name.len; index += 1U) {
        u8 ch = name.ptr[index];
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
                  || ch == '-' || ch == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

/**
 * find or create a declared language entry for name.
 *
 * @param registry non-null grammar registry handle
 * @param name valid language name slice
 * @param out_id non-null output receiving the existing or newly created identifier
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad names,
 * STATUS_ERR_OVERFLOW at capacity, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus grammar_declare(
    GrammarRegistry* registry,
    ByteSlice name,
    GrammarId* out_id
) {
    assert(registry != nullptr);
    assert(out_id != nullptr);
    if (!grammar_name_valid(name)) {
        return STATUS_ERR_INVALID;
    }
    GrammarId found = grammar_find(registry, name);
    if (!grammar_id_is_null(found)) {
        *out_id = found;
        return STATUS_OK;
    }
    if (grammar_registry_count(registry) >= GRAMMAR_LANGS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    GrammarLang lang = { 0 };
    TRY(byte_buffer_create(registry->allocator, 0, &lang.highlights_path));
    core_memcpy(lang.name, name.ptr, name.len);
    lang.name_len = narrow_u8(name.len);
    ExecStatus status = byte_buffer_append(
        registry->langs, slice_from_parts(reinterpret_cast(const u8*, &lang), sizeof(lang))
    );
    if (status != STATUS_OK) {
        byte_buffer_destroy(lang.highlights_path);
        return status;
    }
    *out_id = (GrammarId){ .raw = grammar_registry_count(registry) };
    return STATUS_OK;
}

/**
 * remove all stored rules matching lang and kind and return the surviving count.
 *
 * @param registry non-null grammar registry handle
 * @param language_id target language identifier
 * @param kind rule category to strip
 * @return number of remaining rules
 */
[[nodiscard]] static u32 remove_rules_of_kind(
    GrammarRegistry* registry,
    GrammarId language_id,
    GrammarRuleKind kind
) {
    u32 total = rule_count(registry);
    GrammarRule* rules = rules_mut(registry);
    u32 kept = 0;
    for (u32 index = 0; index < total; index += 1U) {
        GrammarRule rule = rules[index];
        if (grammar_id_eq(rule.lang, language_id) && rule.kind == kind) {
            continue;
        }
        rules[kept] = rule;
        kept += 1U;
    }
    return kept;
}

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
typedef struct {
    const ByteSlice* items;
    u32 count;
    bool catalog_default;
} RuleBatch;

/**
 * replace rules of one kind with the supplied explicit or catalog batch.
 */
[[nodiscard]] static ExecStatus set_rules(
    GrammarRegistry* registry,
    GrammarId language_id,
    GrammarRuleKind kind,
    RuleBatch batch
) {
    assert(registry != nullptr);
    assert(!grammar_id_is_null(language_id));
    for (u32 index = 0; index < batch.count; index += 1U) {
        if (batch.items[index].len == 0 || batch.items[index].len > GRAMMAR_RULE_MAX) {
            return STATUS_ERR_INVALID;
        }
    }
    u32 kept = remove_rules_of_kind(registry, language_id, kind);
    TRY(byte_buffer_resize(registry->rules, static_cast(u64, kept) * sizeof(GrammarRule)));
    if (static_cast(u64, kept) + batch.count > GRAMMAR_RULES_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    for (u32 index = 0; index < batch.count; index += 1U) {
        GrammarRule rule = { .lang = language_id,
                             .kind = kind,
                             .catalog_default = batch.catalog_default,
                             .len = narrow_u8(batch.items[index].len) };
        core_memcpy(rule.text, batch.items[index].ptr, batch.items[index].len);
        TRY(byte_buffer_append(
            registry->rules, slice_from_parts(reinterpret_cast(const u8*, &rule), sizeof(rule))
        ));
    }
    return STATUS_OK;
}

/**
 * register explicit detection rules for one grammar language.
 */
[[nodiscard]] ExecStatus grammar_set_rules(
    GrammarRegistry* registry,
    GrammarId language_id,
    GrammarRuleKind kind,
    const ByteSlice* items,
    u32 count
) {
    RuleBatch batch = { .items = items, .count = count, .catalog_default = false };
    return set_rules(registry, language_id, kind, batch);
}

/**
 * register fallback detection rules supplied by the built-in grammar catalog.
 */
[[nodiscard]] ExecStatus grammar_set_catalog_rules(
    GrammarRegistry* registry,
    GrammarId language_id,
    GrammarRuleKind kind,
    const ByteSlice* items,
    u32 count
) {
    RuleBatch batch = { .items = items, .count = count, .catalog_default = true };
    return set_rules(registry, language_id, kind, batch);
}

/**
 * remove all detection rules while keeping declared languages and loaded libraries.
 *
 * @param registry non-null grammar registry handle
 */
void grammar_clear_rules(GrammarRegistry* registry) {
    assert(registry != nullptr);
    byte_buffer_clear(registry->rules);
}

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
) {
    assert(registry != nullptr);
    assert(!grammar_id_is_null(language_id));
    const GrammarRule* rules = rules_const(registry);
    u32 count = rule_count(registry);
    for (u32 index = 0; index < count; index += 1U) {
        if (grammar_id_eq(rules[index].lang, language_id) && rules[index].kind == kind) {
            return true;
        }
    }
    return false;
}

/**
 * report whether explicit detection rules replace a category for a language.
 *
 * @param registry non-null grammar registry handle.
 * @param language_id live non-null grammar identifier.
 * @param kind rule category to inspect.
 * @return true when an explicit rule of the category is registered.
 */
[[nodiscard]] bool grammar_has_explicit_rules(
    const GrammarRegistry* registry,
    GrammarId language_id,
    GrammarRuleKind kind
) {
    assert(registry != nullptr);
    assert(!grammar_id_is_null(language_id));
    const GrammarRule* rules = rules_const(registry);
    u32 count = rule_count(registry);
    for (u32 index = 0; index < count; index += 1U) {
        if (!grammar_id_eq(rules[index].lang, language_id)) {
            continue;
        }
        if (rules[index].kind != kind) {
            continue;
        }
        if (!rules[index].catalog_default) {
            return true;
        }
    }
    return false;
}

/**
 * return the final path component.
 *
 * @param path file path or basename slice.
 * @return basename without its parent path.
 */
[[nodiscard]] static ByteSlice base_name(ByteSlice path);

/**
 * report whether an explicit extension rule matches the final path suffix.
 *
 * @param registry non-null grammar registry handle.
 * @param language_id live non-null grammar identifier.
 * @param path file path or basename slice.
 * @return true when this language has a matching explicit extension rule.
 */
[[nodiscard]] bool grammar_ext_rule_matches(
    const GrammarRegistry* registry,
    GrammarId language_id,
    ByteSlice path
) {
    assert(registry != nullptr);
    assert(!grammar_id_is_null(language_id));
    ByteSlice name = base_name(path);
    u64 dot = name.len;
    for (u64 index = 0; index < name.len; index += 1U) {
        if (name.ptr[index] == '.') {
            dot = index;
        }
    }
    if (dot == 0U || dot == name.len) {
        return false;
    }
    ByteSlice extension = slice_drop(name, dot + 1U);
    const GrammarRule* rules = rules_const(registry);
    u32 count = rule_count(registry);
    for (u32 index = 0; index < count; index += 1U) {
        const GrammarRule* rule = &rules[index];
        if (!grammar_id_eq(rule->lang, language_id)) {
            continue;
        }
        if (rule->kind != GRAMMAR_RULE_EXT || rule->catalog_default) {
            continue;
        }
        if (slice_eq(extension, slice_from_parts(rule->text, rule->len))) {
            return true;
        }
    }
    return false;
}

/** report whether a language has any explicit extension rules. */
[[nodiscard]] bool grammar_has_ext_rule(const GrammarRegistry* registry, GrammarId language_id) {
    assert(registry != nullptr);
    assert(!grammar_id_is_null(language_id));
    const GrammarRule* rules = rules_const(registry);
    u32 count = rule_count(registry);
    for (u32 index = 0; index < count; index += 1U) {
        if (!grammar_id_eq(rules[index].lang, language_id)) {
            continue;
        }
        if (rules[index].kind == GRAMMAR_RULE_EXT && !rules[index].catalog_default) {
            return true;
        }
    }
    return false;
}

/**
 * search registered detection rules for an exact text match.
 *
 * @param registry non-null grammar registry handle
 * @param kind rule category to match
 * @param text rule text slice to compare
 * @param need_loaded true to ignore rules belonging to unloaded languages
 * @return matching grammar identifier, or GRAMMAR_NULL when absent
 */
[[nodiscard]] static GrammarId find_rule(
    const GrammarRegistry* registry,
    GrammarRuleKind kind,
    ByteSlice text,
    bool need_loaded,
    bool include_defaults
) {
    u32 count = rule_count(registry);
    const GrammarRule* rules = rules_const(registry);
    const GrammarLang* langs = langs_const(registry);
    for (u32 index = 0; index < count; index += 1U) {
        const GrammarRule* rule = &rules[index];
        bool usable = !need_loaded || langs[rule->lang.raw - 1U].loaded;
        if (rule->kind != kind || !usable) {
            continue;
        }
        if (!include_defaults && rule->catalog_default) {
            continue;
        }
        ByteSlice rule_text = slice_from_parts(rule->text, rule->len);
        bool matches = slice_eq(rule_text, text);
        if (kind == GRAMMAR_RULE_SHEBANG) {
            matches = language_interpreter_matches(text, rule_text);
        }
        if (matches) {
            return rule->lang;
        }
    }
    return GRAMMAR_NULL;
}

/**
 * return the slice following the final slash separator in path.
 *
 * @param path path slice to inspect
 * @return basename slice
 */
[[nodiscard]] static ByteSlice base_name(ByteSlice path) {
    u64 base = 0;
    for (u64 index = 0; index < path.len; index += 1U) {
        if (path.ptr[index] == '/') {
            base = index + 1U;
        }
    }
    return slice_drop(path, base);
}

/**
 * read the next whitespace-delimited word from text and advance cursor.
 *
 * @param text source line slice
 * @param cursor mutable byte offset cursor
 * @return next word slice, or empty at end of text
 */
[[nodiscard]] static ByteSlice next_word(ByteSlice text, u64* cursor) {
    while (*cursor < text.len) {
        const u8 ch = text.ptr[*cursor];
        if (ch != ' ' && ch != '\t') {
            break;
        }
        *cursor += 1U;
    }
    u64 start = *cursor;
    while (*cursor < text.len) {
        const u8 ch = text.ptr[*cursor];
        const bool is_space = ch == ' ' || ch == '\t';
        if (is_space || ch == '\r') {
            break;
        }
        *cursor += 1U;
    }
    return slice_sub(text, start, *cursor);
}

/**
 * extract the direct or env-dispatched interpreter basename from a shebang line.
 *
 * @param line first line slice of a file
 * @return interpreter basename slice, or empty when absent
 */
[[nodiscard]] static ByteSlice shebang_interpreter(ByteSlice line) {
    if (line.len < 2U) {
        return slice_empty();
    }
    if (line.ptr[0] != '#' || line.ptr[1] != '!') {
        return slice_empty();
    }
    u64 pos = 2U;
    ByteSlice word = base_name(next_word(line, &pos));
    if (!slice_eq(word, SLICE_LIT("env"))) {
        return word;
    }
    for (;;) {
        word = next_word(line, &pos);
        if (word.len == 0 || word.ptr[0] != '-') {
            return base_name(word);
        }
    }
}

/**
 * detect a language matching basename, final extension, or shebang interpreter.
 *
 * @param registry non-null grammar registry handle
 * @param path file path or basename slice
 * @param first_line first line of the file for shebang inspection
 * @param need_loaded true to require the language library to be loaded
 * @return matching grammar identifier, or GRAMMAR_NULL when nothing matches
 */
[[nodiscard]] static GrammarId detect_rules(
    const GrammarRegistry* registry,
    ByteSlice path,
    ByteSlice first_line,
    bool need_loaded,
    bool include_defaults
) {
    assert(registry != nullptr);
    ByteSlice name = base_name(path);
    GrammarId id = find_rule(registry, GRAMMAR_RULE_NAME, name, need_loaded, include_defaults);
    if (!grammar_id_is_null(id)) {
        return id;
    }
    u64 dot = name.len;
    for (u64 index = 0; index < name.len; index += 1U) {
        if (name.ptr[index] == '.') {
            dot = index;
        }
    }
    if (dot < name.len && dot > 0) {
        id = find_rule(
            registry, GRAMMAR_RULE_EXT, slice_drop(name, dot + 1U), need_loaded, include_defaults
        );
        if (!grammar_id_is_null(id)) {
            return id;
        }
    }
    ByteSlice interpreter = shebang_interpreter(first_line);
    if (interpreter.len == 0) {
        return GRAMMAR_NULL;
    }
    return find_rule(registry, GRAMMAR_RULE_SHEBANG, interpreter, need_loaded, include_defaults);
}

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
) {
    return detect_rules(registry, path, first_line, true, true);
}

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
) {
    return detect_rules(registry, path, first_line, false, true);
}

/**
 * detect a declared language while excluding catalog fallback rules.
 */
[[nodiscard]] GrammarId grammar_detect_explicit(
    const GrammarRegistry* registry,
    ByteSlice path,
    ByteSlice first_line
) {
    return detect_rules(registry, path, first_line, false, false);
}

/**
 * detect a loaded language while excluding catalog fallback rules.
 */
[[nodiscard]] GrammarId grammar_explicit_loaded(
    const GrammarRegistry* registry,
    ByteSlice path,
    ByteSlice first_line
) {
    return detect_rules(registry, path, first_line, true, false);
}
