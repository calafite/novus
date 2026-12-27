/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-27
 */
#include "grammar/grammar.h"

#include "core/dl.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

static GrammarLang* langs_of(const GrammarRegistry* reg) {
    return (GrammarLang*)reg->langs.data;
}

static GrammarRule* rules_of(const GrammarRegistry* reg) {
    return (GrammarRule*)reg->rules.data;
}

static uint32_t rule_count(const GrammarRegistry* reg) {
    return u32_from_u64(reg->rules.len / (uint64_t)sizeof(GrammarRule));
}

void grammar_registry_init(GrammarRegistry* reg) {
    assert(reg != nullptr);
    *reg = (GrammarRegistry){ 0 };
    heap_buf_init(&reg->langs);
    heap_buf_init(&reg->rules);
}

void grammar_registry_destroy(GrammarRegistry* reg) {
    assert(reg != nullptr);
    for (uint32_t i = 0; i < grammar_count(reg); i += 1U) {
        GrammarLang* lang = &langs_of(reg)[i];
        grammar_query_destroy(&lang->hl);
        heap_buf_destroy(&lang->highlights_path);
        dynamic_lib_close(lang->dl);
        lang->dl = nullptr;
    }
    heap_buf_destroy(&reg->langs);
    heap_buf_destroy(&reg->rules);
}

uint32_t grammar_count(const GrammarRegistry* reg) {
    assert(reg != nullptr);
    return u32_from_u64(reg->langs.len / (uint64_t)sizeof(GrammarLang));
}

GrammarId grammar_next_id(const GrammarRegistry* reg, GrammarId after) {
    assert(reg != nullptr);
    uint32_t next = after.raw + 1U;
    return next <= grammar_count(reg) ? (GrammarId){ .raw = next } : GRAMMAR_NULL;
}

const GrammarLang* grammar_lang(const GrammarRegistry* reg, GrammarId id) {
    assert(reg != nullptr);
    assert(id.raw >= 1U && id.raw <= grammar_count(reg));
    return &langs_of(reg)[id.raw - 1U];
}

GrammarLang* grammar_lang_mut(GrammarRegistry* reg, GrammarId id) {
    assert(reg != nullptr);
    assert(id.raw >= 1U && id.raw <= grammar_count(reg));
    return &langs_of(reg)[id.raw - 1U];
}

ByteSlice grammar_name(const GrammarRegistry* reg, GrammarId id) {
    const GrammarLang* lang = grammar_lang(reg, id);
    return slice_from_parts(lang->name, lang->name_len);
}

GrammarId grammar_find(const GrammarRegistry* reg, ByteSlice name) {
    assert(reg != nullptr);
    for (uint32_t i = 0; i < grammar_count(reg); i += 1U) {
        const GrammarLang* lang = &langs_of(reg)[i];
        if (slice_eq(slice_from_parts(lang->name, lang->name_len), name)) {
            return (GrammarId){ .raw = i + 1U };
        }
    }
    return GRAMMAR_NULL;
}

bool grammar_name_valid(ByteSlice name) {
    if (name.len == 0 || name.len > GRAMMAR_NAME_MAX) {
        return false;
    }
    for (uint64_t i = 0; i < name.len; i += 1U) {
        uint8_t ch = name.ptr[i];
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
                  || ch == '-' || ch == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] ExecStatus grammar_declare(GrammarRegistry* reg, ByteSlice name, GrammarId* out) {
    assert(reg != nullptr);
    assert(out != nullptr);
    if (!grammar_name_valid(name)) {
        return STATUS_ERR_INVALID;
    }
    GrammarId found = grammar_find(reg, name);
    if (!grammar_id_is_null(found)) {
        *out = found;
        return STATUS_OK;
    }
    if (grammar_count(reg) >= GRAMMAR_LANGS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    GrammarLang lang = { 0 };
    heap_buf_init(&lang.highlights_path);
    core_memcpy(lang.name, name.ptr, name.len);
    lang.name_len = u8_from_u64(name.len);
    ExecStatus st = heap_buf_append(&reg->langs, &lang, sizeof(lang));
    if (st != STATUS_OK) {
        return st;
    }
    *out = (GrammarId){ .raw = grammar_count(reg) };
    return STATUS_OK;
}

[[nodiscard]] ExecStatus grammar_set_rules(
    GrammarRegistry* reg,
    GrammarId lang,
    GrammarRuleKind kind,
    const ByteSlice* items,
    uint32_t count
) {
    assert(reg != nullptr);
    assert(!grammar_id_is_null(lang));
    for (uint32_t i = 0; i < count; i += 1U) {
        if (items[i].len == 0 || items[i].len > GRAMMAR_RULE_MAX) {
            return STATUS_ERR_INVALID;
        }
    }
    uint32_t total = rule_count(reg);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < total; i += 1U) {
        GrammarRule rule = rules_of(reg)[i];
        if (grammar_id_eq(rule.lang, lang) && rule.kind == kind) {
            continue;
        }
        rules_of(reg)[kept] = rule;
        kept += 1U;
    }
    if ((uint64_t)kept + count > GRAMMAR_RULES_MAX) {
        reg->rules.len = (uint64_t)kept * sizeof(GrammarRule);
        return STATUS_ERR_OVERFLOW;
    }
    reg->rules.len = (uint64_t)kept * sizeof(GrammarRule);
    for (uint32_t i = 0; i < count; i += 1U) {
        GrammarRule rule = { .lang = lang, .kind = kind, .len = u8_from_u64(items[i].len) };
        core_memcpy(rule.text, items[i].ptr, items[i].len);
        ExecStatus st = heap_buf_append(&reg->rules, &rule, sizeof(rule));
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

void grammar_clear_rules(GrammarRegistry* reg) {
    assert(reg != nullptr);
    reg->rules.len = 0;
}

bool grammar_has_rules(const GrammarRegistry* reg, GrammarId lang, GrammarRuleKind kind) {
    assert(reg != nullptr);
    assert(!grammar_id_is_null(lang));
    const GrammarRule* rules = rules_of(reg);
    uint32_t count = rule_count(reg);
    for (uint32_t i = 0; i < count; i += 1U) {
        if (grammar_id_eq(rules[i].lang, lang) && rules[i].kind == kind) {
            return true;
        }
    }
    return false;
}

static bool lang_usable(const GrammarRegistry* reg, GrammarId id) {
    return langs_of(reg)[id.raw - 1U].loaded;
}

static GrammarId find_rule(
    const GrammarRegistry* reg,
    GrammarRuleKind kind,
    ByteSlice text,
    bool need_loaded
) {
    for (uint32_t i = 0; i < rule_count(reg); i += 1U) {
        const GrammarRule* rule = &rules_of(reg)[i];
        if (rule->kind == kind && (!need_loaded || lang_usable(reg, rule->lang))
            && slice_eq(slice_from_parts(rule->text, rule->len), text)) {
            return rule->lang;
        }
    }
    return GRAMMAR_NULL;
}

static ByteSlice base_name(ByteSlice path) {
    uint64_t base = 0;
    for (uint64_t i = 0; i < path.len; i += 1U) {
        if (path.ptr[i] == '/') {
            base = i + 1U;
        }
    }
    return slice_drop(path, base);
}

static ByteSlice next_word(ByteSlice text, uint64_t* pos) {
    while (*pos < text.len && (text.ptr[*pos] == ' ' || text.ptr[*pos] == '\t')) {
        *pos += 1U;
    }
    uint64_t start = *pos;
    while (*pos < text.len && text.ptr[*pos] != ' ' && text.ptr[*pos] != '\t'
           && text.ptr[*pos] != '\r') {
        *pos += 1U;
    }
    return slice_sub(text, start, *pos);
}

static ByteSlice shebang_interpreter(ByteSlice line) {
    if (line.len < 2U || line.ptr[0] != '#' || line.ptr[1] != '!') {
        return slice_empty();
    }
    uint64_t pos = 2;
    ByteSlice word = base_name(next_word(line, &pos));
    if (!slice_eq(word, slice_from_cstr("env"))) {
        return word;
    }
    for (;;) {
        word = next_word(line, &pos);
        if (word.len == 0 || word.ptr[0] != '-') {
            return base_name(word);
        }
    }
}

static GrammarId detect_rules(
    const GrammarRegistry* reg,
    ByteSlice path,
    ByteSlice first_line,
    bool need_loaded
) {
    assert(reg != nullptr);
    ByteSlice name = base_name(path);
    GrammarId id = find_rule(reg, GRAMMAR_RULE_NAME, name, need_loaded);
    if (!grammar_id_is_null(id)) {
        return id;
    }
    uint64_t dot = name.len;
    for (uint64_t i = 0; i < name.len; i += 1U) {
        if (name.ptr[i] == '.') {
            dot = i;
        }
    }
    if (dot < name.len && dot > 0) {
        id = find_rule(reg, GRAMMAR_RULE_EXT, slice_drop(name, dot + 1U), need_loaded);
        if (!grammar_id_is_null(id)) {
            return id;
        }
    }
    ByteSlice interp = shebang_interpreter(first_line);
    if (interp.len == 0) {
        return GRAMMAR_NULL;
    }
    return find_rule(reg, GRAMMAR_RULE_SHEBANG, interp, need_loaded);
}

GrammarId grammar_detect(const GrammarRegistry* reg, ByteSlice path, ByteSlice first_line) {
    return detect_rules(reg, path, first_line, true);
}

GrammarId grammar_detect_declared(
    const GrammarRegistry* reg,
    ByteSlice path,
    ByteSlice first_line
) {
    return detect_rules(reg, path, first_line, false);
}
