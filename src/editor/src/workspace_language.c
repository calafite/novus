/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2026-12-31
 */
#include "workspace_internal.h"

#include "buffer/buffer.h"
#include "config/langconf.h"
#include "core/mem.h"
#include "core/types.h"
#include "lsp/host.h"
#include "syntax/language_defaults.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"

#include <assert.h>

/**
 * compute the effective layout configuration for a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @return layout configuration incorporating per-language tab width overrides.
 */
LayoutConfig ws_buffer_layout(const Workspace* workspace, const BufferSlot* slot) {
    assert(workspace != nullptr);
    LayoutConfig layout = workspace->options.layout;
    if (slot->indent.set) {
        layout.tabstop = slot->indent.tab_width;
    }
    return layout;
}

/**
 * use the configured tab width as a space indentation unit.
 *
 * @param slot non-null target buffer slot.
 */
static void set_space_indent(BufferSlot* slot) {
    u32 unit_width = min_u32(slot->indent.tab_width, LANGCONF_UNIT_CAPACITY);
    slot->indent.unit_len = narrow_u8(unit_width);
    core_memset(slot->indent.unit, ' ', unit_width);
}

/**
 * apply language configuration indentation and auto-pair rules onto a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null target buffer slot.
 */
static void apply_lang_opts(Workspace* workspace, BufferSlot* slot) {
    ByteSlice name = slice_empty();
    const LangEntry* entry = nullptr;
    if (ws_buffer_language(workspace, slot, &name)) {
        entry = langconf_find(workspace->langconf, name);
    }
    slot->pairs = (LangPairs){ 0 };
    if (entry != nullptr) {
        slot->pairs = langconf_entry_pairs(entry);
    }
    slot->indent = (LangIndent){ 0 };
    bool explicit_unit = false;
    const BuiltinLanguage* language = language_defaults_find(name);
    if (language != nullptr && language->indent_unit != nullptr) {
        bool valid = langconf_indent_make(
            &slot->indent, language->tab_width, slice_from_cstr(language->indent_unit)
        );
        assert(valid);
        static_cast(void, valid);
    }
    if (entry != nullptr) {
        LangIndent configured = langconf_entry_indent(entry);
        if (configured.set) {
            if (!slot->indent.set) {
                bool valid = langconf_indent_make(&slot->indent, 4U, SLICE_LIT("    "));
                assert(valid);
                static_cast(void, valid);
            }
            if (configured.tab_width_set) {
                slot->indent.tab_width = configured.tab_width;
                slot->indent.tab_width_set = true;
            }
            if (configured.unit_set) {
                slot->indent.expandtab = configured.expandtab;
                slot->indent.unit_len = configured.unit_len;
                core_memcpy(slot->indent.unit, configured.unit, configured.unit_len);
                slot->indent.unit_set = true;
                explicit_unit = true;
            }
        }
    }
    if (slot->indent.set && workspace->options.tabstop_overridden) {
        slot->indent.tab_width = workspace->options.layout.tabstop;
        bool preserve_unit = explicit_unit && workspace->options.tabstop_from_rc;
        if (slot->indent.expandtab && !preserve_unit) {
            set_space_indent(slot);
        }
    }
    if (slot->indent.set && workspace->options.expandtab_overridden) {
        bool was_expandtab = slot->indent.expandtab;
        bool wants_expandtab = workspace->options.expandtab;
        bool tab_unit = slot->indent.unit_len == 1U && slot->indent.unit[0] == '\t';
        bool makefile = slice_eq(name, SLICE_LIT("makefile"));
        bool preserve_unit =
            explicit_unit && tab_unit && makefile && workspace->options.expandtab_from_rc;
        bool convert_to_spaces = !was_expandtab && wants_expandtab && !preserve_unit;
        slot->indent.expandtab = wants_expandtab && !preserve_unit;
        if (was_expandtab && !wants_expandtab) {
            slot->indent.unit_len = 1U;
            slot->indent.unit[0] = '\t';
        } else if (convert_to_spaces) {
            set_space_indent(slot);
        }
    }
    session_sync_tabstop(workspace->session, slot, ws_buffer_layout(workspace, slot).tabstop);
}

/**
 * refresh indentation and auto-pair options across all open buffers from language config.
 *
 * @param workspace non-null workspace handle.
 */
void ws_refresh_language(Workspace* workspace) {
    assert(workspace != nullptr);
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        apply_lang_opts(workspace, ws_slot_mut(workspace, id));
    }
}

/**
 * return whether a buffer slot expands tabs to spaces.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @return true when spaces should be inserted for indentation.
 */
bool ws_buffer_expandtab(const Workspace* workspace, const BufferSlot* slot) {
    assert(workspace != nullptr);
    if (slot->indent.set) {
        return slot->indent.expandtab;
    }
    return workspace->options.expandtab;
}

/**
 * return the effective indentation width in columns for a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @param tabstop fallback tabstop width when expandtab indentation is not overridden.
 * @return effective indentation width in columns.
 */
u32 ws_indent_width(const Workspace* workspace, const BufferSlot* slot, u32 tabstop) {
    assert(workspace != nullptr);
    static_cast(void, workspace);
    if (slot->indent.set && slot->indent.expandtab) {
        return slot->indent.unit_len;
    }
    return tabstop;
}

/**
 * configure highlighting on a buffer slot using a grammar identifier or built-in lexer.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null target buffer slot.
 * @param grammar grammar identifier to attach, or GRAMMAR_NULL for built-in lexing.
 * @param kind built-in lexer kind used when grammar is GRAMMAR_NULL.
 * @return success status STATUS_OK, or a grammar attach error.
 */
[[nodiscard]] ExecStatus ws_set_language(
    Workspace* workspace,
    BufferSlot* slot,
    GrammarId grammar,
    LexerKind kind
) {
    assert(workspace != nullptr);
    assert(slot != nullptr);
    if (grammar_id_is_null(grammar)) {
        if (grammar_parse_is_active(slot->gparse)) {
            TRY(grammar_parse_attach(slot->gparse, workspace->grammars, GRAMMAR_NULL));
            syntax_cache_reset(slot->syntax);
        }
        if (kind != syntax_cache_kind(slot->syntax)) {
            syntax_cache_set_kind(slot->syntax, kind);
        }
        apply_lang_opts(workspace, slot);
        return STATUS_OK;
    }
    if (!grammar_id_eq(grammar_parse_lang(slot->gparse), grammar)) {
        TRY(grammar_parse_attach(slot->gparse, workspace->grammars, grammar));
    }
    syntax_cache_set_kind(slot->syntax, LEXER_PLAIN);
    apply_lang_opts(workspace, slot);
    return STATUS_OK;
}

/**
 * read up to GRAMMAR_SHEBANG_LINE_MAX bytes from the first line of a buffer.
 *
 * @param buffer non-null buffer to inspect.
 * @param scratch caller-owned buffer of at least GRAMMAR_SHEBANG_LINE_MAX bytes.
 * @return slice covering the first line excluding LF.
 */
ByteSlice ws_first_line(const Buffer* buffer, u8* scratch) {
    u64 read_len = min_u64(buffer_total_bytes(buffer), GRAMMAR_SHEBANG_LINE_MAX);
    u64 end = 0;
    if (read_len > 0 && buffer_read(buffer, 0, read_len, scratch) == STATUS_OK) {
        while (end < read_len && scratch[end] != '\n') {
            end += 1U;
        }
    }
    return slice_from_parts(scratch, end);
}

/**
 * find an explicit registry rule match before applying built-in fallbacks.
 */
[[nodiscard]] static GrammarId detect_configured_grammar(
    const Workspace* workspace,
    ByteSlice path,
    ByteSlice line
) {
    return grammar_detect_explicit(workspace->grammars, path, line);
}

/**
 * check whether explicit extension rules let a grammar handle a path.
 *
 * @param workspace active workspace with a grammar registry.
 * @param grammar live non-null grammar identifier.
 * @param path detected file path.
 * @return true when the grammar has no explicit extensions or one matches.
 */
[[nodiscard]] static bool extension_allowed(
    const Workspace* workspace,
    GrammarId grammar,
    ByteSlice path
) {
    if (!grammar_has_explicit_rules(workspace->grammars, grammar, GRAMMAR_RULE_EXT)) {
        return true;
    }
    return grammar_ext_rule_matches(workspace->grammars, grammar, path);
}

/**
 * prefer the loaded tsx grammar for typescript files with a tsx extension.
 *
 * @param workspace active workspace with a grammar registry.
 * @param language language name selected for the file.
 * @param path detected file path.
 * @return tsx grammar, or GRAMMAR_NULL when it does not apply.
 */
[[nodiscard]] static GrammarId tsx_grammar(
    const Workspace* workspace,
    ByteSlice language,
    ByteSlice path
) {
    if (!slice_eq(language, SLICE_LIT("typescript"))) {
        return GRAMMAR_NULL;
    }
    if (!slice_ends_with(path, SLICE_LIT(".tsx"))) {
        return GRAMMAR_NULL;
    }
    GrammarId tsx = grammar_find(workspace->grammars, SLICE_LIT("tsx"));
    if (grammar_id_is_null(tsx) || !extension_allowed(workspace, tsx, path)) {
        return GRAMMAR_NULL;
    }
    if (!grammar_lang_is_loaded(workspace->grammars, tsx)) {
        return GRAMMAR_NULL;
    }
    return tsx;
}

/**
 * select a loaded grammar for a built-in language when no explicit rule matched.
 * explicit extension and shebang lists limit the files a grammar attaches to.
 *
 * @param workspace active workspace with a grammar registry.
 * @param language built-in language detected from the path or first line.
 * @param path detected file path.
 * @return loaded grammar, or GRAMMAR_NULL to use the built-in lexer.
 */
[[nodiscard]] static GrammarId detect_builtin_grammar(
    const Workspace* workspace,
    const BuiltinLanguage* language,
    ByteSlice path
) {
    const char* name = language->name;
    if (language->grammar != nullptr) {
        name = language->grammar;
    }
    GrammarId grammar = grammar_find(workspace->grammars, slice_from_cstr(name));
    if (!grammar_id_is_null(grammar) && !extension_allowed(workspace, grammar, path)) {
        return GRAMMAR_NULL;
    }
    GrammarId tsx = tsx_grammar(workspace, slice_from_cstr(language->name), path);
    if (!grammar_id_is_null(tsx)) {
        return tsx;
    }
    if (grammar_id_is_null(grammar)) {
        return GRAMMAR_NULL;
    }
    bool by_shebang = language_defaults_detect(path, slice_empty()) != language;
    bool limited = grammar_has_explicit_rules(workspace->grammars, grammar, GRAMMAR_RULE_SHEBANG);
    if (by_shebang && limited) {
        return GRAMMAR_NULL;
    }
    if (!grammar_lang_is_loaded(workspace->grammars, grammar)) {
        return GRAMMAR_NULL;
    }
    return grammar;
}

[[nodiscard]] static ByteSlice builtin_language_name(const BuiltinLanguage* language);

/**
 * store a language identity in the buffer slot so registry growth cannot invalidate it.
 *
 * @param slot non-null buffer slot owning the language name.
 * @param name language name, at most the grammar name limit.
 */
void ws_set_buffer_language(BufferSlot* slot, ByteSlice name) {
    assert(name.len <= GRAMMAR_NAME_MAX);
    core_memset(slot->language_name, 0, sizeof(slot->language_name));
    if (name.len > 0U) {
        core_memcpy(slot->language_name, name.ptr, name.len);
    }
    slot->language_name_len = narrow_u8(name.len);
}

/**
 * resolve the configuration language name for a buffer slot when known.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot to inspect.
 * @param out_name non-null output receiving the borrowed language name slice.
 * @return true when a language name is resolved, false for plain text.
 */
bool ws_buffer_language(const Workspace* workspace, const BufferSlot* slot, ByteSlice* out_name) {
    assert(workspace != nullptr);
    if (slot->language_name_len > 0U) {
        *out_name = slice_from_parts(slot->language_name, slot->language_name_len);
        return true;
    }
    if (grammar_parse_is_active(slot->gparse)) {
        ByteSlice grammar_name =
            grammar_lang_name(workspace->grammars, grammar_parse_lang(slot->gparse));
        *out_name = grammar_name;
        return true;
    }
    if (syntax_cache_kind(slot->syntax) != LEXER_PLAIN) {
        *out_name = lexer_name(syntax_cache_kind(slot->syntax));
        return true;
    }
    return false;
}

/**
 * return the stable configuration name for a built-in language record.
 */
[[nodiscard]] static ByteSlice builtin_language_name(const BuiltinLanguage* language) {
    return slice_from_cstr(language->name);
}

/**
 * name the language a file path would be highlighted as.
 *
 * @param workspace non-null workspace handle.
 * @param path file path, which need not exist.
 * @param out_name non-null destination for a borrowed language name.
 * @return true when the path is recognised.
 */
bool ws_path_language(const Workspace* workspace, ByteSlice path, ByteSlice* out_name) {
    assert(workspace != nullptr);
    GrammarId configured = detect_configured_grammar(workspace, path, slice_empty());
    if (!grammar_id_is_null(configured)) {
        *out_name = grammar_lang_name(workspace->grammars, configured);
        return true;
    }
    const BuiltinLanguage* language = language_defaults_detect(path, slice_empty());
    if (language != nullptr) {
        *out_name = builtin_language_name(language);
        return true;
    }
    return false;
}

/**
 * detect and apply either a loaded user grammar or built-in lexer for a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null target buffer slot.
 * @param path file path used for detection rules.
 * @return success status STATUS_OK, or a language attach error.
 */
ExecStatus ws_detect_syntax(Workspace* workspace, BufferSlot* slot, ByteSlice path) {
    u8 head[GRAMMAR_SHEBANG_LINE_MAX];
    ByteSlice line = ws_first_line(slot->buf, head);
    const BuiltinLanguage* language = language_defaults_detect(path, line);
    GrammarId explicit = grammar_detect_explicit(workspace->grammars, path, line);
    GrammarId declared = grammar_detect_declared(workspace->grammars, path, line);
    GrammarId grammar = GRAMMAR_NULL;
    LexerKind kind = LEXER_PLAIN;
    if (!grammar_id_is_null(explicit)) {
        ws_set_buffer_language(slot, grammar_lang_name(workspace->grammars, explicit));
        ByteSlice explicit_name = grammar_lang_name(workspace->grammars, explicit);
        grammar = tsx_grammar(workspace, explicit_name, path);
        if (grammar_id_is_null(grammar) && grammar_lang_is_loaded(workspace->grammars, explicit)) {
            grammar = explicit;
        }
        if (grammar_id_is_null(grammar)) {
            const BuiltinLanguage* explicit_language = language_defaults_find(explicit_name);
            if (explicit_language == nullptr) {
                explicit_language =
                    language_defaults_find(grammar_lang_name(workspace->grammars, explicit));
            }
            if (explicit_language != nullptr) {
                kind = explicit_language->lexer;
            } else if (language != nullptr) {
                kind = language->lexer;
            }
        }
    } else if (language != nullptr) {
        ws_set_buffer_language(slot, builtin_language_name(language));
        kind = language->lexer;
        grammar = detect_builtin_grammar(workspace, language, path);
    } else if (!grammar_id_is_null(declared)) {
        ws_set_buffer_language(slot, grammar_lang_name(workspace->grammars, declared));
        if (grammar_lang_is_loaded(workspace->grammars, declared)) {
            grammar = declared;
        }
    } else {
        grammar = grammar_detect(workspace->grammars, path, line);
        if (!grammar_id_is_null(grammar)) {
            ws_set_buffer_language(slot, grammar_lang_name(workspace->grammars, grammar));
        } else {
            kind = syntax_detect(slot->buf, path);
            ByteSlice name = slice_empty();
            if (kind != LEXER_PLAIN) {
                name = lexer_name(kind);
            }
            ws_set_buffer_language(slot, name);
        }
    }
    return ws_set_language(workspace, slot, grammar, kind);
}

/**
 * clear a stale missing-grammar hint once the focused buffer gains an active grammar.
 *
 * @param workspace non-null workspace handle.
 */
static void clear_grammar_hint(Workspace* workspace) {
    MsgLog* log = workspace->msg_log;
    if (log->message_len == 0 || view_id_is_null(session_focus(workspace->session))) {
        return;
    }
    ByteSlice message = slice_from_parts(log->message, log->message_len);
    if (!slice_starts_with(message, SLICE_LIT("no grammar for "))) {
        return;
    }
    if (grammar_parse_is_active(ws_focused_buffer_const(workspace)->gparse)) {
        log->message_len = 0;
        log->message_is_error = false;
    }
}

/**
 * re-run language detection on every buffer without an explicit syntax override.
 *
 * @param workspace non-null workspace handle.
 * @return success status STATUS_OK, or a grammar or LSP sync error.
 */
[[nodiscard]] ExecStatus ws_redetect_syntax(Workspace* workspace) {
    assert(workspace != nullptr);
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        BufferSlot* slot = ws_slot_mut(workspace, id);
        if (slot->syntax_overridden) {
            continue;
        }
        TRY(ws_detect_syntax(workspace, slot, buffer_file_path(slot->buf)));
        TRY(lsp_sync_buffer(workspace->lsp, id.raw));
    }
    clear_grammar_hint(workspace);
    return STATUS_OK;
}
