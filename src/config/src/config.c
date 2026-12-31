/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-30
 */
#include "config/config.h"

#include "config/config_port.h"
#include "config/langconf.h"
#include "config/toml_doc.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"
#include "lsp/host.h"
#include "lsp/lsp.h"

#include <assert.h>

static constexpr u32 CONFIG_TEXT_CAP = 256;

typedef struct {
    u8 data[CONFIG_TEXT_CAP];
    u32 len;
} ConfigText;

typedef struct {
    ConfigPort port;
    Arena* scratch;
    const TomlDoc* document;
    ByteSlice file;
} LoadContext;

typedef struct {
    LoadContext* load;
    ConfigText prefix;
    bool bad;
} ConfigScope;

typedef struct {
    ByteSlice name;
    u32 line;
    u32 column;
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
    u32 ext_count;
    u32 file_count;
    u32 shebang_count;
    u32 root_count;
    u32 server_count;
    u32 arg_count;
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
} PendingLang;

typedef struct {
    const char* const* names;
    u32 count;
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

static constexpr u32 LANGUAGE_KEY_COUNT = 14;
static constexpr u32 INDENT_KEY_COUNT = 2;
static constexpr u32 FORMATTER_KEY_COUNT = 2;
static constexpr u32 SERVER_KEY_COUNT = 3;
static constexpr u32 TOP_KEY_COUNT = 2;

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

/**
 * append bytes onto a fixed-capacity stack message buffer, truncating silently.
 */
static void text_append(ConfigText* target, ByteSlice bytes) {
    u64 room = static_cast(u64, CONFIG_TEXT_CAP - target->len);
    ByteSlice kept = slice_take(bytes, room);
    if (kept.len == 0U) {
        return;
    }
    core_memcpy(target->data + target->len, kept.ptr, kept.len);
    target->len += narrow_u32(kept.len);
}

/**
 * append an unsigned decimal integer onto a fixed-capacity stack buffer.
 */
static void text_append_u64(ConfigText* target, u64 value) {
    u8 digits[20];
    u32 count = 0U;
    do {
        u64 digit = static_cast(u64, '0') + value % 10U;
        digits[count] = narrow_u8(digit);
        value /= 10ULL;
        count += 1U;
    } while (value > 0ULL);
    while (count > 0U) {
        count -= 1U;
        text_append(target, slice_from_parts(&digits[count], 1U));
    }
}

/**
 * return a borrowed slice covering the live bytes in target.
 */
[[nodiscard]] static ByteSlice text_slice(const ConfigText* target) {
    return slice_from_parts(target->data, target->len);
}

/**
 * return the TOML node at index from the active load context.
 */
[[nodiscard]] static const TomlNode* node_of(const LoadContext* load, u32 index) {
    return toml_node(load->document, index);
}

/**
 * return the key slice for node from the active load context.
 */
[[nodiscard]] static ByteSlice key_of(const LoadContext* load, const TomlNode* node) {
    return toml_key(load->document, node);
}

/**
 * return true when key_name appears in the allowed key set.
 */
[[nodiscard]] static bool key_listed(const KeySet* keys, const char* key_name) {
    ByteSlice needle = slice_from_cstr(key_name);
    for (u32 index = 0U; index < keys->count; index += 1U) {
        if (slice_eq(slice_from_cstr(keys->names[index]), needle)) {
            return true;
        }
    }
    return false;
}

/**
 * test whether node has key_name while asserting key_name is listed in keys.
 */
[[nodiscard]] static bool key_is(
    const LoadContext* load,
    const TomlNode* node,
    const KeySet* keys,
    const char* key_name
) {
    bool listed = key_listed(keys, key_name);
    assert(listed);
    if (!listed) {
        return false;
    }
    return slice_eq(key_of(load, node), slice_from_cstr(key_name));
}

/**
 * record a diagnostic issue under scope and mark scope bad on errors.
 */
[[nodiscard]] static ExecStatus report_issue(ConfigScope* scope, const ConfigIssueSpec* spec) {
    if (spec->severity == CONFIG_SEVERITY_ERROR) {
        scope->bad = true;
    }
    ConfigText path = scope->prefix;
    if (spec->key.len > 0U) {
        text_append(&path, SLICE_LIT("."));
        text_append(&path, spec->key);
    }
    ConfigIssueSpec full = {
        .severity = spec->severity,
        .file = scope->load->file,
        .line = spec->line,
        .column = spec->column,
        .key = text_slice(&path),
        .message = spec->message,
    };
    LangConf* conf = scope->load->port.runtime.state.langconf(scope->load->port.context);
    return langconf_add_issue(conf, &full);
}

/**
 * record an error diagnostic at node's source location.
 */
[[nodiscard]] static ExecStatus report_node(
    ConfigScope* scope,
    const TomlNode* node,
    ByteSlice key,
    ByteSlice message
) {
    ConfigIssueSpec spec = {
        .severity = CONFIG_SEVERITY_ERROR,
        .line = node->line,
        .column = node->col,
        .key = key,
        .message = message,
    };
    return report_issue(scope, &spec);
}

/**
 * record an error diagnostic at the given line and column.
 */
[[nodiscard]] static ExecStatus report_at(
    ConfigScope* scope,
    u32 line,
    u32 column,
    ByteSlice key,
    ByteSlice message
) {
    ConfigIssueSpec spec = {
        .severity = CONFIG_SEVERITY_ERROR,
        .line = line,
        .column = column,
        .key = key,
        .message = message,
    };
    return report_issue(scope, &spec);
}

/**
 * initialize a diagnostic scope prefix for a named or indexed table.
 */
static void scope_open(
    ConfigScope* scope,
    LoadContext* load,
    const char* kind,
    ByteSlice name,
    u32 ordinal
) {
    *scope = (ConfigScope){ .load = load };
    text_append(&scope->prefix, slice_from_cstr(kind));
    if (name.len > 0U) {
        text_append(&scope->prefix, SLICE_LIT("."));
        text_append(&scope->prefix, name);
    } else if (ordinal > 0U) {
        text_append(&scope->prefix, SLICE_LIT("["));
        text_append_u64(&scope->prefix, ordinal);
        text_append(&scope->prefix, SLICE_LIT("]"));
    }
}

/**
 * append text as a POSIX single-quoted shell word into out_buffer.
 */
[[nodiscard]] static ExecStatus append_quoted(ByteBuffer* out_buffer, ByteSlice text) {
    TRY(byte_buffer_append(out_buffer, SLICE_LIT("'")));
    for (u64 index = 0U; index < text.len; index += 1U) {
        if (text.ptr[index] == '\'') {
            TRY(byte_buffer_append(out_buffer, SLICE_LIT("'\\''")));
        } else {
            TRY(byte_buffer_append(out_buffer, slice_from_parts(&text.ptr[index], 1U)));
        }
    }
    return byte_buffer_append(out_buffer, SLICE_LIT("'"));
}

/**
 * serialize command and args into a single-quoted shell command line.
 */
[[nodiscard]] static ExecStatus build_command(
    ByteBuffer* out_buffer,
    ByteSlice command,
    const ByteSlice* args,
    u32 count
) {
    byte_buffer_clear(out_buffer);
    TRY(append_quoted(out_buffer, command));
    for (u32 index = 0U; index < count; index += 1U) {
        TRY(byte_buffer_append(out_buffer, SLICE_LIT(" ")));
        TRY(append_quoted(out_buffer, args[index]));
    }
    return STATUS_OK;
}

/**
 * report a type expectation error for node under scope.
 */
[[nodiscard]] static ExecStatus expect_type(
    ConfigScope* scope,
    const TomlNode* node,
    const char* what
) {
    ConfigText message = { 0 };
    text_append(&message, SLICE_LIT("expected "));
    text_append(&message, slice_from_cstr(what));
    return report_node(scope, node, key_of(scope->load, node), text_slice(&message));
}

/**
 * read and length-check a TOML string node into out_text.
 */
[[nodiscard]] static ExecStatus read_string(
    ConfigScope* scope,
    const TomlNode* node,
    ByteSlice* out_text,
    u64 max_len,
    bool allow_empty
) {
    if (node->kind != TOML_NODE_STRING) {
        return expect_type(scope, node, "a string");
    }
    ByteSlice text = toml_text(scope->load->document, node);
    bool empty_bad = text.len == 0U && !allow_empty;
    if (empty_bad || text.len > max_len) {
        return report_node(
            scope, node, key_of(scope->load, node), SLICE_LIT("string is empty or too long")
        );
    }
    *out_text = text;
    return STATUS_OK;
}

/**
 * read a TOML boolean node into out_value.
 */
[[nodiscard]] static ExecStatus read_bool(
    ConfigScope* scope,
    const TomlNode* node,
    bool* out_value
) {
    if (node->kind != TOML_NODE_BOOL) {
        return expect_type(scope, node, "a boolean");
    }
    *out_value = node->bool_val;
    return STATUS_OK;
}

typedef struct {
    ByteSlice* items;
    u32* count;
    u64 max_len;
    bool strip_dot;
} ListSpec;

/**
 * read an array of bounded TOML strings according to spec.
 */
[[nodiscard]] static ExecStatus read_list(
    ConfigScope* scope,
    const TomlNode* node,
    const ListSpec* spec
) {
    if (node->kind != TOML_NODE_ARRAY) {
        return expect_type(scope, node, "an array of strings");
    }
    if (node->count > LANGCONF_LIST_MAX) {
        return report_node(scope, node, key_of(scope->load, node), SLICE_LIT("too many items"));
    }
    u32 count = 0U;
    for (u32 at = node->first_child; at != TOML_NODE_NONE; at = node_of(scope->load, at)->next) {
        const TomlNode* item = node_of(scope->load, at);
        if (item->kind != TOML_NODE_STRING) {
            return expect_type(scope, node, "an array of strings");
        }
        ByteSlice text = toml_text(scope->load->document, item);
        if (spec->strip_dot && text.len > 0U) {
            if (text.ptr[0] == '.') {
                text = slice_drop(text, 1U);
            }
        }
        if (text.len == 0U || text.len > spec->max_len) {
            return report_node(
                scope, item, key_of(scope->load, node), SLICE_LIT("empty or too long item")
            );
        }
        spec->items[count] = text;
        count += 1U;
    }
    *spec->count = count;
    return STATUS_OK;
}

/**
 * report an unrecognized key with a closest-match typo suggestion when found.
 */
[[nodiscard]] static ExecStatus report_unknown_key(
    ConfigScope* scope,
    const TomlNode* node,
    const KeySet* keys
) {
    ByteSlice known[LANGCONF_SUGGEST_CANDIDATES_MAX];
    u32 count = keys->count;
    if (count > LANGCONF_SUGGEST_CANDIDATES_MAX) {
        count = LANGCONF_SUGGEST_CANDIDATES_MAX;
    }
    for (u32 index = 0U; index < count; index += 1U) {
        known[index] = slice_from_cstr(keys->names[index]);
    }
    ConfigText message = { 0 };
    text_append(&message, SLICE_LIT("unknown key"));
    ByteSlice hint = slice_empty();
    if (langconf_suggest(key_of(scope->load, node), known, count, &hint)) {
        text_append(&message, SLICE_LIT("; did you mean "));
        text_append(&message, hint);
        text_append(&message, SLICE_LIT("?"));
    }
    return report_node(scope, node, key_of(scope->load, node), text_slice(&message));
}

/**
 * read and validate an integer tab width inside an indent table.
 */
[[nodiscard]] static ExecStatus read_tab_width(
    ConfigScope* scope,
    const TomlNode* item,
    u32* out_width
) {
    bool is_int = item->kind == TOML_NODE_INT;
    bool in_range = is_int && item->int_val >= LANGCONF_TAB_WIDTH_MIN;
    if (in_range && item->int_val <= LANGCONF_TAB_WIDTH_MAX) {
        *out_width = static_cast(u32, item->int_val);
        return STATUS_OK;
    }
    return report_node(
        scope, item, SLICE_LIT("tab_width"), SLICE_LIT("expected an integer from 1 to 32")
    );
}

/**
 * read a language indent sub-table into out_pending.
 */
[[nodiscard]] static ExecStatus read_indent(
    ConfigScope* scope,
    const TomlNode* node,
    PendingLang* out_pending
) {
    if (node->kind != TOML_NODE_TABLE) {
        return expect_type(scope, node, "a table");
    }
    u32 tab_width = 4U;
    ByteSlice unit = SLICE_LIT("    ");
    bool tab_width_set = false;
    bool unit_set = false;
    ExecStatus status = STATUS_OK;
    for (u32 at = node->first_child; at != TOML_NODE_NONE; at = node_of(scope->load, at)->next) {
        if (status != STATUS_OK) {
            break;
        }
        const TomlNode* item = node_of(scope->load, at);
        ConfigText saved = scope->prefix;
        text_append(&scope->prefix, SLICE_LIT(".indent"));
        if (key_is(scope->load, item, &KEYS_INDENT, "tab_width")) {
            tab_width_set = true;
            status = read_tab_width(scope, item, &tab_width);
        } else if (key_is(scope->load, item, &KEYS_INDENT, "unit")) {
            unit_set = true;
            status = read_string(scope, item, &unit, LANGCONF_UNIT_MAX, false);
        } else {
            status = report_unknown_key(scope, item, &KEYS_INDENT);
        }
        scope->prefix = saved;
    }
    bool valid_indent = langconf_indent_make(&out_pending->indent, tab_width, unit);
    out_pending->indent.tab_width_set = tab_width_set;
    out_pending->indent.unit_set = unit_set;
    if (status != STATUS_OK || scope->bad) {
        return status;
    }
    if (!valid_indent) {
        return report_node(
            scope, node, SLICE_LIT("indent.unit"), SLICE_LIT("expected up to 8 spaces or one tab")
        );
    }
    return STATUS_OK;
}

/**
 * read a language auto_pairs table into out_pending.
 */
[[nodiscard]] static ExecStatus read_pairs(
    ConfigScope* scope,
    const TomlNode* node,
    PendingLang* out_pending
) {
    if (node->kind != TOML_NODE_TABLE) {
        return expect_type(scope, node, "a table of opener = closer strings");
    }
    out_pending->pairs = (LangPairs){ .set = true };
    ExecStatus status = STATUS_OK;
    for (u32 at = node->first_child; at != TOML_NODE_NONE; at = node_of(scope->load, at)->next) {
        if (status != STATUS_OK) {
            break;
        }
        const TomlNode* item = node_of(scope->load, at);
        if (item->kind != TOML_NODE_STRING) {
            status = expect_type(scope, item, "a one-character string");
            continue;
        }
        ByteSlice open = key_of(scope->load, item);
        ByteSlice close = toml_text(scope->load->document, item);
        bool single = open.len == 1U && close.len == 1U;
        if (!single || !langconf_pairs_add(&out_pending->pairs, open.ptr[0], close.ptr[0])) {
            status = report_node(
                scope, item, open,
                SLICE_LIT("expected distinct ASCII graphic characters, at most 16 pairs")
            );
        }
    }
    return status;
}

/**
 * read a language formatter table into out_pending.
 */
[[nodiscard]] static ExecStatus read_formatter(
    ConfigScope* scope,
    const TomlNode* node,
    PendingLang* out_pending
) {
    if (node->kind != TOML_NODE_TABLE) {
        return expect_type(scope, node, "a table");
    }
    ExecStatus status = STATUS_OK;
    bool have_command = false;
    for (u32 at = node->first_child; at != TOML_NODE_NONE; at = node_of(scope->load, at)->next) {
        if (status != STATUS_OK) {
            break;
        }
        const TomlNode* item = node_of(scope->load, at);
        ConfigText saved = scope->prefix;
        text_append(&scope->prefix, SLICE_LIT(".formatter"));
        if (key_is(scope->load, item, &KEYS_FORMATTER, "command")) {
            status = read_string(scope, item, &out_pending->formatter, LANGCONF_COMMAND_MAX, false);
            have_command = !scope->bad;
        } else if (key_is(scope->load, item, &KEYS_FORMATTER, "args")) {
            ListSpec spec = {
                .items = out_pending->args,
                .count = &out_pending->arg_count,
                .max_len = LANGCONF_COMMAND_MAX,
                .strip_dot = false,
            };
            status = read_list(scope, item, &spec);
        } else {
            status = report_unknown_key(scope, item, &KEYS_FORMATTER);
        }
        scope->prefix = saved;
    }
    if (status != STATUS_OK || scope->bad) {
        return status;
    }
    if (!have_command) {
        return report_node(scope, node, SLICE_LIT("formatter"), SLICE_LIT("missing command"));
    }
    return STATUS_OK;
}

/**
 * read detection, root marker, and server-list fields of a [[language]] entry.
 */
[[nodiscard]] static ExecStatus read_language_list_field(
    ConfigScope* scope,
    const TomlNode* item,
    PendingLang* out_pending,
    bool* out_handled
) {
    const LoadContext* load = scope->load;
    *out_handled = true;
    if (key_is(load, item, &KEYS_LANGUAGE, "extensions")) {
        ListSpec spec = { out_pending->ext, &out_pending->ext_count, GRAMMAR_RULE_MAX, true };
        out_pending->has_ext = true;
        return read_list(scope, item, &spec);
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "filenames")) {
        ListSpec spec = { out_pending->files, &out_pending->file_count, GRAMMAR_RULE_MAX, false };
        out_pending->has_files = true;
        return read_list(scope, item, &spec);
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "shebangs")) {
        ListSpec spec = { out_pending->shebangs, &out_pending->shebang_count, GRAMMAR_RULE_MAX,
                          false };
        out_pending->has_shebangs = true;
        return read_list(scope, item, &spec);
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "roots")) {
        ListSpec spec = { out_pending->roots, &out_pending->root_count, LSP_MARKER_MAX, false };
        out_pending->has_roots = true;
        TRY(read_list(scope, item, &spec));
        if (out_pending->root_count > LSP_MARKERS_MAX) {
            return report_node(scope, item, SLICE_LIT("roots"), SLICE_LIT("at most 8 markers"));
        }
        return STATUS_OK;
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "language_servers")) {
        ListSpec spec = { out_pending->servers, &out_pending->server_count, LANGCONF_NAME_MAX,
                          false };
        out_pending->has_servers = true;
        return read_list(scope, item, &spec);
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * validate and read one field inside a [[language]] table.
 */
[[nodiscard]] static ExecStatus read_language_field(
    ConfigScope* scope,
    const TomlNode* item,
    PendingLang* out_pending
) {
    const LoadContext* load = scope->load;
    if (key_is(load, item, &KEYS_LANGUAGE, "name")) {
        return STATUS_OK;
    }
    bool handled = false;
    TRY(read_language_list_field(scope, item, out_pending, &handled));
    if (handled) {
        return STATUS_OK;
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "comment")) {
        out_pending->has_comment = true;
        return read_string(scope, item, &out_pending->comment, LANGCONF_COMMENT_MAX, true);
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "indent")) {
        out_pending->has_indent = true;
        return read_indent(scope, item, out_pending);
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "auto_pairs")) {
        out_pending->has_pairs = true;
        return read_pairs(scope, item, out_pending);
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "grammar")) {
        out_pending->has_grammar = true;
        return read_string(scope, item, &out_pending->grammar, LANGCONF_COMMAND_MAX, false);
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "highlights")) {
        out_pending->has_highlights = true;
        return read_string(scope, item, &out_pending->highlights, LANGCONF_COMMAND_MAX, false);
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "formatter")) {
        out_pending->has_formatter = true;
        return read_formatter(scope, item, out_pending);
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "format_on_save")) {
        out_pending->has_format_on_save = true;
        return read_bool(scope, item, &out_pending->format_on_save);
    }
    if (key_is(load, item, &KEYS_LANGUAGE, "prefer_formatter")) {
        out_pending->has_prefer = true;
        return read_bool(scope, item, &out_pending->prefer_formatter);
    }
    return report_unknown_key(scope, item, &KEYS_LANGUAGE);
}

/**
 * verify that every server referenced by a language entry exists.
 */
[[nodiscard]] static ExecStatus check_language_servers(
    ConfigScope* scope,
    const PendingLang* pending
) {
    const LangConf* conf =
        scope->load->port.runtime.state.langconf_const(scope->load->port.context);
    for (u32 index = 0U; index < pending->server_count; index += 1U) {
        if (langconf_server_find(conf, pending->servers[index]) != nullptr) {
            continue;
        }
        ConfigText message = { 0 };
        text_append(&message, SLICE_LIT("unknown language server "));
        text_append(&message, pending->servers[index]);
        TRY(report_at(
            scope, pending->line, pending->column, SLICE_LIT("language_servers"),
            text_slice(&message)
        ));
    }
    return STATUS_OK;
}

/**
 * extract and validate the name field of a [[language]] entry.
 */
[[nodiscard]] static ByteSlice read_language_name(const LoadContext* load, u32 table_index) {
    u32 name_index = toml_find(load->document, table_index, SLICE_LIT("name"));
    if (name_index == TOML_NODE_NONE) {
        return slice_empty();
    }
    const TomlNode* name_node = node_of(load, name_index);
    if (name_node->kind != TOML_NODE_STRING) {
        return slice_empty();
    }
    ByteSlice text = toml_text(load->document, name_node);
    if (!grammar_name_valid(text)) {
        return slice_empty();
    }
    return text;
}

/**
 * read and validate one [[language]] table into out_pending.
 */
[[nodiscard]] static ExecStatus read_language(
    LoadContext* load,
    u32 table_index,
    u32 ordinal,
    PendingLang* out_pending,
    bool* out_ok
) {
    const TomlNode* table = node_of(load, table_index);
    *out_pending = (PendingLang){ .line = table->line, .column = table->col };
    ByteSlice shown = read_language_name(load, table_index);
    ConfigScope scope = { 0 };
    scope_open(&scope, load, "language", shown, ordinal);
    ExecStatus status = STATUS_OK;
    if (table->kind != TOML_NODE_TABLE) {
        status = report_node(&scope, table, slice_empty(), SLICE_LIT("expected a table"));
    } else if (shown.len == 0U) {
        status = report_node(
            &scope, table, SLICE_LIT("name"),
            SLICE_LIT("missing or invalid name (1-32 letters, digits, '-' or '_')")
        );
    }
    out_pending->name = shown;
    for (u32 at = table->first_child; at != TOML_NODE_NONE; at = node_of(load, at)->next) {
        if (status != STATUS_OK) {
            break;
        }
        status = read_language_field(&scope, node_of(load, at), out_pending);
    }
    if (status == STATUS_OK) {
        status = check_language_servers(&scope, out_pending);
    }
    *out_ok = !scope.bad;
    return status;
}

/**
 * parse a [language_server.name] table and store its definition on conf.
 */
[[nodiscard]] static ExecStatus load_one_server(
    LoadContext* load,
    ConfigScope* scope,
    const TomlNode* node,
    ByteSlice name
) {
    ExecStatus status = STATUS_OK;
    ByteSlice command = slice_empty();
    ByteSlice args[LANGCONF_LIST_MAX];
    u32 arg_count = 0U;
    u32 config_node = TOML_NODE_NONE;
    for (u32 at = node->first_child; at != TOML_NODE_NONE; at = node_of(load, at)->next) {
        if (status != STATUS_OK) {
            break;
        }
        const TomlNode* item = node_of(load, at);
        if (key_is(load, item, &KEYS_SERVER, "command")) {
            status = read_string(scope, item, &command, LANGCONF_COMMAND_MAX, false);
        } else if (key_is(load, item, &KEYS_SERVER, "args")) {
            ListSpec spec = { args, &arg_count, LANGCONF_COMMAND_MAX, false };
            status = read_list(scope, item, &spec);
        } else if (key_is(load, item, &KEYS_SERVER, "config")) {
            if (item->kind == TOML_NODE_TABLE) {
                config_node = at;
            } else {
                status = expect_type(scope, item, "a table");
            }
        } else {
            status = report_unknown_key(scope, item, &KEYS_SERVER);
        }
    }
    if (status == STATUS_OK && !scope->bad) {
        if (command.len == 0U) {
            status = report_node(scope, node, SLICE_LIT("command"), SLICE_LIT("missing command"));
        }
    }
    if (status != STATUS_OK || scope->bad) {
        return status;
    }
    LangConf* conf = load->port.runtime.state.langconf(load->port.context);
    Allocator allocator = langconf_allocator(conf);
    ByteBuffer* cmd_buf = nullptr;
    ByteBuffer* json_buf = nullptr;
    TRY(byte_buffer_create(allocator, 0, &cmd_buf));
    status = byte_buffer_create(allocator, 0, &json_buf);
    if (status == STATUS_OK) {
        status = build_command(cmd_buf, command, args, arg_count);
    }
    if (status == STATUS_OK && config_node != TOML_NODE_NONE) {
        status = toml_to_json(load->document, config_node, json_buf);
        if (status == STATUS_ERR_OVERFLOW) {
            status = report_node(scope, node, SLICE_LIT("config"), SLICE_LIT("nested too deeply"));
            goto cleanup;
        }
    }
    if (status == STATUS_OK) {
        status = langconf_server_put(
            conf, name, byte_buffer_slice(cmd_buf), byte_buffer_slice(json_buf)
        );
        if (status == STATUS_ERR_OVERFLOW) {
            status =
                report_node(scope, node, slice_empty(), SLICE_LIT("too many language servers"));
        }
    }
cleanup:
    byte_buffer_destroy(json_buf);
    byte_buffer_destroy(cmd_buf);
    return status;
}

/**
 * load every entry in the [language_server] root table.
 */
[[nodiscard]] static ExecStatus load_servers(LoadContext* load, u32 table_index) {
    const TomlNode* table = node_of(load, table_index);
    ConfigScope top = { 0 };
    scope_open(&top, load, "language_server", slice_empty(), 0U);
    if (table->kind != TOML_NODE_TABLE) {
        return report_node(&top, table, slice_empty(), SLICE_LIT("expected a table of servers"));
    }
    ExecStatus status = STATUS_OK;
    for (u32 at = table->first_child; at != TOML_NODE_NONE; at = node_of(load, at)->next) {
        if (status != STATUS_OK) {
            break;
        }
        const TomlNode* node = node_of(load, at);
        ByteSlice name = key_of(load, node);
        ConfigScope scope = { 0 };
        scope_open(&scope, load, "language_server", name, 0U);
        if (!grammar_name_valid(name)) {
            status = report_node(&scope, node, slice_empty(), SLICE_LIT("invalid server name"));
            continue;
        }
        if (node->kind != TOML_NODE_TABLE) {
            status = report_node(&scope, node, slice_empty(), SLICE_LIT("expected a table"));
            continue;
        }
        status = load_one_server(load, &scope, node, name);
    }
    return status;
}

/**
 * attribute the host's last status message to a specific TOML key.
 */
[[nodiscard]] static ExecStatus report_host_message(
    ConfigScope* scope,
    const PendingLang* pending,
    const char* key_name
) {
    ByteSlice message = scope->load->port.runtime.feedback.last_message(scope->load->port.context);
    return report_at(scope, pending->line, pending->column, slice_from_cstr(key_name), message);
}

/**
 * apply extension, filename, and shebang detection rules onto the grammar registry.
 */
[[nodiscard]] static ExecStatus apply_rules(
    ConfigScope* scope,
    const PendingLang* pending,
    GrammarId grammar_id
) {
    GrammarRegistry* grammars = scope->load->port.runtime.state.grammars(scope->load->port.context);
    ExecStatus status = STATUS_OK;
    if (pending->has_ext) {
        status = grammar_set_rules(
            grammars, grammar_id, GRAMMAR_RULE_EXT, pending->ext, pending->ext_count
        );
    }
    if (status == STATUS_OK && pending->has_files) {
        status = grammar_set_rules(
            grammars, grammar_id, GRAMMAR_RULE_NAME, pending->files, pending->file_count
        );
    }
    if (status == STATUS_OK && pending->has_shebangs) {
        status = grammar_set_rules(
            grammars, grammar_id, GRAMMAR_RULE_SHEBANG, pending->shebangs, pending->shebang_count
        );
    }
    if (status == STATUS_ERR_OVERFLOW) {
        return report_at(
            scope, pending->line, pending->column, slice_empty(),
            SLICE_LIT("too many detection rules")
        );
    }
    return status;
}

/**
 * configure language server command, settings, and root markers for pending.
 */
[[nodiscard]] static ExecStatus apply_servers(ConfigScope* scope, const PendingLang* pending) {
    ConfigPort port = scope->load->port;
    Lsp* lsp = port.runtime.state.lsp(port.context);
    if (pending->has_roots && pending->root_count > 0U) {
        if (lsp_supported()) {
            ExecStatus status =
                lsp_set_markers(lsp, pending->name, pending->roots, pending->root_count);
            if (status == STATUS_ERR_OOM) {
                return status;
            }
            if (status != STATUS_OK) {
                return report_host_message(scope, pending, "roots");
            }
        }
    }
    if (!pending->has_servers || pending->server_count == 0U) {
        return STATUS_OK;
    }
    if (!lsp_supported()) {
        return report_at(
            scope, pending->line, pending->column, SLICE_LIT("language_servers"),
            SLICE_LIT("lsp support not built")
        );
    }
    const LangConf* conf = port.runtime.state.langconf_const(port.context);
    const LangServerDef* def = langconf_server_find(conf, pending->servers[0]);
    assert(def != nullptr);
    ExecStatus status = lsp_set_server(lsp, pending->name, langconf_server_command(def));
    if (status == STATUS_OK) {
        status = lsp_set_settings(lsp, pending->name, langconf_server_json(def));
    }
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    if (status != STATUS_OK) {
        return report_host_message(scope, pending, "language_servers");
    }
    if (pending->server_count > 1U) {
        ConfigIssueSpec warn = {
            .severity = CONFIG_SEVERITY_WARNING,
            .line = pending->line,
            .column = pending->column,
            .key = SLICE_LIT("language_servers"),
            .message = SLICE_LIT("only the first language server is used"),
        };
        return report_issue(scope, &warn);
    }
    return STATUS_OK;
}

/**
 * load custom highlight queries and grammar library specified in pending.
 */
[[nodiscard]] static ExecStatus apply_grammar(ConfigScope* scope, const PendingLang* pending) {
    ConfigPort port = scope->load->port;
    Arena* scratch = scope->load->scratch;
    if (pending->has_highlights) {
        ExecStatus status = port.runtime.grammar.load_highlights(
            port.context, scratch, pending->name, pending->highlights
        );
        if (status == STATUS_ERR_OOM) {
            return status;
        }
        if (status != STATUS_OK) {
            TRY(report_host_message(scope, pending, "highlights"));
        }
    }
    GrammarRegistry* grammars = port.runtime.state.grammars(port.context);
    GrammarId grammar_id = grammar_find(grammars, pending->name);
    if (!pending->has_grammar || grammar_lang_is_loaded(grammars, grammar_id)) {
        return STATUS_OK;
    }
    ExecStatus status =
        port.runtime.grammar.load_grammar(port.context, scratch, pending->name, pending->grammar);
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    if (status != STATUS_OK) {
        return report_host_message(scope, pending, "grammar");
    }
    return STATUS_OK;
}

/**
 * format and store the optional external formatter command line on entry.
 */
[[nodiscard]] static ExecStatus apply_formatter(
    Allocator allocator,
    LangEntry* entry,
    const PendingLang* pending
) {
    if (!pending->has_formatter) {
        return STATUS_OK;
    }
    ByteBuffer* command = nullptr;
    TRY(byte_buffer_create(allocator, 0, &command));
    ExecStatus status =
        build_command(command, pending->formatter, pending->args, pending->arg_count);
    if (status == STATUS_OK) {
        status = langconf_entry_set_formatter(entry, byte_buffer_slice(command));
    }
    byte_buffer_destroy(command);
    return status;
}

/**
 * commit a validated PendingLang record into grammar, langconf, and LSP state.
 */
[[nodiscard]] static ExecStatus apply_entry(ConfigScope* scope, const PendingLang* pending) {
    ConfigPort port = scope->load->port;
    GrammarRegistry* grammars = port.runtime.state.grammars(port.context);
    GrammarId grammar_id = GRAMMAR_NULL;
    ExecStatus status = grammar_declare(grammars, pending->name, &grammar_id);
    if (status == STATUS_ERR_OVERFLOW) {
        return report_at(
            scope, pending->line, pending->column, slice_empty(), SLICE_LIT("too many languages")
        );
    }
    TRY(status);
    TRY(apply_rules(scope, pending, grammar_id));
    LangConf* conf = port.runtime.state.langconf(port.context);
    LangEntry* entry = nullptr;
    status = langconf_entry(conf, pending->name, &entry);
    if (status == STATUS_ERR_OVERFLOW) {
        return report_at(
            scope, pending->line, pending->column, slice_empty(), SLICE_LIT("too many languages")
        );
    }
    TRY(status);
    if (pending->has_comment) {
        langconf_entry_set_comment(entry, pending->comment);
    }
    if (pending->has_indent) {
        langconf_entry_set_indent(entry, pending->indent);
    }
    if (pending->has_pairs) {
        langconf_entry_set_pairs(entry, pending->pairs);
    }
    if (pending->has_format_on_save) {
        langconf_set_autosave(entry, pending->format_on_save);
    }
    if (pending->has_prefer) {
        langconf_prefer_tool(entry, pending->prefer_formatter);
    }
    TRY(apply_formatter(langconf_allocator(conf), entry, pending));
    TRY(apply_servers(scope, pending));
    return apply_grammar(scope, pending);
}

/**
 * load every entry in the [[language]] root array.
 */
[[nodiscard]] static ExecStatus load_languages(LoadContext* load, u32 array_index) {
    const TomlNode* array = node_of(load, array_index);
    ConfigScope top = { 0 };
    scope_open(&top, load, "language", slice_empty(), 0U);
    if (array->kind != TOML_NODE_ARRAY) {
        return report_node(
            &top, array, slice_empty(), SLICE_LIT("expected an array of tables ([[language]])")
        );
    }
    PendingLang pending;
    u32 ordinal = 1U;
    for (u32 at = array->first_child; at != TOML_NODE_NONE; at = node_of(load, at)->next) {
        bool valid = false;
        TRY(read_language(load, at, ordinal, &pending, &valid));
        ordinal += 1U;
        if (!valid) {
            continue;
        }
        ConfigScope scope = { 0 };
        scope_open(&scope, load, "language", pending.name, 0U);
        TRY(apply_entry(&scope, &pending));
    }
    return STATUS_OK;
}

/**
 * load server definitions, language entries, and flag unknown root keys.
 */
[[nodiscard]] static ExecStatus load_document(LoadContext* load) {
    const TomlNode* root = node_of(load, 0U);
    ConfigScope top = { .load = load };
    u32 servers = toml_find(load->document, 0U, SLICE_LIT("language_server"));
    if (servers != TOML_NODE_NONE) {
        TRY(load_servers(load, servers));
    }
    u32 languages = toml_find(load->document, 0U, SLICE_LIT("language"));
    if (languages != TOML_NODE_NONE) {
        TRY(load_languages(load, languages));
    }
    for (u32 at = root->first_child; at != TOML_NODE_NONE; at = node_of(load, at)->next) {
        const TomlNode* item = node_of(load, at);
        if (key_is(load, item, &KEYS_TOP, "language")) {
            continue;
        }
        if (key_is(load, item, &KEYS_TOP, "language_server")) {
            continue;
        }
        TRY(report_unknown_key(&top, item, &KEYS_TOP));
    }
    return STATUS_OK;
}

/**
 * resolve the languages.toml path into out_path, returning false if unset.
 */
[[nodiscard]] static ExecStatus resolve_languages_path(
    const LangConf* conf,
    ByteBuffer* out_path,
    bool* out_custom,
    bool* out_present
) {
    *out_present = true;
    ByteSlice override = langconf_languages_path(conf);
    *out_custom = override.len > 0U;
    if (*out_custom) {
        return byte_buffer_append(out_path, override);
    }
    ExecStatus status = fs_languages_path(out_path);
    if (status == STATUS_ERR_NOT_FOUND) {
        *out_present = false;
        status = STATUS_OK;
    }
    return status;
}

/**
 * read and parse languages.toml when enabled and present.
 */
[[nodiscard]] static ExecStatus load_languages_file(ConfigPort port, Arena* scratch) {
    LangConf* conf = port.runtime.state.langconf(port.context);
    if (langconf_skip_languages(conf)) {
        return STATUS_OK;
    }
    Allocator allocator = langconf_allocator(conf);
    ByteBuffer* path = nullptr;
    TRY(byte_buffer_create(allocator, 0, &path));
    bool custom = false;
    bool present = false;
    ExecStatus status = resolve_languages_path(conf, path, &custom, &present);
    ByteBuffer* data = nullptr;
    TomlDoc* document = nullptr;
    if (status != STATUS_OK || !present) {
        goto cleanup;
    }
    status = byte_buffer_create(allocator, 0, &data);
    if (status != STATUS_OK) {
        goto cleanup;
    }
    ByteSlice file = byte_buffer_slice(path);
    status = fs_read_file(scratch, file, data);
    if (status == STATUS_ERR_NOT_FOUND && !custom) {
        status = STATUS_OK;
        goto cleanup;
    }
    if (status != STATUS_OK && status != STATUS_ERR_OOM) {
        status =
            langconf_add_error(conf, file, 0U, slice_empty(), SLICE_LIT("cannot read the file"));
        goto cleanup;
    }
    if (status != STATUS_OK) {
        goto cleanup;
    }
    status = toml_doc_create(allocator, &document);
    if (status != STATUS_OK) {
        goto cleanup;
    }
    TomlError error = { 0 };
    status = toml_doc_parse(document, byte_buffer_slice(data), &error);
    if (status == STATUS_ERR_INVALID) {
        ByteSlice detail = slice_from_parts(error.text, error.text_len);
        status = langconf_add_error(conf, file, error.line, slice_empty(), detail);
    } else if (status == STATUS_OK) {
        LoadContext load = { .port = port, .scratch = scratch, .document = document, .file = file };
        status = load_document(&load);
    }
cleanup:
    toml_doc_destroy(document);
    byte_buffer_destroy(data);
    byte_buffer_destroy(path);
    return status;
}

/**
 * append a count followed by its singular or plural noun onto target.
 */
static void append_counted(
    ConfigText* target,
    u32 count,
    const char* singular,
    const char* plural
) {
    text_append_u64(target, count);
    text_append(target, SLICE_LIT(" "));
    if (count == 1U) {
        text_append(target, slice_from_cstr(singular));
    } else {
        text_append(target, slice_from_cstr(plural));
    }
}

/**
 * append error and warning counts onto target, omitting zero counts.
 */
static void append_counts(ConfigText* target, const LangConf* conf) {
    u32 errors = langconf_error_count(conf);
    u32 warnings = langconf_warning_count(conf);
    if (errors > 0U) {
        append_counted(target, errors, "error", "errors");
    }
    if (warnings > 0U) {
        if (errors > 0U) {
            text_append(target, SLICE_LIT(", "));
        }
        append_counted(target, warnings, "warning", "warnings");
    }
}

/**
 * post a summary status message when loading recorded any problems.
 */
static void summarize(ConfigPort port) {
    const LangConf* conf = port.runtime.state.langconf_const(port.context);
    if (langconf_problem_count(conf) == 0U) {
        return;
    }
    ByteSlice all = langconf_errors(conf);
    u64 eol = all.len;
    static_cast(void, slice_find_byte(all, '\n', &eol));
    ConfigText message = { 0 };
    text_append(&message, SLICE_LIT("config: "));
    append_counts(&message, conf);
    text_append(&message, SLICE_LIT(", :config-errors; first: "));
    text_append(&message, slice_take(all, eol));
    if (langconf_error_count(conf) > 0U) {
        port.runtime.feedback.post_error(port.context, text_slice(&message));
    } else {
        port.runtime.feedback.post_message(port.context, text_slice(&message));
    }
}

/**
 * post the reload completion message when no errors were recorded.
 */
static void announce_reload(ConfigPort port) {
    const LangConf* conf = port.runtime.state.langconf_const(port.context);
    if (langconf_error_count(conf) > 0U) {
        return;
    }
    ConfigText message = { 0 };
    text_append(&message, SLICE_LIT("config reloaded"));
    if (langconf_warning_count(conf) > 0U) {
        text_append(&message, SLICE_LIT(", "));
        append_counts(&message, conf);
        text_append(&message, SLICE_LIT(", :config-errors"));
    }
    port.runtime.feedback.post_message(port.context, text_slice(&message));
}

/**
 * format a subpath under the user's configuration directory into out_path.
 */
[[nodiscard]] static ExecStatus build_subpath(
    ByteBuffer* out_path,
    ByteSlice cfg_dir,
    const char* prefix,
    ByteSlice name,
    const char* suffix
) {
    byte_buffer_clear(out_path);
    TRY(byte_buffer_append(out_path, cfg_dir));
    TRY(byte_buffer_append(out_path, slice_from_cstr(prefix)));
    TRY(byte_buffer_append(out_path, name));
    return byte_buffer_append(out_path, slice_from_cstr(suffix));
}

/**
 * declare a catalog grammar and apply its built-in detection rules.
 */
[[nodiscard]] static ExecStatus register_catalog_grammar(
    ConfigPort port,
    const GrammarSpec* spec,
    ByteSlice so_path,
    GrammarId* out_id
) {
    GrammarRegistry* grammars = port.runtime.state.grammars(port.context);
    LangConf* conf = port.runtime.state.langconf(port.context);
    ByteSlice name = slice_from_cstr(spec->name);
    ExecStatus dec_st = grammar_declare(grammars, name, out_id);
    if (dec_st == STATUS_ERR_OOM) {
        return STATUS_ERR_OOM;
    }
    if (dec_st != STATUS_OK) {
        TRY(langconf_add_error(conf, so_path, 0U, name, SLICE_LIT("too many languages")));
        *out_id = GRAMMAR_NULL;
        return STATUS_OK;
    }
    ExecStatus rule_st = port.runtime.grammar.apply_spec_rules(port.context, *out_id, spec);
    if (rule_st == STATUS_ERR_OOM) {
        return STATUS_ERR_OOM;
    }
    if (rule_st != STATUS_OK) {
        TRY(langconf_add_error(conf, so_path, 0U, name, SLICE_LIT("too many detection rules")));
    }
    return STATUS_OK;
}

/**
 * load one installed catalog grammar library if present on disk.
 */
[[nodiscard]] static ExecStatus load_one_catalog_grammar(
    ConfigPort port,
    Arena* scratch,
    const GrammarSpec* spec,
    ByteSlice cfg_dir
) {
    GrammarRegistry* grammars = port.runtime.state.grammars(port.context);
    LangConf* conf = port.runtime.state.langconf(port.context);
    ByteSlice name = slice_from_cstr(spec->name);
    GrammarId existing = grammar_find(grammars, name);
    if (!grammar_id_is_null(existing) && grammar_lang_is_loaded(grammars, existing)) {
        return STATUS_OK;
    }
    Allocator allocator = langconf_allocator(conf);
    ByteBuffer* so_buf = nullptr;
    ByteBuffer* hl_buf = nullptr;
    TRY(byte_buffer_create(allocator, 0, &so_buf));
    ExecStatus status = byte_buffer_create(allocator, 0, &hl_buf);
    ArenaMark mark = arena_mark(scratch);
    if (status == STATUS_OK) {
        status = build_subpath(so_buf, cfg_dir, "grammars/", name, ".so");
    }
    if (status != STATUS_OK) {
        goto cleanup;
    }
    ByteSlice so_path = byte_buffer_slice(so_buf);
    FileStat stat = { 0 };
    ExecStatus stat_st = fs_stat_path(scratch, so_path, &stat);
    if (stat_st == STATUS_ERR_OOM) {
        status = STATUS_ERR_OOM;
        goto cleanup;
    }
    if (stat_st != STATUS_OK || !stat.is_reg) {
        goto cleanup;
    }
    GrammarId grammar_id = GRAMMAR_NULL;
    status = register_catalog_grammar(port, spec, so_path, &grammar_id);
    if (status != STATUS_OK || grammar_id_is_null(grammar_id)) {
        goto cleanup;
    }
    status = build_subpath(hl_buf, cfg_dir, "queries/", name, "/highlights.scm");
    if (status != STATUS_OK) {
        goto cleanup;
    }
    ConfigGrammarSpec load_spec = {
        .grammar_id = grammar_id,
        .library_path = so_path,
        .query_path = byte_buffer_slice(hl_buf),
    };
    ExecStatus load_st = port.runtime.grammar.load_installed(port.context, scratch, &load_spec);
    if (load_st == STATUS_ERR_OOM) {
        status = STATUS_ERR_OOM;
        goto cleanup;
    }
    if (load_st != STATUS_OK) {
        ByteSlice detail = port.runtime.feedback.last_message(port.context);
        if (detail.len == 0U) {
            detail = SLICE_LIT("cannot load grammar");
        }
        status = langconf_add_error(conf, so_path, 0U, name, detail);
        port.runtime.feedback.clear_message(port.context);
    }
cleanup:
    arena_rewind(scratch, mark);
    byte_buffer_destroy(hl_buf);
    byte_buffer_destroy(so_buf);
    return status;
}

/**
 * discover and load installed tree-sitter grammars from the config directory.
 */
[[nodiscard]] static ExecStatus load_installed_grammars(ConfigPort port, Arena* scratch) {
    const LangConf* conf = port.runtime.state.langconf_const(port.context);
    ByteBuffer* raw_dir = nullptr;
    TRY(byte_buffer_create(langconf_allocator(conf), 0, &raw_dir));
    ExecStatus status = fs_config_dir(raw_dir);
    if (status == STATUS_ERR_NOT_FOUND) {
        byte_buffer_destroy(raw_dir);
        return STATUS_OK;
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(raw_dir);
        return status;
    }
    ByteSlice cfg_dir = byte_buffer_slice(raw_dir);
    u32 count = grammar_catalog_count();
    for (u32 index = 0U; index < count; index += 1U) {
        status = load_one_catalog_grammar(port, scratch, grammar_catalog_at(index), cfg_dir);
        if (status != STATUS_OK) {
            break;
        }
    }
    byte_buffer_destroy(raw_dir);
    return status;
}

/**
 * load languages.toml, rc file, and installed grammars, then refresh state.
 */
[[nodiscard]] static ExecStatus apply_files(ConfigPort port, Arena* scratch) {
    Lsp* lsp = port.runtime.state.lsp(port.context);
    const LangConf* conf = port.runtime.state.langconf_const(port.context);
    lsp_set_defer_sync(lsp, true);
    ExecStatus status = load_languages_file(port, scratch);
    ExecStatus rc_status = STATUS_OK;
    if (status == STATUS_OK) {
        rc_status = port.runtime.state.load_rc(
            port.context, scratch, langconf_rc_path(conf), langconf_skip_rc(conf)
        );
    }
    bool skip_all = langconf_skip_rc(conf) && langconf_skip_languages(conf);
    if (status == STATUS_OK && rc_status != STATUS_ERR_OOM) {
        if (grammar_supported() && !skip_all) {
            status = load_installed_grammars(port, scratch);
        }
    }
    lsp_set_defer_sync(lsp, false);
    if (status == STATUS_OK && rc_status != STATUS_ERR_OOM) {
        status = port.runtime.grammar.redetect_syntax(port.context);
    }
    if (status == STATUS_OK && rc_status != STATUS_ERR_OOM) {
        port.runtime.state.refresh_options(port.context);
        status = lsp_restart_changed(lsp);
    }
    if (status != STATUS_OK) {
        return status;
    }
    summarize(port);
    return rc_status;
}

/**
 * load languages.toml followed by the rc file and remember paths for reload.
 */
[[nodiscard]] ExecStatus config_load(ConfigPort port, Arena* scratch, const ConfigLoadSpec* spec) {
    assert(config_port_valid(port));
    assert(spec != nullptr);
    LangConf* conf = port.runtime.state.langconf(port.context);
    ConfigPathsSpec paths = {
        .languages_path = spec->languages_path,
        .rc_path = spec->rc_path,
        .skip_rc = spec->skip_rc,
        .skip_languages = spec->skip_languages,
    };
    TRY(langconf_set_paths(conf, &paths));
    langconf_clear(conf);
    return apply_files(port, scratch);
}

/**
 * reset defaults, clear language and server configs, and reload both files.
 */
[[nodiscard]] ExecStatus config_reload(ConfigPort port, Arena* scratch) {
    assert(config_port_valid(port));
    TRY(port.runtime.state.reset_defaults(port.context));
    langconf_clear(port.runtime.state.langconf(port.context));
    grammar_clear_rules(port.runtime.state.grammars(port.context));
    lsp_clear_configs(port.runtime.state.lsp(port.context));
    TRY(apply_files(port, scratch));
    announce_reload(port);
    return STATUS_OK;
}

/**
 * return the byte offset where a 1-based line begins in data.
 */
[[nodiscard]] static u64 line_byte_offset(ByteSlice data, u32 line_one_based) {
    if (line_one_based <= 1U) {
        return 0ULL;
    }
    u32 line = 1U;
    for (u64 index = 0U; index < data.len; index += 1U) {
        if (data.ptr[index] != '\n') {
            continue;
        }
        line += 1U;
        if (line == line_one_based) {
            return index + 1ULL;
        }
    }
    return data.len;
}

/**
 * return the byte offset for a 1-based line and column clamped to line end.
 */
[[nodiscard]] static u64 jump_offset(ByteSlice data, u32 line, u32 column) {
    u64 start = line_byte_offset(data, line);
    u64 end = start;
    while (end < data.len && data.ptr[end] != '\n') {
        end += 1ULL;
    }
    u64 skip = 0ULL;
    if (column > 1U) {
        skip = static_cast(u64, column - 1U);
    }
    if (skip < end - start) {
        return start + skip;
    }
    return end;
}

/**
 * return the display prefix marking an error or warning row.
 */
[[nodiscard]] static ByteSlice severity_glyph(ConfigSeverity severity, bool icons) {
    switch (severity) {
    case CONFIG_SEVERITY_ERROR:
        if (icons) {
            return SLICE_LIT("\xE2\x9C\x97 ");
        }
        return SLICE_LIT("E ");
    case CONFIG_SEVERITY_WARNING:
        if (icons) {
            return SLICE_LIT("\xE2\x96\xB2 ");
        }
        return SLICE_LIT("W ");
    }
    assert(false);
    return slice_empty();
}

/**
 * format one issue into out_buffer with its severity marker prefix.
 */
[[nodiscard]] static ExecStatus format_issue_label(
    ByteBuffer* out_buffer,
    const ConfigIssue* issue,
    bool icons
) {
    byte_buffer_clear(out_buffer);
    TRY(byte_buffer_append(out_buffer, severity_glyph(issue->severity, icons)));
    return langconf_issue_format(out_buffer, issue);
}

typedef struct {
    ByteBuffer* path;
    ByteBuffer* data;
    bool ok;
} FileCache;

/**
 * load path into cache unless it is already cached, ignoring unreadable files.
 */
[[nodiscard]] static ExecStatus ensure_cached_file(
    Arena* scratch,
    ByteSlice path,
    FileCache* cache
) {
    if (byte_buffer_length(cache->path) > 0U && slice_eq(byte_buffer_slice(cache->path), path)) {
        return STATUS_OK;
    }
    byte_buffer_clear(cache->path);
    byte_buffer_clear(cache->data);
    cache->ok = false;
    TRY(byte_buffer_append(cache->path, path));
    ArenaMark mark = arena_mark(scratch);
    ExecStatus read_st = fs_read_file(scratch, path, cache->data);
    arena_rewind(scratch, mark);
    if (read_st == STATUS_ERR_OOM) {
        return STATUS_ERR_OOM;
    }
    cache->ok = read_st == STATUS_OK;
    return STATUS_OK;
}

typedef struct {
    u64 label_off;
    u64 label_len;
    ByteSlice path;
    u64 byte_offset;
} PendingErrorItem;

/**
 * copy a formatted label into label_pool and append a PendingErrorItem entry.
 */
[[nodiscard]] static ExecStatus append_error_item(
    ByteBuffer* label_pool,
    ByteBuffer* pending_buf,
    ByteSlice label,
    ByteSlice path,
    u64 byte_offset
) {
    u64 start = byte_buffer_length(label_pool);
    TRY(byte_buffer_append(label_pool, label));
    PendingErrorItem item = {
        .label_off = start,
        .label_len = label.len,
        .path = path,
        .byte_offset = byte_offset,
    };
    ByteSlice raw = slice_from_parts(reinterpret_cast(const u8*, &item), sizeof(item));
    return byte_buffer_append(pending_buf, raw);
}

/**
 * materialize ConfigErrorItem records pointing into label_pool's final base.
 */
[[nodiscard]] static ExecStatus build_error_items(
    const ByteBuffer* pending_buf,
    const ByteBuffer* label_pool,
    ByteBuffer* out_items,
    u32 count
) {
    const PendingErrorItem* pending =
        reinterpret_cast(const PendingErrorItem*, byte_buffer_data(pending_buf));
    const u8* base = byte_buffer_data(label_pool);
    for (u32 index = 0U; index < count; index += 1U) {
        ByteSlice label = slice_empty();
        if (pending[index].label_len > 0U) {
            label = slice_from_parts(base + pending[index].label_off, pending[index].label_len);
        }
        ConfigErrorItem item = {
            .label = label,
            .path = pending[index].path,
            .byte_offset = pending[index].byte_offset,
        };
        ByteSlice raw = slice_from_parts(reinterpret_cast(const u8*, &item), sizeof(item));
        TRY(byte_buffer_append(out_items, raw));
    }
    return STATUS_OK;
}

typedef struct {
    ByteBuffer* label_pool;
    ByteBuffer* pending_buf;
    ByteBuffer* items_buf;
    ByteBuffer* label_buf;
    FileCache cache;
} ErrorCollector;

/**
 * collect formatted issue rows and an optional overflow row into collector.
 */
[[nodiscard]] static ExecStatus collect_error_items(
    ConfigPort port,
    Arena* scratch,
    ErrorCollector* collector,
    u32* out_total
) {
    const LangConf* conf = port.runtime.state.langconf_const(port.context);
    u32 count = langconf_issue_count(conf);
    bool icons = port.runtime.state.icons_enabled(port.context);
    for (u32 index = 0U; index < count; index += 1U) {
        ConfigIssue issue = langconf_issue_at(conf, index);
        u64 offset = 0ULL;
        bool has_pos = issue.line > 1U || issue.col > 1U;
        if (issue.path.len > 0U && has_pos) {
            TRY(ensure_cached_file(scratch, issue.path, &collector->cache));
            if (collector->cache.ok) {
                ByteSlice data = byte_buffer_slice(collector->cache.data);
                offset = jump_offset(data, issue.line, issue.col);
            }
        }
        TRY(format_issue_label(collector->label_buf, &issue, icons));
        TRY(append_error_item(
            collector->label_pool, collector->pending_buf, byte_buffer_slice(collector->label_buf),
            issue.path, offset
        ));
    }
    u32 total = count;
    u32 unlisted = langconf_unlisted_count(conf);
    if (unlisted > 0U) {
        ConfigText more = { 0 };
        text_append(&more, SLICE_LIT("... and "));
        text_append_u64(&more, unlisted);
        text_append(&more, SLICE_LIT(" more"));
        TRY(append_error_item(
            collector->label_pool, collector->pending_buf, text_slice(&more), slice_empty(), 0ULL
        ));
        total += 1U;
    }
    *out_total = total;
    return STATUS_OK;
}

/**
 * release every buffer owned by an ErrorCollector instance.
 */
static void collector_destroy(ErrorCollector* collector) {
    byte_buffer_destroy(collector->cache.path);
    byte_buffer_destroy(collector->cache.data);
    byte_buffer_destroy(collector->label_buf);
    byte_buffer_destroy(collector->items_buf);
    byte_buffer_destroy(collector->pending_buf);
    byte_buffer_destroy(collector->label_pool);
}

/**
 * allocate the scratch buffers required by an ErrorCollector instance.
 */
[[nodiscard]] static ExecStatus collector_init(Allocator allocator, ErrorCollector* collector) {
    *collector = (ErrorCollector){ 0 };
    TRY(byte_buffer_create(allocator, 0, &collector->cache.data));
    TRY(byte_buffer_create(allocator, 0, &collector->label_pool));
    TRY(byte_buffer_create(allocator, 0, &collector->pending_buf));
    TRY(byte_buffer_create(allocator, 0, &collector->items_buf));
    TRY(byte_buffer_create(allocator, 0, &collector->label_buf));
    return byte_buffer_create(allocator, 0, &collector->cache.path);
}

/**
 * open a location picker listing problems from the most recent config load.
 */
[[nodiscard]] ExecStatus config_show_errors(ConfigPort port, Arena* scratch) {
    assert(config_port_valid(port));
    assert(scratch != nullptr);
    const LangConf* conf = port.runtime.state.langconf_const(port.context);
    if (langconf_problem_count(conf) == 0U) {
        port.runtime.feedback.post_message(port.context, SLICE_LIT("no configuration errors"));
        return STATUS_OK;
    }
    ErrorCollector collector = { 0 };
    ExecStatus status = collector_init(langconf_allocator(conf), &collector);
    u32 total = 0U;
    if (status == STATUS_OK) {
        status = collect_error_items(port, scratch, &collector, &total);
    }
    if (status == STATUS_OK) {
        status = build_error_items(
            collector.pending_buf, collector.label_pool, collector.items_buf, total
        );
    }
    if (status == STATUS_OK) {
        const ConfigErrorItem* items =
            reinterpret_cast(const ConfigErrorItem*, byte_buffer_data(collector.items_buf));
        status = port.runtime.feedback.show_errors(port.context, items, total);
    }
    collector_destroy(&collector);
    return status;
}
