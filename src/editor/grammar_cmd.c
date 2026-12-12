/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-12
 */
#include "editor/grammar_cmd.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"
#include "syntax/lex.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t LANGUAGE_ITEMS_MAX = 32;

static void fail(Workspace* ws, const char* text) {
    ws_set_message(ws, text);
}

/*
 * purpose: append one terminated string to the report buffer.
 * invariants: the source remains borrowed and is never modified.
 * algorithm: measure the string and append exactly its non-terminating bytes.
 * params: text is the destination and value is the source string.
 * returns: the append status, including allocation failure.
 */
static ExecStatus append_text(HeapBuf* text, const char* value) {
    ByteSlice slice = slice_from_cstr(value);
    return heap_buf_append(text, slice.ptr, slice.len);
}

/*
 * purpose: append one language entry with its lexer and catalog capabilities.
 * invariants: the supplied name remains unchanged and appears exactly once in the row.
 * algorithm: append the name, capability labels, install command when catalogued, and newline.
 * params: text is the destination, name is catalog metadata, and the booleans select capabilities.
 * returns: the append status, including allocation failure.
 */
static ExecStatus append_language_line(
    HeapBuf* text,
    ByteSlice name,
    bool builtin,
    bool catalog_entry
) {
    ExecStatus st = heap_buf_append(text, name.ptr, name.len);
    if (st == STATUS_OK) {
        st = append_text(text, " - ");
    }
    if (st == STATUS_OK && builtin) {
        st = append_text(text, catalog_entry ? "built-in lexer fallback" : "built-in lexer");
    }
    if (st == STATUS_OK && builtin && catalog_entry) {
        st = append_text(text, "; ");
    }
    if (st == STATUS_OK && catalog_entry) {
        st = append_text(
            text, grammar_supported()
                      ? "optional Tree-sitter grammar; run :grammar-install "
                      : "optional Tree-sitter grammar disabled; run :grammar-install "
        );
    }
    if (st == STATUS_OK && catalog_entry) {
        st = heap_buf_append(text, name.ptr, name.len);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(text, "\n", 1U);
    }
    return st;
}

/*
 * purpose: open a read-only report of selectable lexers and catalog grammars.
 * invariants: shared names appear once, and the built-in lexer is identified as fallback.
 * algorithm: merge the static lexer and catalog metadata into a scratch buffer, then focus it.
 * params: ws is the active workspace.
 * returns: success or the allocation/edit failure; no installation or library loading is run.
 */
[[nodiscard]] ExecStatus gcmd_languages(Workspace* ws) {
    assert(ws != nullptr);
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    ExecStatus st = append_text(&text, "Built-in lexers and optional grammars\n\n");
    for (uint32_t i = 0; st == STATUS_OK && i < lexer_selectable_count(); i += 1U) {
        ByteSlice name = lexer_name(lexer_selectable(i));
        bool catalog_entry = grammar_catalog_find(name) != nullptr;
        st = append_language_line(&text, name, true, catalog_entry);
    }
    for (uint32_t i = 0; st == STATUS_OK && i < grammar_catalog_count(); i += 1U) {
        ByteSlice name = slice_from_cstr(grammar_catalog_at(i)->name);
        LexerKind kind = LEXER_PLAIN;
        if (!lexer_from_name(name, &kind)) {
            st = append_language_line(&text, name, false, true);
        }
    }
    if (st == STATUS_OK && !grammar_supported()) {
        st = append_text(&text, "\nTree-sitter support was disabled in this build.\n");
    }
    BufferId id = BUFFER_NULL;
    if (st == STATUS_OK) {
        st = ws_new_scratch(ws, &id);
    }
    if (st == STATUS_OK) {
        st = buffer_apply_edit(
            &ws_buffer(ws, id)->buf, 0, 0, slice_from_parts(text.data, text.len), slice_empty(),
            slice_empty(), nullptr
        );
    }
    heap_buf_destroy(&text);
    if (st == STATUS_OK) {
        st = ws_set_view_buffer(ws, ws->focus, id);
    }
    return st;
}

static bool keyword_kind(ByteSlice word, GrammarRuleKind* out) {
    if (slice_eq(word, slice_from_cstr("ext"))) {
        *out = GRAMMAR_RULE_EXT;
        return true;
    }
    if (slice_eq(word, slice_from_cstr("name"))) {
        *out = GRAMMAR_RULE_NAME;
        return true;
    }
    if (slice_eq(word, slice_from_cstr("shebang"))) {
        *out = GRAMMAR_RULE_SHEBANG;
        return true;
    }
    return false;
}

static ExecStatus apply_rules(
    Workspace* ws,
    GrammarId lang,
    GrammarRuleKind kind,
    const ByteSlice* items,
    uint32_t count
) {
    ExecStatus st = grammar_set_rules(&ws->grammars, lang, kind, items, count);
    if (st == STATUS_ERR_INVALID) {
        fail(ws, "language: empty or overlong ext, name or shebang value");
    } else if (st == STATUS_ERR_OVERFLOW) {
        fail(ws, "language: too many ext, name and shebang rules");
    }
    return st;
}

[[nodiscard]] ExecStatus gcmd_language(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    assert(ws != nullptr);
    if (argc < 1U) {
        fail(ws, "usage: language <name> ext <ext...> [name <file...>] [shebang <interp...>]");
        return STATUS_ERR_INVALID;
    }
    if (!grammar_name_valid(args[0])) {
        fail(ws, "language: name must be 1-32 letters, digits, '-' or '_'");
        return STATUS_ERR_INVALID;
    }
    ByteSlice items[LANGUAGE_ITEMS_MAX];
    GrammarId lang = GRAMMAR_NULL;
    ExecStatus st = grammar_declare(&ws->grammars, args[0], &lang);
    if (st == STATUS_ERR_OVERFLOW) {
        fail(ws, "language: too many languages");
    }
    if (st != STATUS_OK) {
        return st;
    }
    uint32_t pos = 1;
    while (pos < argc) {
        GrammarRuleKind kind = GRAMMAR_RULE_EXT;
        if (!keyword_kind(args[pos], &kind)) {
            fail(ws, "language: expected ext, name or shebang");
            return STATUS_ERR_INVALID;
        }
        pos += 1U;
        uint32_t count = 0;
        GrammarRuleKind next = GRAMMAR_RULE_EXT;
        while (pos < argc && !keyword_kind(args[pos], &next)) {
            ByteSlice item = args[pos];
            if (kind == GRAMMAR_RULE_EXT && item.len > 0 && item.ptr[0] == '.') {
                item = slice_drop(item, 1);
            }
            items[count] = item;
            count += 1U;
            pos += 1U;
        }
        if (count == 0) {
            fail(ws, "language: keyword without values");
            return STATUS_ERR_INVALID;
        }
        st = apply_rules(ws, lang, kind, items, count);
        if (st != STATUS_OK) {
            return st == STATUS_ERR_OOM ? st : STATUS_ERR_INVALID;
        }
    }
    return ws_redetect_syntax(ws);
}

static ByteSlice query_kind_name(QueryErrorKind kind) {
    switch (kind) {
    case QUERY_ERR_SYNTAX:
        return slice_from_cstr("syntax error");
    case QUERY_ERR_NODE_TYPE:
        return slice_from_cstr("unknown node type");
    case QUERY_ERR_FIELD:
        return slice_from_cstr("unknown field");
    case QUERY_ERR_CAPTURE:
        return slice_from_cstr("bad capture");
    case QUERY_ERR_STRUCTURE:
        return slice_from_cstr("impossible pattern");
    case QUERY_ERR_LANGUAGE:
        return slice_from_cstr("bad language");
    }
    return slice_from_cstr("error");
}

static void start_message(MsgBuf* msg, const char* verb, ByteSlice lang) {
    *msg = (MsgBuf){ 0 };
    msgbuf_append(msg, slice_from_cstr(verb));
    msgbuf_append(msg, slice_from_cstr(" "));
    msgbuf_append(msg, lang);
    msgbuf_append(msg, slice_from_cstr(": "));
}

static void report_failure(
    Workspace* ws,
    const char* verb,
    ByteSlice lang,
    ByteSlice path,
    const GrammarReport* rep
) {
    MsgBuf msg = { 0 };
    start_message(&msg, verb, lang);
    switch (rep->error) {
    case GRAMMAR_OK:
        return;
    case GRAMMAR_ERR_UNSUPPORTED:
        msg = (MsgBuf){ 0 };
        msgbuf_append(&msg, slice_from_cstr("tree-sitter support not built"));
        break;
    case GRAMMAR_ERR_ALREADY_LOADED:
        msgbuf_append(&msg, slice_from_cstr("grammar already loaded"));
        break;
    case GRAMMAR_ERR_NOT_LOADED:
        msgbuf_append(&msg, slice_from_cstr("no grammar loaded for this language"));
        break;
    case GRAMMAR_ERR_MISSING_FILE:
        msgbuf_append(&msg, slice_from_cstr("no such file "));
        msgbuf_append(&msg, path);
        break;
    case GRAMMAR_ERR_LOADER:
        msgbuf_append(&msg, slice_from_parts(rep->loader.text, rep->loader.len));
        break;
    case GRAMMAR_ERR_SYMBOL:
        msgbuf_append(&msg, slice_from_cstr("missing symbol tree_sitter_"));
        for (uint64_t i = 0; i < lang.len; i += 1U) {
            uint8_t ch = lang.ptr[i] == '-' ? (uint8_t)'_' : lang.ptr[i];
            msgbuf_append(&msg, slice_from_parts(&ch, 1));
        }
        break;
    case GRAMMAR_ERR_ABI:
        msgbuf_append(&msg, slice_from_cstr("ABI version "));
        msgbuf_append_u64(&msg, rep->abi);
        msgbuf_append(&msg, slice_from_cstr(" outside supported "));
        msgbuf_append_u64(&msg, rep->abi_min);
        msgbuf_append(&msg, slice_from_cstr(".."));
        msgbuf_append_u64(&msg, rep->abi_max);
        break;
    case GRAMMAR_ERR_QUERY:
        msgbuf_append(&msg, query_kind_name(rep->query_kind));
        msgbuf_append(&msg, slice_from_cstr(" at offset "));
        msgbuf_append_u64(&msg, rep->query_offset);
        msgbuf_append(&msg, slice_from_cstr(" (line "));
        msgbuf_append_u64(&msg, rep->query_line);
        msgbuf_append(&msg, slice_from_cstr(", column "));
        msgbuf_append_u64(&msg, rep->query_column);
        msgbuf_append(&msg, slice_from_cstr(")"));
        break;
    case GRAMMAR_ERR_UNREADABLE:
        msgbuf_append(&msg, slice_from_cstr("cannot read "));
        msgbuf_append(&msg, path);
        break;
    }
    msgbuf_publish(ws, &msg);
}

static void report_ignored(Workspace* ws, ByteSlice lang, const GrammarReport* rep) {
    if (rep->ignored_patterns == 0) {
        return;
    }
    MsgBuf msg = { 0 };
    start_message(&msg, "highlights", lang);
    msgbuf_append_u64(&msg, rep->ignored_patterns);
    msgbuf_append(&msg, slice_from_cstr(" pattern(s) ignored: unsupported #"));
    msgbuf_append(&msg, slice_from_parts(rep->ignored_name, rep->ignored_name_len));
    msgbuf_publish(ws, &msg);
}

static ExecStatus find_lang(Workspace* ws, ByteSlice name, GrammarId* out) {
    *out = grammar_find(&ws->grammars, name);
    if (grammar_id_is_null(*out)) {
        fail(ws, "unknown language: declare it with 'language' first");
        return STATUS_ERR_INVALID;
    }
    return STATUS_OK;
}

static ExecStatus expand_path(Workspace* ws, ByteSlice path, HeapBuf* out) {
    if (path.len == 0) {
        fail(ws, "empty path");
        return STATUS_ERR_INVALID;
    }
    ExecStatus st = fs_expand_home(path, out);
    if (st == STATUS_ERR_NOT_FOUND) {
        fail(ws, "cannot expand ~: HOME is not set");
        return STATUS_ERR_INVALID;
    }
    return st;
}

static ExecStatus compile_file(
    Workspace* ws,
    Arena* scratch,
    GrammarId id,
    ByteSlice path,
    bool quiet_if_missing,
    bool report_warnings
) {
    ByteSlice lang_name = grammar_name(&ws->grammars, id);
    HeapBuf data = { 0 };
    heap_buf_init(&data);
    ExecStatus st = fs_read_file(scratch, path, &data);
    if (st != STATUS_OK) {
        heap_buf_destroy(&data);
        if (st == STATUS_ERR_OOM) {
            return st;
        }
        if (st == STATUS_ERR_NOT_FOUND && quiet_if_missing) {
            return STATUS_OK;
        }
        GrammarReport rep = { .error = st == STATUS_ERR_NOT_FOUND ? GRAMMAR_ERR_MISSING_FILE
                                                                  : GRAMMAR_ERR_UNREADABLE };
        report_failure(ws, "highlights", lang_name, path, &rep);
        return STATUS_ERR_INVALID;
    }
    GrammarReport rep = { 0 };
    st = grammar_load_highlights(&ws->grammars, id, slice_from_parts(data.data, data.len), &rep);
    heap_buf_destroy(&data);
    if (st == STATUS_ERR_INVALID) {
        report_failure(ws, "highlights", lang_name, path, &rep);
        return STATUS_ERR_INVALID;
    }
    if (st == STATUS_OK && report_warnings) {
        report_ignored(ws, lang_name, &rep);
    }
    return st;
}

static ExecStatus load_default_highlights(
    Workspace* ws,
    Arena* scratch,
    GrammarId id,
    bool report_warnings
) {
    HeapBuf path = { 0 };
    heap_buf_init(&path);
    ExecStatus st = fs_config_dir(&path);
    if (st == STATUS_ERR_NOT_FOUND) {
        heap_buf_destroy(&path);
        return STATUS_OK;
    }
    if (st == STATUS_OK) {
        ByteSlice middle = slice_from_cstr("queries/");
        ByteSlice tail = slice_from_cstr("/highlights.scm");
        ByteSlice name = grammar_name(&ws->grammars, id);
        st = heap_buf_append(&path, middle.ptr, middle.len);
        if (st == STATUS_OK) {
            st = heap_buf_append(&path, name.ptr, name.len);
        }
        if (st == STATUS_OK) {
            st = heap_buf_append(&path, tail.ptr, tail.len);
        }
    }
    if (st == STATUS_OK) {
        st = compile_file(
            ws, scratch, id, slice_from_parts(path.data, path.len), true, report_warnings
        );
    }
    heap_buf_destroy(&path);
    return st;
}

static ExecStatus load_highlights_for(
    Workspace* ws,
    Arena* scratch,
    GrammarId id,
    ByteSlice default_hl_path,
    bool use_config_default,
    bool report_warnings
) {
    const GrammarLang* lang = grammar_lang(&ws->grammars, id);
    if (lang->highlights_path.len > 0) {
        ByteSlice explicit_path =
            slice_from_parts(lang->highlights_path.data, lang->highlights_path.len);
        return compile_file(ws, scratch, id, explicit_path, false, report_warnings);
    }
    if (use_config_default) {
        return load_default_highlights(ws, scratch, id, report_warnings);
    }
    if (default_hl_path.len > 0) {
        return compile_file(ws, scratch, id, default_hl_path, true, report_warnings);
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus gcmd_grammar(
    Workspace* ws,
    Arena* scratch,
    const ByteSlice* args,
    uint32_t argc
) {
    assert(ws != nullptr);
    if (argc != 2U) {
        fail(ws, "usage: grammar <lang> <path-to-.so>");
        return STATUS_ERR_INVALID;
    }
    if (!grammar_supported()) {
        fail(ws, "tree-sitter support not built");
        return STATUS_ERR_INVALID;
    }
    GrammarId id = GRAMMAR_NULL;
    ExecStatus st = find_lang(ws, args[0], &id);
    if (st != STATUS_OK) {
        return st;
    }
    HeapBuf path = { 0 };
    heap_buf_init(&path);
    st = expand_path(ws, args[1], &path);
    if (st == STATUS_OK && path.len > 0 && path.data[0] != '/' && path.data[0] != '.') {
        static const uint8_t DOT_SLASH[] = { '.', '/' };
        HeapBuf rel = { 0 };
        heap_buf_init(&rel);
        st = heap_buf_append(&rel, DOT_SLASH, sizeof(DOT_SLASH));
        if (st == STATUS_OK) {
            st = heap_buf_append(&rel, path.data, path.len);
        }
        heap_buf_destroy(&path);
        path = rel;
    }
    GrammarReport rep = { 0 };
    ByteSlice full = slice_from_parts(path.data, path.len);
    if (st == STATUS_OK) {
        st = grammar_load_library(&ws->grammars, id, scratch, full, &rep);
        if (st == STATUS_ERR_INVALID) {
            report_failure(ws, "grammar", args[0], full, &rep);
        }
    }
    heap_buf_destroy(&path);
    if (st != STATUS_OK) {
        return st;
    }
    st = load_highlights_for(ws, scratch, id, slice_empty(), true, true);
    if (st != STATUS_OK && st != STATUS_ERR_INVALID) {
        return st;
    }
    ExecStatus detect_st = ws_redetect_syntax(ws);
    return detect_st != STATUS_OK ? detect_st : st;
}

[[nodiscard]] ExecStatus gcmd_highlights(
    Workspace* ws,
    Arena* scratch,
    const ByteSlice* args,
    uint32_t argc
) {
    assert(ws != nullptr);
    if (argc != 2U) {
        fail(ws, "usage: highlights <lang> <path>");
        return STATUS_ERR_INVALID;
    }
    if (!grammar_supported()) {
        fail(ws, "tree-sitter support not built");
        return STATUS_ERR_INVALID;
    }
    GrammarId id = GRAMMAR_NULL;
    ExecStatus st = find_lang(ws, args[0], &id);
    if (st != STATUS_OK) {
        return st;
    }
    HeapBuf path = { 0 };
    heap_buf_init(&path);
    st = expand_path(ws, args[1], &path);
    if (st == STATUS_OK) {
        GrammarLang* lang = grammar_lang_mut(&ws->grammars, id);
        lang->highlights_path.len = 0;
        st = heap_buf_append(&lang->highlights_path, path.data, path.len);
    }
    if (st == STATUS_OK && grammar_lang(&ws->grammars, id)->loaded) {
        st = compile_file(ws, scratch, id, slice_from_parts(path.data, path.len), false, true);
    }
    heap_buf_destroy(&path);
    return st;
}

[[nodiscard]] ExecStatus gcmd_apply_spec_rules(
    Workspace* ws,
    GrammarId id,
    const GrammarSpec* spec
) {
    assert(ws != nullptr);
    assert(spec != nullptr);
    ByteSlice items[LANGUAGE_ITEMS_MAX];
    if (spec->ext_count > 0 && !grammar_has_rules(&ws->grammars, id, GRAMMAR_RULE_EXT)) {
        uint32_t n = min_u32(spec->ext_count, LANGUAGE_ITEMS_MAX);
        for (uint32_t i = 0; i < n; i += 1U) {
            items[i] = slice_from_cstr(spec->exts[i]);
        }
        ExecStatus st = grammar_set_rules(&ws->grammars, id, GRAMMAR_RULE_EXT, items, n);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (spec->shebang_count > 0 && !grammar_has_rules(&ws->grammars, id, GRAMMAR_RULE_SHEBANG)) {
        uint32_t n = min_u32(spec->shebang_count, LANGUAGE_ITEMS_MAX);
        for (uint32_t i = 0; i < n; i += 1U) {
            items[i] = slice_from_cstr(spec->shebangs[i]);
        }
        return grammar_set_rules(&ws->grammars, id, GRAMMAR_RULE_SHEBANG, items, n);
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus gcmd_load_installed(
    Workspace* ws,
    Arena* scratch,
    GrammarId id,
    ByteSlice so_path,
    ByteSlice default_hl_path,
    bool report_warnings
) {
    assert(ws != nullptr);
    assert(scratch != nullptr);
    GrammarReport rep = { 0 };
    ExecStatus st = grammar_load_library(&ws->grammars, id, scratch, so_path, &rep);
    if (st == STATUS_ERR_INVALID) {
        report_failure(ws, "grammar", grammar_name(&ws->grammars, id), so_path, &rep);
    }
    if (st != STATUS_OK) {
        return st;
    }
    return load_highlights_for(ws, scratch, id, default_hl_path, false, report_warnings);
}
