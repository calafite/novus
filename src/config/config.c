/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-27
 */

#include "config/config.h"

#include "buffer/buffer.h"
#include "config/langconf.h"
#include "config/toml_doc.h"
#include "buffer/undo.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/ex.h"
#include "editor/filter.h"
#include "editor/grammar_cmd.h"
#include "editor/keymap.h"
#include "editor/msgbuf.h"
#include "editor/picker.h"
#include "ui/theme.h"
#include "editor/workspace.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "term/layout.h"

#include <assert.h>
#include <stdint.h>

typedef struct {
    Workspace* ws;
    Arena* scratch;
    const TomlDoc* doc;
    ByteSlice file;
} Load;

/* one entry of a table being validated; prefix is its key path as reported. */
typedef struct {
    Load* load;
    MsgBuf prefix;
    bool bad;
} Scope;

typedef struct {
    ByteSlice name;
    uint32_t line;
    uint32_t col;
    bool has_ext;
    bool has_files;
    bool has_shebangs;
    bool has_roots;
    bool has_servers;
    bool has_grammar;
    bool has_highlights;
    bool has_comment;
    bool has_indent;
    bool has_pairs;
    bool has_formatter;
    bool has_format_on_save;
    bool has_prefer;
    bool format_on_save;
    bool prefer_formatter;
    uint32_t n_ext;
    uint32_t n_files;
    uint32_t n_shebangs;
    uint32_t n_roots;
    uint32_t n_servers;
    uint32_t n_args;
    ByteSlice ext[LANGCONF_LIST_MAX];
    ByteSlice files[LANGCONF_LIST_MAX];
    ByteSlice shebangs[LANGCONF_LIST_MAX];
    ByteSlice roots[LANGCONF_LIST_MAX];
    ByteSlice servers[LANGCONF_LIST_MAX];
    ByteSlice args[LANGCONF_LIST_MAX];
    ByteSlice grammar;
    ByteSlice highlights;
    ByteSlice comment;
    ByteSlice formatter;
    LangIndent indent;
    LangPairs pairs;
} Pending;

static ByteSlice cstr(const char* text) {
    return slice_from_cstr(text);
}

/*
 * records a problem at line and col under the scope's key path. an error marks the scope bad
 * so its entry is skipped; a warning is only noted and leaves the entry usable.
 */
[[nodiscard]] static ExecStatus report_as(
    Scope* sc,
    ConfigSeverity severity,
    uint32_t line,
    uint32_t col,
    ByteSlice key,
    ByteSlice message
) {
    sc->bad = sc->bad || severity == CONFIG_SEVERITY_ERROR;
    MsgBuf path = sc->prefix;
    if (key.len > 0) {
        msgbuf_append(&path, cstr("."));
        msgbuf_append(&path, key);
    }
    return langconf_add_issue(
        &sc->load->ws->langconf, severity, sc->load->file, line, col,
        slice_from_parts(path.data, path.len), message
    );
}

/* records an error, which marks the scope bad so its entry is skipped. see the general form. */
[[nodiscard]] static ExecStatus report(
    Scope* sc,
    uint32_t line,
    uint32_t col,
    ByteSlice key,
    ByteSlice message
) {
    return report_as(sc, CONFIG_SEVERITY_ERROR, line, col, key, message);
}

static void scope_open(Scope* sc, Load* load, const char* kind, ByteSlice name, uint32_t ordinal) {
    *sc = (Scope){ .load = load };
    msgbuf_append(&sc->prefix, cstr(kind));
    if (name.len > 0) {
        msgbuf_append(&sc->prefix, cstr("."));
        msgbuf_append(&sc->prefix, name);
    } else if (ordinal > 0) {
        msgbuf_append(&sc->prefix, cstr("["));
        msgbuf_append_u64(&sc->prefix, ordinal);
        msgbuf_append(&sc->prefix, cstr("]"));
    }
}

static ExecStatus append_quoted(HeapBuf* out, ByteSlice text) {
    ExecStatus st = heap_buf_append(out, "'", 1);
    for (uint64_t i = 0; st == STATUS_OK && i < text.len; i += 1U) {
        if (text.ptr[i] == '\'') {
            st = heap_buf_append(out, "'\\''", 4);
        } else {
            st = heap_buf_append(out, &text.ptr[i], 1);
        }
    }
    return st == STATUS_OK ? heap_buf_append(out, "'", 1) : st;
}

static ExecStatus build_command(
    HeapBuf* out,
    ByteSlice command,
    const ByteSlice* args,
    uint32_t count
) {
    out->len = 0;
    ExecStatus st = append_quoted(out, command);
    for (uint32_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        st = heap_buf_append(out, " ", 1);
        st = st == STATUS_OK ? append_quoted(out, args[i]) : st;
    }
    return st;
}

static const TomlNode* node_of(const Load* load, uint32_t index) {
    return toml_node(load->doc, index);
}

static ByteSlice key_of(const Load* load, const TomlNode* node) {
    return toml_key(load->doc, node);
}

/*
 * the keys a table accepts. this is the one list behind both the readers and the suggestion
 * of a fix for a misspelled key, so the two cannot drift apart: a reader may only ask about
 * keys listed here.
 */
typedef struct {
    const char* const* names;
    uint32_t count;
} KeySet;

static const char* const LANGUAGE_KEYS[] = {
    "name",           "extensions",       "filenames",        "shebangs",
    "roots",          "comment",          "indent",           "auto_pairs",
    "grammar",        "highlights",       "language_servers", "formatter",
    "format_on_save", "prefer_formatter",
};
static const char* const INDENT_KEYS[] = { "tab_width", "unit" };
static const char* const FORMATTER_KEYS[] = { "command", "args" };
static const char* const SERVER_KEYS[] = { "command", "args", "config" };
static const char* const TOP_KEYS[] = { "language", "language_server" };

constexpr uint32_t LANGUAGE_KEY_COUNT = 14;
constexpr uint32_t INDENT_KEY_COUNT = 2;
constexpr uint32_t FORMATTER_KEY_COUNT = 2;
constexpr uint32_t SERVER_KEY_COUNT = 3;
constexpr uint32_t TOP_KEY_COUNT = 2;

static_assert(sizeof(LANGUAGE_KEYS) / sizeof(LANGUAGE_KEYS[0]) == LANGUAGE_KEY_COUNT);
static_assert(sizeof(INDENT_KEYS) / sizeof(INDENT_KEYS[0]) == INDENT_KEY_COUNT);
static_assert(sizeof(FORMATTER_KEYS) / sizeof(FORMATTER_KEYS[0]) == FORMATTER_KEY_COUNT);
static_assert(sizeof(SERVER_KEYS) / sizeof(SERVER_KEYS[0]) == SERVER_KEY_COUNT);
static_assert(sizeof(TOP_KEYS) / sizeof(TOP_KEYS[0]) == TOP_KEY_COUNT);

static const KeySet KEYS_LANGUAGE = { LANGUAGE_KEYS, LANGUAGE_KEY_COUNT };
static const KeySet KEYS_INDENT = { INDENT_KEYS, INDENT_KEY_COUNT };
static const KeySet KEYS_FORMATTER = { FORMATTER_KEYS, FORMATTER_KEY_COUNT };
static const KeySet KEYS_SERVER = { SERVER_KEYS, SERVER_KEY_COUNT };
static const KeySet KEYS_TOP = { TOP_KEYS, TOP_KEY_COUNT };

/* tells whether a name is one of the keys of a table. */
static bool key_listed(const KeySet* keys, const char* name) {
    for (uint32_t i = 0; i < keys->count; i += 1U) {
        if (slice_eq(cstr(keys->names[i]), cstr(name))) {
            return true;
        }
    }
    return false;
}

/*
 * tells whether a node has the given key. the key must be one the table accepts; asking about
 * any other name is a bug in the reader and trips the check, which keeps the accepted keys and
 * the suggestions in step.
 */
static bool is(const Load* load, const TomlNode* node, const KeySet* keys, const char* key) {
    bool listed = key_listed(keys, key);
    assert(listed);
    return listed && slice_eq(key_of(load, node), cstr(key));
}

static ExecStatus expect(Scope* sc, const TomlNode* node, const char* what) {
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, cstr("expected "));
    msgbuf_append(&msg, cstr(what));
    return report(
        sc, node->line, node->col, key_of(sc->load, node), slice_from_parts(msg.data, msg.len)
    );
}

static ExecStatus read_string(
    Scope* sc,
    const TomlNode* node,
    ByteSlice* out,
    uint64_t max_len,
    bool allow_empty
) {
    if (node->kind != TOML_NODE_STRING) {
        return expect(sc, node, "a string");
    }
    ByteSlice text = toml_text(sc->load->doc, node);
    if ((text.len == 0 && !allow_empty) || text.len > max_len) {
        return report(
            sc, node->line, node->col, key_of(sc->load, node), cstr("string is empty or too long")
        );
    }
    *out = text;
    return STATUS_OK;
}

static ExecStatus read_bool(Scope* sc, const TomlNode* node, bool* out) {
    if (node->kind != TOML_NODE_BOOL) {
        return expect(sc, node, "a boolean");
    }
    *out = node->bool_val;
    return STATUS_OK;
}

static ExecStatus read_list(
    Scope* sc,
    const TomlNode* node,
    ByteSlice* items,
    uint32_t* count,
    uint64_t max_len,
    bool strip_dot
) {
    if (node->kind != TOML_NODE_ARRAY) {
        return expect(sc, node, "an array of strings");
    }
    if (node->count > LANGCONF_LIST_MAX) {
        return report(sc, node->line, node->col, key_of(sc->load, node), cstr("too many items"));
    }
    uint32_t n = 0;
    ExecStatus st = STATUS_OK;
    for (uint32_t at = node->first_child; st == STATUS_OK && at != TOML_NODE_NONE;
         at = node_of(sc->load, at)->next) {
        const TomlNode* item = node_of(sc->load, at);
        if (item->kind != TOML_NODE_STRING) {
            return expect(sc, node, "an array of strings");
        }
        ByteSlice text = toml_text(sc->load->doc, item);
        if (strip_dot && text.len > 0 && text.ptr[0] == '.') {
            text = slice_drop(text, 1);
        }
        if (text.len == 0 || text.len > max_len) {
            return report(
                sc, item->line, item->col, key_of(sc->load, node), cstr("empty or too long item")
            );
        }
        items[n] = text;
        n += 1U;
    }
    *count = n;
    return st;
}

/*
 * reports a key the table does not accept. when a known key is a few edits away the message
 * says so, so a typo is fixed without reading the docs.
 */
static ExecStatus unknown_key(Scope* sc, const TomlNode* node, const KeySet* keys) {
    ByteSlice known[LANGCONF_SUGGEST_CANDIDATES_MAX];
    uint32_t n = keys->count < LANGCONF_SUGGEST_CANDIDATES_MAX ? keys->count
                                                               : LANGCONF_SUGGEST_CANDIDATES_MAX;
    for (uint32_t i = 0; i < n; i += 1U) {
        known[i] = cstr(keys->names[i]);
    }
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, cstr("unknown key"));
    ByteSlice hint = slice_empty();
    if (langconf_suggest(key_of(sc->load, node), known, n, &hint)) {
        msgbuf_append(&msg, cstr("; did you mean "));
        msgbuf_append(&msg, hint);
        msgbuf_append(&msg, cstr("?"));
    }
    return report(
        sc, node->line, node->col, key_of(sc->load, node), slice_from_parts(msg.data, msg.len)
    );
}

static ExecStatus read_indent(Scope* sc, const TomlNode* node, Pending* out) {
    if (node->kind != TOML_NODE_TABLE) {
        return expect(sc, node, "a table");
    }
    uint32_t tab_width = 4;
    ByteSlice unit = cstr("    ");
    ExecStatus st = STATUS_OK;
    for (uint32_t at = node->first_child; st == STATUS_OK && at != TOML_NODE_NONE;
         at = node_of(sc->load, at)->next) {
        const TomlNode* item = node_of(sc->load, at);
        MsgBuf saved = sc->prefix;
        msgbuf_append(&sc->prefix, cstr(".indent"));
        if (is(sc->load, item, &KEYS_INDENT, "tab_width")) {
            bool in_range = item->kind == TOML_NODE_INT && item->int_val >= LANGCONF_TAB_WIDTH_MIN
                            && item->int_val <= LANGCONF_TAB_WIDTH_MAX;
            if (!in_range) {
                st = report(
                    sc, item->line, item->col, cstr("tab_width"),
                    cstr("expected an integer from 1 to 32")
                );
            } else {
                tab_width = (uint32_t)item->int_val;
            }
        } else if (is(sc->load, item, &KEYS_INDENT, "unit")) {
            st = read_string(sc, item, &unit, LANGCONF_UNIT_MAX, false);
        } else {
            st = unknown_key(sc, item, &KEYS_INDENT);
        }
        sc->prefix = saved;
    }
    if (st == STATUS_OK && !sc->bad && !langconf_indent_make(&out->indent, tab_width, unit)) {
        st = report(
            sc, node->line, node->col, cstr("indent.unit"),
            cstr("expected up to 8 spaces or one tab")
        );
    }
    return st;
}

static ExecStatus read_pairs(Scope* sc, const TomlNode* node, Pending* out) {
    if (node->kind != TOML_NODE_TABLE) {
        return expect(sc, node, "a table of opener = closer strings");
    }
    out->pairs = (LangPairs){ .set = true };
    ExecStatus st = STATUS_OK;
    for (uint32_t at = node->first_child; st == STATUS_OK && at != TOML_NODE_NONE;
         at = node_of(sc->load, at)->next) {
        const TomlNode* item = node_of(sc->load, at);
        ByteSlice open = key_of(sc->load, item);
        ByteSlice close =
            item->kind == TOML_NODE_STRING ? toml_text(sc->load->doc, item) : slice_empty();
        bool single = open.len == 1U && close.len == 1U;
        if (item->kind != TOML_NODE_STRING) {
            st = expect(sc, item, "a one-character string");
        } else if (!single || !langconf_pairs_add(&out->pairs, open.ptr[0], close.ptr[0])) {
            st = report(
                sc, item->line, item->col, open,
                cstr("expected distinct ASCII graphic characters, at most 16 pairs")
            );
        }
    }
    return st;
}

static ExecStatus read_formatter(Scope* sc, const TomlNode* node, Pending* out) {
    if (node->kind != TOML_NODE_TABLE) {
        return expect(sc, node, "a table");
    }
    ExecStatus st = STATUS_OK;
    bool have_command = false;
    for (uint32_t at = node->first_child; st == STATUS_OK && at != TOML_NODE_NONE;
         at = node_of(sc->load, at)->next) {
        const TomlNode* item = node_of(sc->load, at);
        MsgBuf saved = sc->prefix;
        msgbuf_append(&sc->prefix, cstr(".formatter"));
        if (is(sc->load, item, &KEYS_FORMATTER, "command")) {
            st = read_string(sc, item, &out->formatter, LANGCONF_COMMAND_MAX, false);
            have_command = !sc->bad;
        } else if (is(sc->load, item, &KEYS_FORMATTER, "args")) {
            st = read_list(sc, item, out->args, &out->n_args, LANGCONF_COMMAND_MAX, false);
        } else {
            st = unknown_key(sc, item, &KEYS_FORMATTER);
        }
        sc->prefix = saved;
    }
    if (st == STATUS_OK && !have_command && !sc->bad) {
        st = report(sc, node->line, node->col, cstr("formatter"), cstr("missing command"));
    }
    return st;
}

static ExecStatus read_language(
    Load* load,
    uint32_t index,
    uint32_t ordinal,
    Pending* out,
    bool* ok
) {
    const TomlNode* table = node_of(load, index);
    *out = (Pending){ .line = table->line, .col = table->col };
    uint32_t name_idx = toml_find(load->doc, index, cstr("name"));
    ByteSlice shown = slice_empty();
    if (name_idx != TOML_NODE_NONE) {
        const TomlNode* name_node = node_of(load, name_idx);
        ByteSlice text =
            name_node->kind == TOML_NODE_STRING ? toml_text(load->doc, name_node) : slice_empty();
        shown = grammar_name_valid(text) ? text : slice_empty();
    }
    Scope sc = { 0 };
    scope_open(&sc, load, "language", shown, ordinal);
    ExecStatus st = STATUS_OK;
    if (table->kind != TOML_NODE_TABLE) {
        st = report(&sc, table->line, table->col, slice_empty(), cstr("expected a table"));
    } else if (shown.len == 0) {
        st = report(
            &sc, table->line, table->col, cstr("name"),
            cstr("missing or invalid name (1-32 letters, digits, '-' or '_')")
        );
    }
    out->name = shown;
    for (uint32_t at = table->first_child; st == STATUS_OK && at != TOML_NODE_NONE;
         at = node_of(load, at)->next) {
        const TomlNode* item = node_of(load, at);
        if (is(load, item, &KEYS_LANGUAGE, "name")) {
            continue;
        }
        if (is(load, item, &KEYS_LANGUAGE, "extensions")) {
            st = read_list(&sc, item, out->ext, &out->n_ext, GRAMMAR_RULE_MAX, true);
            out->has_ext = true;
        } else if (is(load, item, &KEYS_LANGUAGE, "filenames")) {
            st = read_list(&sc, item, out->files, &out->n_files, GRAMMAR_RULE_MAX, false);
            out->has_files = true;
        } else if (is(load, item, &KEYS_LANGUAGE, "shebangs")) {
            st = read_list(&sc, item, out->shebangs, &out->n_shebangs, GRAMMAR_RULE_MAX, false);
            out->has_shebangs = true;
        } else if (is(load, item, &KEYS_LANGUAGE, "roots")) {
            st = read_list(&sc, item, out->roots, &out->n_roots, LSP_MARKER_MAX, false);
            out->has_roots = true;
            if (st == STATUS_OK && out->n_roots > LSP_MARKERS_MAX) {
                st = report(&sc, item->line, item->col, cstr("roots"), cstr("at most 8 markers"));
            }
        } else if (is(load, item, &KEYS_LANGUAGE, "comment")) {
            st = read_string(&sc, item, &out->comment, LANGCONF_COMMENT_MAX, true);
            out->has_comment = true;
        } else if (is(load, item, &KEYS_LANGUAGE, "indent")) {
            st = read_indent(&sc, item, out);
            out->has_indent = true;
        } else if (is(load, item, &KEYS_LANGUAGE, "auto_pairs")) {
            st = read_pairs(&sc, item, out);
            out->has_pairs = true;
        } else if (is(load, item, &KEYS_LANGUAGE, "grammar")) {
            st = read_string(&sc, item, &out->grammar, LANGCONF_COMMAND_MAX, false);
            out->has_grammar = true;
        } else if (is(load, item, &KEYS_LANGUAGE, "highlights")) {
            st = read_string(&sc, item, &out->highlights, LANGCONF_COMMAND_MAX, false);
            out->has_highlights = true;
        } else if (is(load, item, &KEYS_LANGUAGE, "language_servers")) {
            st = read_list(&sc, item, out->servers, &out->n_servers, LANGCONF_NAME_MAX, false);
            out->has_servers = true;
        } else if (is(load, item, &KEYS_LANGUAGE, "formatter")) {
            st = read_formatter(&sc, item, out);
            out->has_formatter = true;
        } else if (is(load, item, &KEYS_LANGUAGE, "format_on_save")) {
            st = read_bool(&sc, item, &out->format_on_save);
            out->has_format_on_save = true;
        } else if (is(load, item, &KEYS_LANGUAGE, "prefer_formatter")) {
            st = read_bool(&sc, item, &out->prefer_formatter);
            out->has_prefer = true;
        } else {
            st = unknown_key(&sc, item, &KEYS_LANGUAGE);
        }
    }
    for (uint32_t i = 0; st == STATUS_OK && i < out->n_servers; i += 1U) {
        if (langconf_server_find(&load->ws->langconf, out->servers[i]) == nullptr) {
            MsgBuf msg = { 0 };
            msgbuf_append(&msg, cstr("unknown language server "));
            msgbuf_append(&msg, out->servers[i]);
            st = report(
                &sc, out->line, out->col, cstr("language_servers"),
                slice_from_parts(msg.data, msg.len)
            );
        }
    }
    *ok = !sc.bad;
    return st;
}

static ExecStatus read_server(Load* load, const TomlNode* node, Scope* sc, LangServerDef* def) {
    ExecStatus st = STATUS_OK;
    ByteSlice command = slice_empty();
    ByteSlice args[LANGCONF_LIST_MAX];
    uint32_t n_args = 0;
    uint32_t config_node = TOML_NODE_NONE;
    for (uint32_t at = node->first_child; st == STATUS_OK && at != TOML_NODE_NONE;
         at = node_of(load, at)->next) {
        const TomlNode* item = node_of(load, at);
        if (is(load, item, &KEYS_SERVER, "command")) {
            st = read_string(sc, item, &command, LANGCONF_COMMAND_MAX, false);
        } else if (is(load, item, &KEYS_SERVER, "args")) {
            st = read_list(sc, item, args, &n_args, LANGCONF_COMMAND_MAX, false);
        } else if (is(load, item, &KEYS_SERVER, "config")) {
            if (item->kind == TOML_NODE_TABLE) {
                config_node = at;
            } else {
                st = expect(sc, item, "a table");
            }
        } else {
            st = unknown_key(sc, item, &KEYS_SERVER);
        }
    }
    if (st == STATUS_OK && !sc->bad && command.len == 0) {
        st = report(sc, node->line, node->col, cstr("command"), cstr("missing command"));
    }
    if (st != STATUS_OK || sc->bad) {
        return st;
    }
    st = build_command(&def->command, command, args, n_args);
    if (st == STATUS_OK && config_node != TOML_NODE_NONE) {
        st = toml_to_json(load->doc, config_node, &def->config_json);
        if (st == STATUS_ERR_OVERFLOW) {
            st = report(sc, node->line, node->col, cstr("config"), cstr("nested too deeply"));
        }
    }
    return st;
}

static ExecStatus load_servers(Load* load, uint32_t index) {
    const TomlNode* table = node_of(load, index);
    Scope top = { 0 };
    scope_open(&top, load, "language_server", slice_empty(), 0);
    if (table->kind != TOML_NODE_TABLE) {
        return report(
            &top, table->line, table->col, slice_empty(), cstr("expected a table of servers")
        );
    }
    ExecStatus st = STATUS_OK;
    for (uint32_t at = table->first_child; st == STATUS_OK && at != TOML_NODE_NONE;
         at = node_of(load, at)->next) {
        const TomlNode* node = node_of(load, at);
        ByteSlice name = key_of(load, node);
        Scope sc = { 0 };
        scope_open(&sc, load, "language_server", name, 0);
        if (!grammar_name_valid(name)) {
            st = report(&sc, node->line, node->col, slice_empty(), cstr("invalid server name"));
            continue;
        }
        if (node->kind != TOML_NODE_TABLE) {
            st = report(&sc, node->line, node->col, slice_empty(), cstr("expected a table"));
            continue;
        }
        LangServerDef def = { .name_len = u8_from_u64(name.len) };
        core_memcpy(def.name, name.ptr, name.len);
        heap_buf_init(&def.command);
        heap_buf_init(&def.config_json);
        st = read_server(load, node, &sc, &def);
        if (st == STATUS_OK && !sc.bad) {
            st = langconf_server_put(&load->ws->langconf, &def);
            if (st == STATUS_ERR_OVERFLOW) {
                st = report(
                    &sc, node->line, node->col, slice_empty(), cstr("too many language servers")
                );
            }
        }
        heap_buf_destroy(&def.command);
        heap_buf_destroy(&def.config_json);
    }
    return st;
}

/*
 * reports the message the workspace just set as an error on one key, so a failure inside a
 * shared helper is attributed to the key that caused it.
 */
[[nodiscard]] static ExecStatus report_ws_message(Scope* sc, const Pending* p, const char* key) {
    const Workspace* ws = sc->load->ws;
    return report(sc, p->line, p->col, cstr(key), slice_from_parts(ws->message, ws->message_len));
}

static ExecStatus apply_rules(Scope* sc, const Pending* p, GrammarId lang) {
    Workspace* ws = sc->load->ws;
    ExecStatus st = STATUS_OK;
    if (p->has_ext) {
        st = grammar_set_rules(ws->grammars, lang, GRAMMAR_RULE_EXT, p->ext, p->n_ext);
    }
    if (st == STATUS_OK && p->has_files) {
        st = grammar_set_rules(ws->grammars, lang, GRAMMAR_RULE_NAME, p->files, p->n_files);
    }
    if (st == STATUS_OK && p->has_shebangs) {
        st =
            grammar_set_rules(ws->grammars, lang, GRAMMAR_RULE_SHEBANG, p->shebangs, p->n_shebangs);
    }
    if (st == STATUS_ERR_OVERFLOW) {
        return report(sc, p->line, p->col, slice_empty(), cstr("too many detection rules"));
    }
    return st;
}

static ExecStatus apply_servers(Scope* sc, const Pending* p) {
    Workspace* ws = sc->load->ws;
    if (p->has_roots && p->n_roots > 0 && lsp_supported()) {
        ExecStatus st = lsp_set_root_markers(&ws->lsp, p->name, p->roots, p->n_roots);
        if (st != STATUS_OK && st != STATUS_ERR_OOM) {
            return report_ws_message(sc, p, "roots");
        }
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (!p->has_servers || p->n_servers == 0) {
        return STATUS_OK;
    }
    if (!lsp_supported()) {
        return report(sc, p->line, p->col, cstr("language_servers"), cstr("lsp support not built"));
    }
    const LangServerDef* def = langconf_server_find(&ws->langconf, p->servers[0]);
    assert(def != nullptr);
    ExecStatus st =
        lsp_set_server(&ws->lsp, p->name, slice_from_parts(def->command.data, def->command.len));
    if (st == STATUS_OK) {
        st = lsp_set_settings(
            &ws->lsp, p->name, slice_from_parts(def->config_json.data, def->config_json.len)
        );
    }
    if (st != STATUS_OK && st != STATUS_ERR_OOM) {
        return report_ws_message(sc, p, "language_servers");
    }
    if (st == STATUS_OK && p->n_servers > 1U) {
        st = report_as(
            sc, CONFIG_SEVERITY_WARNING, p->line, p->col, cstr("language_servers"),
            cstr("only the first language server is used")
        );
    }
    return st;
}

static ExecStatus apply_grammar(Scope* sc, const Pending* p) {
    Workspace* ws = sc->load->ws;
    ExecStatus st = STATUS_OK;
    if (p->has_highlights) {
        ByteSlice args[2] = { p->name, p->highlights };
        st = gcmd_highlights(ws, sc->load->scratch, args, 2);
        if (st != STATUS_OK && st != STATUS_ERR_OOM) {
            st = report_ws_message(sc, p, "highlights");
        }
    }
    GrammarId id = grammar_find(ws->grammars, p->name);
    if (st == STATUS_OK && p->has_grammar && !grammar_lang_is_loaded(ws->grammars, id)) {
        ByteSlice args[2] = { p->name, p->grammar };
        st = gcmd_grammar(ws, sc->load->scratch, args, 2);
        if (st != STATUS_OK && st != STATUS_ERR_OOM) {
            st = report_ws_message(sc, p, "grammar");
        }
    }
    return st;
}

static ExecStatus apply_entry(Scope* sc, const Pending* p) {
    Workspace* ws = sc->load->ws;
    GrammarId lang = GRAMMAR_NULL;
    ExecStatus st = grammar_declare(ws->grammars, p->name, &lang);
    if (st == STATUS_ERR_OVERFLOW) {
        return report(sc, p->line, p->col, slice_empty(), cstr("too many languages"));
    }
    if (st == STATUS_OK) {
        st = apply_rules(sc, p, lang);
    }
    LangEntry* entry = nullptr;
    if (st == STATUS_OK) {
        st = langconf_entry(&ws->langconf, p->name, &entry);
        if (st == STATUS_ERR_OVERFLOW) {
            return report(sc, p->line, p->col, slice_empty(), cstr("too many languages"));
        }
    }
    if (st == STATUS_OK) {
        if (p->has_comment) {
            entry->comment_len = u8_from_u64(p->comment.len);
            entry->has_comment = true;
            core_memcpy(entry->comment, p->comment.ptr, p->comment.len);
        }
        if (p->has_indent) {
            entry->indent = p->indent;
        }
        if (p->has_pairs) {
            entry->pairs = p->pairs;
        }
        if (p->has_format_on_save) {
            entry->format_on_save = p->format_on_save;
        }
        if (p->has_prefer) {
            entry->prefer_formatter = p->prefer_formatter;
        }
        if (p->has_formatter) {
            st = build_command(&entry->formatter, p->formatter, p->args, p->n_args);
        }
    }
    if (st == STATUS_OK) {
        st = apply_servers(sc, p);
    }
    if (st == STATUS_OK) {
        st = apply_grammar(sc, p);
    }
    return st;
}

static ExecStatus load_languages(Load* load, uint32_t index) {
    const TomlNode* array = node_of(load, index);
    Scope top = { 0 };
    scope_open(&top, load, "language", slice_empty(), 0);
    if (array->kind != TOML_NODE_ARRAY) {
        return report(
            &top, array->line, array->col, slice_empty(),
            cstr("expected an array of tables ([[language]])")
        );
    }
    Pending pending;
    ExecStatus st = STATUS_OK;
    uint32_t ordinal = 1;
    for (uint32_t at = array->first_child; st == STATUS_OK && at != TOML_NODE_NONE;
         at = node_of(load, at)->next) {
        bool ok = false;
        st = read_language(load, at, ordinal, &pending, &ok);
        ordinal += 1U;
        if (st != STATUS_OK || !ok) {
            continue;
        }
        Scope sc = { 0 };
        scope_open(&sc, load, "language", pending.name, 0);
        st = apply_entry(&sc, &pending);
    }
    return st;
}

static ExecStatus load_document(Load* load) {
    const TomlNode* root = node_of(load, 0);
    Scope top = { 0 };
    scope_open(&top, load, "", slice_empty(), 0);
    top.prefix = (MsgBuf){ 0 };
    uint32_t servers = toml_find(load->doc, 0, cstr("language_server"));
    ExecStatus st = servers != TOML_NODE_NONE ? load_servers(load, servers) : STATUS_OK;
    uint32_t languages = toml_find(load->doc, 0, cstr("language"));
    if (st == STATUS_OK && languages != TOML_NODE_NONE) {
        st = load_languages(load, languages);
    }
    for (uint32_t at = root->first_child; st == STATUS_OK && at != TOML_NODE_NONE;
         at = node_of(load, at)->next) {
        const TomlNode* item = node_of(load, at);
        if (!is(load, item, &KEYS_TOP, "language")
            && !is(load, item, &KEYS_TOP, "language_server")) {
            st = unknown_key(&top, item, &KEYS_TOP);
        }
    }
    return st;
}

static ExecStatus languages_file(Workspace* ws, Arena* scratch) {
    LangConf* conf = &ws->langconf;
    if (conf->skip_languages) {
        return STATUS_OK;
    }
    HeapBuf path = { 0 };
    HeapBuf data = { 0 };
    heap_buf_init(&path);
    heap_buf_init(&data);
    bool custom = conf->languages_path.len > 0;
    ExecStatus st = STATUS_OK;
    if (custom) {
        st = heap_buf_append(&path, conf->languages_path.data, conf->languages_path.len);
    } else {
        st = fs_default_languages_path(&path);
        if (st == STATUS_ERR_NOT_FOUND) {
            st = STATUS_OK;
            goto cleanup;
        }
    }
    if (st != STATUS_OK) {
        goto cleanup;
    }
    ByteSlice file = slice_from_parts(path.data, path.len);
    st = fs_read_file(scratch, file, &data);
    if (st == STATUS_ERR_NOT_FOUND && !custom) {
        st = STATUS_OK;
        goto cleanup;
    }
    if (st == STATUS_ERR_NOT_FOUND || st == STATUS_ERR_IO || st == STATUS_ERR_INVALID) {
        st = langconf_add_error(conf, file, 0, slice_empty(), cstr("cannot read the file"));
        goto cleanup;
    }
    if (st != STATUS_OK) {
        goto cleanup;
    }
    TomlDoc doc = { 0 };
    toml_doc_init(&doc);
    TomlError err = { 0 };
    st = toml_doc_parse(&doc, slice_from_parts(data.data, data.len), &err);
    if (st == STATUS_ERR_INVALID) {
        st = langconf_add_error(
            conf, file, err.line, slice_empty(), slice_from_parts(err.text, err.text_len)
        );
    } else if (st == STATUS_OK) {
        Load load = { .ws = ws, .scratch = scratch, .doc = &doc, .file = file };
        st = load_document(&load);
    }
    toml_doc_destroy(&doc);

cleanup:
    heap_buf_destroy(&data);
    heap_buf_destroy(&path);
    return st;
}

/*
 * appends a count with its noun, such as "2 errors" or "1 warning". the noun is plural unless
 * the count is exactly one.
 */
static void append_counted(MsgBuf* msg, uint32_t count, const char* singular, const char* plural) {
    msgbuf_append_u64(msg, count);
    msgbuf_append(msg, cstr(" "));
    msgbuf_append(msg, cstr(count == 1U ? singular : plural));
}

/*
 * appends the counts of errors and warnings in that order, skipping a kind that has none and
 * separating the two with a comma. warnings alone read as "1 warning", never as an error.
 */
static void append_counts(MsgBuf* msg, const LangConf* conf) {
    if (conf->error_count > 0) {
        append_counted(msg, conf->error_count, "error", "errors");
    }
    if (conf->warning_count > 0) {
        if (conf->error_count > 0) {
            msgbuf_append(msg, cstr(", "));
        }
        append_counted(msg, conf->warning_count, "warning", "warnings");
    }
}

/*
 * tells the user how many problems loading found. nothing is said when there are none. any
 * error makes the message an error; a config with only warnings gets a plain message, since
 * everything in it still loaded.
 */
static void summarize(Workspace* ws) {
    const LangConf* conf = &ws->langconf;
    if (langconf_problem_count(conf) == 0) {
        return;
    }
    ByteSlice all = langconf_errors(conf);
    uint64_t eol = all.len;
    (void)slice_find_byte(all, '\n', &eol);
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, cstr("config: "));
    append_counts(&msg, conf);
    msgbuf_append(&msg, cstr(", :config-errors; first: "));
    msgbuf_append(&msg, slice_take(all, eol));
    ByteSlice text = slice_from_parts(msg.data, msg.len);
    if (conf->error_count > 0) {
        ws_set_error_bytes(ws, text);
    } else {
        ws_set_message_bytes(ws, text);
    }
}

/*
 * says the reload worked. a config with only warnings still reloaded, so the warnings are
 * added to the success message instead of replacing it; errors leave the error summary alone.
 */
static void announce_reload(Workspace* ws) {
    const LangConf* conf = &ws->langconf;
    if (conf->error_count > 0) {
        return;
    }
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, cstr("config reloaded"));
    if (conf->warning_count > 0) {
        msgbuf_append(&msg, cstr(", "));
        append_counts(&msg, conf);
        msgbuf_append(&msg, cstr(", :config-errors"));
    }
    ws_set_message_bytes(ws, slice_from_parts(msg.data, msg.len));
}

static ExecStatus build_cfg_subpath(
    HeapBuf* out,
    ByteSlice cfg_dir,
    const char* prefix,
    ByteSlice name,
    const char* suffix
) {
    out->len = 0;
    ExecStatus st = heap_buf_append(out, cfg_dir.ptr, cfg_dir.len);
    if (st == STATUS_OK) {
        ByteSlice p = slice_from_cstr(prefix);
        st = heap_buf_append(out, p.ptr, p.len);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(out, name.ptr, name.len);
    }
    if (st == STATUS_OK) {
        ByteSlice s = slice_from_cstr(suffix);
        st = heap_buf_append(out, s.ptr, s.len);
    }
    return st;
}

static ExecStatus load_installed_catalog_grammars(Workspace* ws, Arena* scratch) {
    HeapBuf cfg_dir = { 0 };
    HeapBuf so_path = { 0 };
    HeapBuf hl_path = { 0 };
    heap_buf_init(&cfg_dir);
    heap_buf_init(&so_path);
    heap_buf_init(&hl_path);

    ExecStatus st = fs_config_dir(&cfg_dir);
    if (st == STATUS_ERR_NOT_FOUND) {
        st = STATUS_OK;
        goto cleanup;
    }
    if (st != STATUS_OK) {
        goto cleanup;
    }

    ByteSlice cfg = slice_from_parts(cfg_dir.data, cfg_dir.len);
    uint32_t count = grammar_catalog_count();
    for (uint32_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        const GrammarSpec* spec = grammar_catalog_at(i);
        ByteSlice name = slice_from_cstr(spec->name);
        GrammarId existing = grammar_find(ws->grammars, name);
        if (!grammar_id_is_null(existing) && grammar_lang_is_loaded(ws->grammars, existing)) {
            continue;
        }
        st = build_cfg_subpath(&so_path, cfg, "grammars/", name, ".so");
        if (st != STATUS_OK) {
            break;
        }
        ByteSlice so = slice_from_parts(so_path.data, so_path.len);
        ArenaMark mark = arena_mark(scratch);
        FileStat fst = { 0 };
        ExecStatus stat_st = fs_stat_path(scratch, so, &fst);
        if (stat_st == STATUS_ERR_OOM) {
            arena_rewind(scratch, mark);
            st = STATUS_ERR_OOM;
            break;
        }
        if (stat_st != STATUS_OK || !fst.is_reg) {
            arena_rewind(scratch, mark);
            continue;
        }
        GrammarId id = GRAMMAR_NULL;
        ExecStatus dec_st = grammar_declare(ws->grammars, name, &id);
        if (dec_st == STATUS_ERR_OOM) {
            arena_rewind(scratch, mark);
            st = STATUS_ERR_OOM;
            break;
        }
        if (dec_st != STATUS_OK) {
            st = langconf_add_error(&ws->langconf, so, 0, name, cstr("too many languages"));
            arena_rewind(scratch, mark);
            break;
        }
        ExecStatus rule_st = gcmd_apply_spec_rules(ws, id, spec);
        if (rule_st == STATUS_ERR_OOM) {
            arena_rewind(scratch, mark);
            st = STATUS_ERR_OOM;
            break;
        }
        if (rule_st != STATUS_OK) {
            st = langconf_add_error(&ws->langconf, so, 0, name, cstr("too many detection rules"));
            arena_rewind(scratch, mark);
            if (st != STATUS_OK) {
                break;
            }
        }
        st = build_cfg_subpath(&hl_path, cfg, "queries/", name, "/highlights.scm");
        if (st != STATUS_OK) {
            arena_rewind(scratch, mark);
            break;
        }
        ByteSlice hl = slice_from_parts(hl_path.data, hl_path.len);
        ExecStatus load_st = gcmd_load_installed(ws, scratch, id, so, hl, false);
        arena_rewind(scratch, mark);
        if (load_st == STATUS_ERR_OOM) {
            st = STATUS_ERR_OOM;
            break;
        }
        if (load_st != STATUS_OK) {
            ByteSlice err = ws->message_len > 0 ? slice_from_parts(ws->message, ws->message_len)
                                                : cstr("cannot load grammar");
            st = langconf_add_error(&ws->langconf, so, 0, name, err);
            ws->message_len = 0;
            ws->message_is_error = false;
        }
    }

cleanup:
    heap_buf_destroy(&hl_path);
    heap_buf_destroy(&so_path);
    heap_buf_destroy(&cfg_dir);
    return st;
}

static ExecStatus apply_files(Workspace* ws, Arena* scratch) {
    ws->lsp.defer_sync = true;
    ExecStatus st = languages_file(ws, scratch);
    ExecStatus rc_st = STATUS_OK;
    if (st == STATUS_OK) {
        rc_st = ex_load_rc(
            ws, scratch, slice_from_parts(ws->langconf.rc_path.data, ws->langconf.rc_path.len),
            ws->langconf.skip_rc
        );
    }
    if (st == STATUS_OK && rc_st != STATUS_ERR_OOM && grammar_supported()
        && !(ws->langconf.skip_rc && ws->langconf.skip_languages)) {
        st = load_installed_catalog_grammars(ws, scratch);
    }
    ws->lsp.defer_sync = false;
    if (st == STATUS_OK && rc_st != STATUS_ERR_OOM) {
        st = ws_redetect_syntax(ws);
    }
    if (st == STATUS_OK && rc_st != STATUS_ERR_OOM) {
        ws_refresh_language_options(ws);
        st = lsp_restart_changed(&ws->lsp);
    }
    if (st != STATUS_OK) {
        return st;
    }
    summarize(ws);
    return rc_st;
}

static ExecStatus remember(
    Workspace* ws,
    ByteSlice languages_path,
    ByteSlice rc_path,
    bool skip_rc,
    bool skip_languages
) {
    LangConf* conf = &ws->langconf;
    conf->languages_path.len = 0;
    conf->rc_path.len = 0;
    ExecStatus st = heap_buf_append(&conf->languages_path, languages_path.ptr, languages_path.len);
    if (st == STATUS_OK) {
        st = heap_buf_append(&conf->rc_path, rc_path.ptr, rc_path.len);
    }
    conf->skip_rc = skip_rc;
    conf->skip_languages = skip_languages;
    return st;
}

[[nodiscard]] ExecStatus config_load(
    Workspace* ws,
    Arena* scratch,
    ByteSlice languages_path,
    ByteSlice rc_path,
    bool skip_rc,
    bool skip_languages
) {
    assert(ws != nullptr);
    ExecStatus st = remember(ws, languages_path, rc_path, skip_rc, skip_languages);
    if (st != STATUS_OK) {
        return st;
    }
    langconf_clear(&ws->langconf);
    return apply_files(ws, scratch);
}

static ExecStatus reset_defaults(Workspace* ws) {
    keymap_destroy(&ws->keymap);
    ExecStatus st = keymap_init_default(&ws->keymap);
    if (st != STATUS_OK) {
        return st;
    }
    WsOptions old = ws->options;
    ws->options = ws_options_default();
    ws->options.width_mode_overridden = old.width_mode_overridden;
    ws->options.layout.width_mode = old.layout.width_mode;
    theme_reset_default(ws->theme);
    ws_reset_command_state(ws);
    for (ViewId id = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_view_next_id(ws, id)) {
        View* view = ws_view(ws, id);
        view->cfg = ws_buffer_layout(ws, ws_buffer_const(ws, view->buffer));
        layout_cache_invalidate_all(view->cache);
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus config_reload(Workspace* ws, Arena* scratch) {
    assert(ws != nullptr);
    ExecStatus st = reset_defaults(ws);
    if (st != STATUS_OK) {
        return st;
    }
    langconf_clear(&ws->langconf);
    grammar_clear_rules(ws->grammars);
    lsp_clear_configs(&ws->lsp);
    st = apply_files(ws, scratch);
    if (st == STATUS_OK) {
        announce_reload(ws);
    }
    return st;
}

/*
 * the byte offset in data where a 1-based line starts. a line of 0 or 1 is the start of the
 * data and a line past the end is the end of the data. lines end at a newline byte.
 */
static uint64_t line_byte_offset(ByteSlice data, uint32_t line_one_based) {
    if (line_one_based <= 1U) {
        return 0;
    }
    uint32_t cur_line = 1U;
    for (uint64_t i = 0; i < data.len; i += 1U) {
        if (data.ptr[i] == '\n') {
            cur_line += 1U;
            if (cur_line == line_one_based) {
                return i + 1U;
            }
        }
    }
    return data.len;
}

/*
 * the byte offset in data of a 1-based line and column. a line or column of 0 or 1 means the
 * start of that line. the column never moves past the end of its line, so a stale column from an
 * edited file still lands on the right line.
 */
static uint64_t jump_offset(ByteSlice data, uint32_t line, uint32_t col) {
    uint64_t at = line_byte_offset(data, line);
    uint64_t end = at;
    while (end < data.len && data.ptr[end] != '\n') {
        end += 1U;
    }
    uint64_t skip = col > 1U ? (uint64_t)col - 1U : 0U;
    return skip < end - at ? at + skip : end;
}

/*
 * the marker shown before an issue so errors and warnings can be told apart at a glance. with
 * icons on it is a symbol; with icons off it is a plain ASCII letter, safe on any terminal.
 */
static ByteSlice severity_glyph(ConfigSeverity severity, bool icons) {
    switch (severity) {
    case CONFIG_SEVERITY_ERROR:
        return cstr(icons ? "\xE2\x9C\x97 " : "E ");
    case CONFIG_SEVERITY_WARNING:
        return cstr(icons ? "\xE2\x96\xB2 " : "W ");
    }
    assert(false);
    return slice_empty();
}

/* appends the picker label of an issue: its severity glyph, then the usual text line. */
[[nodiscard]] static ExecStatus issue_label(HeapBuf* out, const ConfigIssue* issue, bool icons) {
    out->len = 0;
    ByteSlice glyph = severity_glyph(issue->severity, icons);
    ExecStatus st = heap_buf_append(out, glyph.ptr, glyph.len);
    return st == STATUS_OK ? langconf_issue_format(out, issue) : st;
}

/*
 * loads the file an issue points at into data unless it is already the cached one. a file that
 * cannot be read is not an error: its issues still get listed, jumping to the start. only memory
 * exhaustion fails.
 */
[[nodiscard]] static ExecStatus issue_file(
    Arena* scratch,
    ByteSlice path,
    HeapBuf* cached_path,
    HeapBuf* cached_data,
    bool* cached_ok
) {
    ByteSlice current = slice_from_parts(cached_path->data, cached_path->len);
    if (cached_path->len > 0 && slice_eq(current, path)) {
        return STATUS_OK;
    }
    cached_path->len = 0;
    cached_data->len = 0;
    *cached_ok = false;
    ExecStatus st = heap_buf_append(cached_path, path.ptr, path.len);
    if (st != STATUS_OK) {
        return st;
    }
    ArenaMark mark = arena_mark(scratch);
    ExecStatus read_st = fs_read_file(scratch, path, cached_data);
    arena_rewind(scratch, mark);
    if (read_st == STATUS_ERR_OOM) {
        return STATUS_ERR_OOM;
    }
    *cached_ok = read_st == STATUS_OK;
    return STATUS_OK;
}

/*
 * adds a last picker row saying how many problems were left out of the list, so a capped list
 * is never mistaken for the whole story. it has no file, so accepting it only closes the picker.
 * nothing is added when no problem was left out.
 */
static ExecStatus push_unlisted(HeapBuf* strings, HeapBuf* items, uint32_t unlisted) {
    if (unlisted == 0) {
        return STATUS_OK;
    }
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, cstr("... and "));
    msgbuf_append_u64(&msg, unlisted);
    msgbuf_append(&msg, cstr(" more"));
    ByteSlice text = slice_from_parts(msg.data, msg.len);
    return picker_list_push(strings, items, text, slice_empty(), 0U, 0U);
}

[[nodiscard]] ExecStatus config_show_errors(Workspace* ws, Arena* scratch) {
    assert(ws != nullptr);
    assert(scratch != nullptr);
    const LangConf* conf = &ws->langconf;
    uint32_t count = langconf_issue_count(conf);
    if (langconf_problem_count(conf) == 0) {
        ws_set_message(ws, "no configuration errors");
        return STATUS_OK;
    }

    HeapBuf strings = { 0 };
    HeapBuf items = { 0 };
    HeapBuf label = { 0 };
    HeapBuf cached_path = { 0 };
    HeapBuf cached_data = { 0 };
    heap_buf_init(&strings);
    heap_buf_init(&items);
    heap_buf_init(&label);
    heap_buf_init(&cached_path);
    heap_buf_init(&cached_data);

    bool cached_ok = false;
    ExecStatus st = STATUS_OK;
    for (uint32_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        ConfigIssue issue = langconf_issue_at(conf, i);
        uint64_t byte_off = 0;
        if (issue.path.len > 0 && (issue.line > 1U || issue.col > 1U)) {
            st = issue_file(scratch, issue.path, &cached_path, &cached_data, &cached_ok);
            if (st == STATUS_OK && cached_ok) {
                ByteSlice data = slice_from_parts(cached_data.data, cached_data.len);
                byte_off = jump_offset(data, issue.line, issue.col);
            }
        }
        if (st == STATUS_OK) {
            st = issue_label(&label, &issue, ws->options.ui.icons);
        }
        if (st == STATUS_OK) {
            ByteSlice text = slice_from_parts(label.data, label.len);
            st = picker_list_push(&strings, &items, text, issue.path, 0U, byte_off);
        }
    }

    heap_buf_destroy(&label);
    heap_buf_destroy(&cached_data);
    heap_buf_destroy(&cached_path);

    if (st == STATUS_OK) {
        st = push_unlisted(&strings, &items, langconf_unlisted_count(conf));
    }
    if (st == STATUS_OK) {
        st = picker_open_list(ws, PICKER_LOCATIONS, &strings, &items);
    } else {
        heap_buf_destroy(&items);
        heap_buf_destroy(&strings);
    }
    return st;
}
