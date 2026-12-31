/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-30
 */
#include "grammar_cmd.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "msgbuf.h"
#include "workspace_internal.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"
#include "syntax/lex.h"

#include <assert.h>

static constexpr u32 LANGUAGE_ITEMS_MAX = 32;

typedef struct {
    GrammarId grammar_id;
    ByteSlice path;
    bool quiet_if_missing;
    bool report_warnings;
} CompileFileArgs;

/**
 * record a workspace status message for a grammar command failure.
 *
 * @param workspace active workspace receiving the message.
 * @param text null-terminated status message text.
 */
static void fail(Workspace* workspace, const char* text) {
    ws_set_message(workspace, text);
}

/**
 * append one null-terminated string to a heap buffer without its trailing nul.
 *
 * @param out_buf destination heap buffer.
 * @param value null-terminated source string.
 * @return execution status from appending the bytes.
 */
static ExecStatus append_text(ByteBuffer* out_buf, const char* value) {
    return byte_buffer_append(out_buf, slice_from_cstr(value));
}

/**
 * append one formatted language summary line to the languages report buffer.
 *
 * @param out_buf destination heap buffer.
 * @param name language identifier slice.
 * @param builtin true when a built-in lexer exists for the language.
 * @param catalog_entry true when a catalogued tree-sitter grammar exists.
 * @return execution status from appending the formatted line.
 */
static ExecStatus append_language_line(
    ByteBuffer* out_buf,
    ByteSlice name,
    bool builtin,
    bool catalog_entry
) {
    ExecStatus status = byte_buffer_append(out_buf, name);
    if (status != STATUS_OK) {
        return status;
    }
    status = append_text(out_buf, " - ");
    if (status != STATUS_OK) {
        return status;
    }
    if (builtin) {
        if (catalog_entry) {
            status = append_text(out_buf, "built-in lexer fallback; ");
        } else {
            status = append_text(out_buf, "built-in lexer");
        }
        if (status != STATUS_OK) {
            return status;
        }
    }
    if (!catalog_entry) {
        return byte_buffer_append(out_buf, SLICE_LIT("\n"));
    }
    if (grammar_supported()) {
        status = append_text(out_buf, "optional Tree-sitter grammar; run :grammar-install ");
    } else {
        status =
            append_text(out_buf, "optional Tree-sitter grammar disabled; run :grammar-install ");
    }
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_append(out_buf, name);
    if (status != STATUS_OK) {
        return status;
    }
    return byte_buffer_append(out_buf, SLICE_LIT("\n"));
}

/**
 * open a clean scratch buffer listing built-in lexers and catalogued grammars.
 *
 * @param workspace active workspace where the report buffer is created and focused.
 * @return success or a recoverable allocation or buffer-edit failure.
 */
[[nodiscard]] ExecStatus gcmd_languages(Workspace* workspace) {
    assert(workspace != nullptr);
    ByteBuffer* text = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &text));
    ExecStatus status = append_text(text, "Built-in lexers and optional grammars\n\n");
    for (u32 index = 0; index < lexer_selectable_count(); index += 1U) {
        if (status != STATUS_OK) {
            break;
        }
        ByteSlice name = lexer_name(lexer_selectable(index));
        bool catalog_entry = grammar_catalog_find(name) != nullptr;
        status = append_language_line(text, name, true, catalog_entry);
    }
    for (u32 index = 0; index < grammar_catalog_count(); index += 1U) {
        if (status != STATUS_OK) {
            break;
        }
        ByteSlice name = slice_from_cstr(grammar_catalog_at(index)->name);
        LexerKind kind = LEXER_PLAIN;
        if (!lexer_from_name(name, &kind)) {
            status = append_language_line(text, name, false, true);
        }
    }
    if (status == STATUS_OK && !grammar_supported()) {
        status = append_text(text, "\nTree-sitter support was disabled in this build.\n");
    }
    BufferId buffer_id = BUFFER_NULL;
    bool buffer_created = false;
    if (status == STATUS_OK) {
        status = ws_new_scratch(workspace, &buffer_id);
        buffer_created = status == STATUS_OK;
    }
    if (status == STATUS_OK) {
        BufferApplySpec spec = { .text = byte_buffer_slice(text) };
        status = buffer_apply_edit(ws_buffer(workspace, buffer_id)->buf, spec, nullptr);
        if (status == STATUS_OK) {
            buffer_mark_saved(ws_buffer(workspace, buffer_id)->buf);
        }
    }
    byte_buffer_destroy(text);
    if (status == STATUS_OK) {
        status = ws_bind_buffer(workspace, session_focus(workspace->session), buffer_id);
    }
    if (status != STATUS_OK && buffer_created) {
        ExecStatus close_status = ws_close_buffer(workspace, buffer_id, true);
        if (close_status != STATUS_OK) {
            return close_status;
        }
    }
    return status;
}

/**
 * map a rule keyword token to its grammar rule kind.
 *
 * @param word token slice to classify.
 * @param out_kind output receiving the matched rule kind.
 * @return true when word matches ext, name, or shebang.
 */
static bool keyword_kind(ByteSlice word, GrammarRuleKind* out_kind) {
    if (slice_eq(word, slice_from_cstr("ext"))) {
        *out_kind = GRAMMAR_RULE_EXT;
        return true;
    }
    if (slice_eq(word, slice_from_cstr("name"))) {
        *out_kind = GRAMMAR_RULE_NAME;
        return true;
    }
    if (slice_eq(word, slice_from_cstr("shebang"))) {
        *out_kind = GRAMMAR_RULE_SHEBANG;
        return true;
    }
    return false;
}

/**
 * register parsed matching rules on a grammar and surface user-facing errors.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param grammar_id target language identifier.
 * @param kind rule category to assign.
 * @param items array of rule value slices.
 * @param count number of entries in items.
 * @return execution status from grammar_set_rules.
 */
static ExecStatus apply_rules(
    Workspace* workspace,
    GrammarId grammar_id,
    GrammarRuleKind kind,
    const ByteSlice* items,
    u32 count
) {
    ExecStatus status = grammar_set_rules(workspace->grammars, grammar_id, kind, items, count);
    if (status == STATUS_ERR_INVALID) {
        fail(workspace, "language: empty or overlong ext, name or shebang value");
    } else if (status == STATUS_ERR_OVERFLOW) {
        fail(workspace, "language: too many ext, name and shebang rules");
    }
    return status;
}

/**
 * declare a user-configured language and its file matching rules.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param args tokenized command arguments after the command name.
 * @param argc number of entries in args.
 * @return success, invalid on bad usage or syntax, or an allocation error.
 */
[[nodiscard]] ExecStatus gcmd_language(Workspace* workspace, const ByteSlice* args, u32 argc) {
    assert(workspace != nullptr);
    if (argc < 1U) {
        fail(
            workspace, "usage: language <name> ext <ext...> [name <file...>] [shebang <interp...>]"
        );
        return STATUS_ERR_INVALID;
    }
    if (!grammar_name_valid(args[0])) {
        fail(workspace, "language: name must be 1-32 letters, digits, '-' or '_'");
        return STATUS_ERR_INVALID;
    }
    ByteSlice items[LANGUAGE_ITEMS_MAX];
    GrammarId grammar_id = GRAMMAR_NULL;
    ExecStatus status = grammar_declare(workspace->grammars, args[0], &grammar_id);
    if (status == STATUS_ERR_OVERFLOW) {
        fail(workspace, "language: too many languages");
    }
    if (status != STATUS_OK) {
        return status;
    }
    u32 cursor = 1;
    while (cursor < argc) {
        GrammarRuleKind kind = GRAMMAR_RULE_EXT;
        if (!keyword_kind(args[cursor], &kind)) {
            fail(workspace, "language: expected ext, name or shebang");
            return STATUS_ERR_INVALID;
        }
        cursor += 1U;
        u32 count = 0;
        GrammarRuleKind next = GRAMMAR_RULE_EXT;
        while (cursor < argc && !keyword_kind(args[cursor], &next)) {
            ByteSlice item = args[cursor];
            if (kind == GRAMMAR_RULE_EXT && item.len > 0) {
                if (item.ptr[0] == '.') {
                    item = slice_drop(item, 1);
                }
            }
            items[count] = item;
            count += 1U;
            cursor += 1U;
        }
        if (count == 0) {
            fail(workspace, "language: keyword without values");
            return STATUS_ERR_INVALID;
        }
        status = apply_rules(workspace, grammar_id, kind, items, count);
        if (status != STATUS_OK) {
            if (status == STATUS_ERR_OOM) {
                return status;
            }
            return STATUS_ERR_INVALID;
        }
    }
    return ws_redetect_syntax(workspace);
}

/**
 * return a short label describing a tree-sitter query error kind.
 *
 * @param kind query error classification.
 * @return static byte slice describing the query error.
 */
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

/**
 * initialize a formatted message buffer with a command verb and language prefix.
 *
 * @param out_msg destination message buffer.
 * @param verb null-terminated command prefix.
 * @param lang_name target language name slice.
 */
static void start_message(MsgBuf* out_msg, const char* verb, ByteSlice lang_name) {
    *out_msg = (MsgBuf){ 0 };
    msgbuf_append(out_msg, slice_from_cstr(verb));
    msgbuf_append(out_msg, slice_from_cstr(" "));
    msgbuf_append(out_msg, lang_name);
    msgbuf_append(out_msg, slice_from_cstr(": "));
}

/**
 * append a C symbol suffix converting hyphens in a language name to underscores.
 *
 * @param out_msg destination message buffer.
 * @param lang_name language name slice.
 */
static void append_symbol_name(MsgBuf* out_msg, ByteSlice lang_name) {
    msgbuf_append(out_msg, slice_from_cstr("missing symbol tree_sitter_"));
    for (u64 index = 0; index < lang_name.len; index += 1U) {
        u8 byte = lang_name.ptr[index];
        if (byte == '-') {
            byte = static_cast(u8, '_');
        }
        msgbuf_append(out_msg, slice_from_parts(&byte, 1));
    }
}

/**
 * format and publish a grammar or query failure report as the workspace status message.
 *
 * @param workspace active workspace receiving the message.
 * @param verb null-terminated command prefix.
 * @param lang_name target language name slice.
 * @param path file path associated with the operation.
 * @param report grammar error details.
 */
static void report_failure(
    Workspace* workspace,
    const char* verb,
    ByteSlice lang_name,
    ByteSlice path,
    const GrammarReport* report
) {
    MsgBuf message = { 0 };
    start_message(&message, verb, lang_name);
    switch (report->error) {
    case GRAMMAR_OK:
        return;
    case GRAMMAR_ERR_UNSUPPORTED:
        message = (MsgBuf){ 0 };
        msgbuf_append(&message, slice_from_cstr("tree-sitter support not built"));
        break;
    case GRAMMAR_ERR_ALREADY_LOADED:
        msgbuf_append(&message, slice_from_cstr("grammar already loaded"));
        break;
    case GRAMMAR_ERR_NOT_LOADED:
        msgbuf_append(&message, slice_from_cstr("no grammar loaded for this language"));
        break;
    case GRAMMAR_ERR_MISSING_FILE:
        msgbuf_append(&message, slice_from_cstr("no such file "));
        msgbuf_append(&message, path);
        break;
    case GRAMMAR_ERR_LOADER:
        msgbuf_append(&message, slice_from_parts(report->loader.text, report->loader.len));
        break;
    case GRAMMAR_ERR_SYMBOL:
        append_symbol_name(&message, lang_name);
        break;
    case GRAMMAR_ERR_ABI:
        msgbuf_append(&message, slice_from_cstr("ABI version "));
        msgbuf_append_u64(&message, report->abi);
        msgbuf_append(&message, slice_from_cstr(" outside supported "));
        msgbuf_append_u64(&message, report->abi_min);
        msgbuf_append(&message, slice_from_cstr(".."));
        msgbuf_append_u64(&message, report->abi_max);
        break;
    case GRAMMAR_ERR_QUERY:
        msgbuf_append(&message, query_kind_name(report->query_kind));
        msgbuf_append(&message, slice_from_cstr(" at offset "));
        msgbuf_append_u64(&message, report->query_offset);
        msgbuf_append(&message, slice_from_cstr(" (line "));
        msgbuf_append_u64(&message, report->query_line);
        msgbuf_append(&message, slice_from_cstr(", column "));
        msgbuf_append_u64(&message, report->query_column);
        msgbuf_append(&message, slice_from_cstr(")"));
        break;
    case GRAMMAR_ERR_UNREADABLE:
        msgbuf_append(&message, slice_from_cstr("cannot read "));
        msgbuf_append(&message, path);
        break;
    }
    msgbuf_publish(workspace, &message);
}

/**
 * publish a warning message when highlight query compilation skipped unsupported predicates.
 *
 * @param workspace active workspace receiving the warning.
 * @param lang_name target language name slice.
 * @param report grammar report carrying ignored-pattern counts.
 */
static void report_ignored(Workspace* workspace, ByteSlice lang_name, const GrammarReport* report) {
    if (report->ignored_patterns == 0) {
        return;
    }
    MsgBuf message = { 0 };
    start_message(&message, "highlights", lang_name);
    msgbuf_append_u64(&message, report->ignored_patterns);
    msgbuf_append(&message, slice_from_cstr(" pattern(s) ignored: unsupported #"));
    msgbuf_append(&message, slice_from_parts(report->ignored_name, report->ignored_name_len));
    msgbuf_publish(workspace, &message);
}

/**
 * look up a declared language identifier by name or report an unknown-language error.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param name language identifier slice.
 * @param out_id output receiving the resolved grammar identifier.
 * @return success or STATUS_ERR_INVALID when undeclared.
 */
static ExecStatus find_lang(Workspace* workspace, ByteSlice name, GrammarId* out_id) {
    *out_id = grammar_find(workspace->grammars, name);
    if (grammar_id_is_null(*out_id)) {
        fail(workspace, "unknown language: declare it with 'language' first");
        return STATUS_ERR_INVALID;
    }
    return STATUS_OK;
}

/**
 * expand a path with optional leading tilde into a heap buffer.
 *
 * @param workspace active workspace for error reporting.
 * @param path raw input path slice.
 * @param out_path destination heap buffer receiving the expanded path.
 * @return success, invalid when empty or HOME is unset, or an allocation error.
 */
static ExecStatus expand_path(Workspace* workspace, ByteSlice path, ByteBuffer* out_path) {
    if (path.len == 0) {
        fail(workspace, "empty path");
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* tmp = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &tmp));
    ExecStatus status = fs_expand_home(path, tmp);
    if (status == STATUS_OK) {
        byte_buffer_clear(out_path);
        status = byte_buffer_append(out_path, byte_buffer_slice(tmp));
    }
    byte_buffer_destroy(tmp);
    if (status == STATUS_ERR_NOT_FOUND) {
        fail(workspace, "cannot expand ~: HOME is not set");
        return STATUS_ERR_INVALID;
    }
    return status;
}

/**
 * read and compile a highlight query file for a loaded grammar.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param scratch scratch arena for reading and compiling the query.
 * @param args target language, query path, missing-file policy, and warning policy.
 * @return success, invalid on read or query error, or an allocation error.
 */
static ExecStatus compile_file(Workspace* workspace, Arena* scratch, const CompileFileArgs* args) {
    ByteSlice lang_name = grammar_lang_name(workspace->grammars, args->grammar_id);
    ByteBuffer* data = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &data));
    ExecStatus status = fs_read_file(scratch, args->path, data);
    if (status != STATUS_OK) {
        byte_buffer_destroy(data);
        if (status == STATUS_ERR_OOM) {
            return status;
        }
        if (status == STATUS_ERR_NOT_FOUND && args->quiet_if_missing) {
            return STATUS_OK;
        }
        GrammarReport report = { .error = GRAMMAR_ERR_UNREADABLE };
        if (status == STATUS_ERR_NOT_FOUND) {
            report.error = GRAMMAR_ERR_MISSING_FILE;
        }
        report_failure(workspace, "highlights", lang_name, args->path, &report);
        return STATUS_ERR_INVALID;
    }
    GrammarReport report = { 0 };
    status = grammar_load_highlights(
        workspace->grammars, args->grammar_id, byte_buffer_slice(data), &report
    );
    byte_buffer_destroy(data);
    if (status == STATUS_ERR_INVALID) {
        report_failure(workspace, "highlights", lang_name, args->path, &report);
        return STATUS_ERR_INVALID;
    }
    if (status == STATUS_OK && args->report_warnings) {
        report_ignored(workspace, lang_name, &report);
    }
    return status;
}

/**
 * load default config-directory highlights for a language if present.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param scratch scratch arena for reading and compiling the query.
 * @param grammar_id target language identifier.
 * @param report_warnings true to publish ignored-pattern warnings.
 * @return success, invalid on query error, or an allocation error.
 */
static ExecStatus load_default_highlights(
    Workspace* workspace,
    Arena* scratch,
    GrammarId grammar_id,
    bool report_warnings
) {
    ByteBuffer* path = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &path));
    ExecStatus status = fs_config_dir(path);
    if (status == STATUS_ERR_NOT_FOUND) {
        byte_buffer_destroy(path);
        return STATUS_OK;
    }
    if (status == STATUS_OK) {
        ByteSlice name = grammar_lang_name(workspace->grammars, grammar_id);
        status = byte_buffer_append(path, SLICE_LIT("queries/"));
        if (status == STATUS_OK) {
            status = byte_buffer_append(path, name);
        }
        if (status == STATUS_OK) {
            status = byte_buffer_append(path, SLICE_LIT("/highlights.scm"));
        }
    }
    if (status == STATUS_OK) {
        CompileFileArgs file_args = {
            .grammar_id = grammar_id,
            .path = byte_buffer_slice(path),
            .quiet_if_missing = true,
            .report_warnings = report_warnings,
        };
        status = compile_file(workspace, scratch, &file_args);
    }
    byte_buffer_destroy(path);
    return status;
}

/**
 * resolve and compile highlights for a language from explicit or fallback paths.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param scratch scratch arena for reading and compiling the query.
 * @param load_spec grammar identifier, fallback query path, and warning flag.
 * @param use_config_default true to fall back to the config directory query path.
 * @return success, invalid on query error, or an allocation error.
 */
static ExecStatus load_highlights_for(
    Workspace* workspace,
    Arena* scratch,
    const GrammarLoadSpec* load_spec,
    bool use_config_default
) {
    ByteSlice explicit_path =
        grammar_lang_highlights_path(workspace->grammars, load_spec->grammar_id);
    if (explicit_path.len > 0) {
        CompileFileArgs file_args = {
            .grammar_id = load_spec->grammar_id,
            .path = explicit_path,
            .quiet_if_missing = false,
            .report_warnings = load_spec->report_warnings,
        };
        return compile_file(workspace, scratch, &file_args);
    }
    if (use_config_default) {
        return load_default_highlights(
            workspace, scratch, load_spec->grammar_id, load_spec->report_warnings
        );
    }
    if (load_spec->default_hl_path.len > 0) {
        CompileFileArgs file_args = {
            .grammar_id = load_spec->grammar_id,
            .path = load_spec->default_hl_path,
            .quiet_if_missing = true,
            .report_warnings = load_spec->report_warnings,
        };
        return compile_file(workspace, scratch, &file_args);
    }
    return STATUS_OK;
}

/**
 * prepend "./" to a bare relative shared-library path so dlopen avoids system search.
 *
 * @param path heap buffer holding the expanded library path.
 * @return success or an allocation error.
 */
static ExecStatus ensure_relative_prefix(Allocator allocator, ByteBuffer** path) {
    const u64 path_len = byte_buffer_length(*path);
    if (path_len == 0) {
        return STATUS_OK;
    }
    const u8 first = byte_buffer_data(*path)[0];
    if (first == '/' || first == '.') {
        return STATUS_OK;
    }
    ByteBuffer* prefixed = nullptr;
    TRY(byte_buffer_create(allocator, 0, &prefixed));
    ExecStatus status = byte_buffer_append(prefixed, SLICE_LIT("./"));
    if (status == STATUS_OK) {
        status = byte_buffer_append(prefixed, byte_buffer_slice(*path));
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(prefixed);
        return status;
    }
    byte_buffer_destroy(*path);
    *path = prefixed;
    return STATUS_OK;
}

/**
 * load a compiled tree-sitter shared library and default highlights for a language.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param scratch scratch arena for file reads and compilation temporaries.
 * @param args two-element argument slice giving language name and library path.
 * @param argc number of entries in args.
 * @return success, invalid on usage or load error, or an allocation error.
 */
[[nodiscard]] ExecStatus gcmd_grammar(
    Workspace* workspace,
    Arena* scratch,
    const ByteSlice* args,
    u32 argc
) {
    assert(workspace != nullptr);
    if (argc != 2U) {
        fail(workspace, "usage: grammar <lang> <path-to-.so>");
        return STATUS_ERR_INVALID;
    }
    if (!grammar_supported()) {
        fail(workspace, "tree-sitter support not built");
        return STATUS_ERR_INVALID;
    }
    GrammarId grammar_id = GRAMMAR_NULL;
    ExecStatus status = find_lang(workspace, args[0], &grammar_id);
    if (status != STATUS_OK) {
        return status;
    }
    ByteBuffer* path = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &path));
    status = expand_path(workspace, args[1], path);
    if (status == STATUS_OK) {
        status = ensure_relative_prefix(workspace->allocator, &path);
    }
    GrammarReport report = { 0 };
    ByteSlice full = byte_buffer_slice(path);
    if (status == STATUS_OK) {
        status = grammar_load_library(workspace->grammars, grammar_id, scratch, full, &report);
        if (status == STATUS_ERR_INVALID) {
            report_failure(workspace, "grammar", args[0], full, &report);
        }
    }
    byte_buffer_destroy(path);
    if (status != STATUS_OK) {
        return status;
    }
    GrammarLoadSpec load_spec = {
        .grammar_id = grammar_id,
        .default_hl_path = slice_empty(),
        .report_warnings = true,
    };
    status = load_highlights_for(workspace, scratch, &load_spec, true);
    if (status != STATUS_OK && status != STATUS_ERR_INVALID) {
        return status;
    }
    ExecStatus detect_status = ws_redetect_syntax(workspace);
    if (detect_status != STATUS_OK) {
        return detect_status;
    }
    return status;
}

/**
 * configure and optionally compile custom highlight queries for a language.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param scratch scratch arena for reading and compiling highlight queries.
 * @param args two-element argument slice giving language name and query path.
 * @param argc number of entries in args.
 * @return success, invalid on usage or query error, or an allocation error.
 */
[[nodiscard]] ExecStatus gcmd_highlights(
    Workspace* workspace,
    Arena* scratch,
    const ByteSlice* args,
    u32 argc
) {
    assert(workspace != nullptr);
    if (argc != 2U) {
        fail(workspace, "usage: highlights <lang> <path>");
        return STATUS_ERR_INVALID;
    }
    if (!grammar_supported()) {
        fail(workspace, "tree-sitter support not built");
        return STATUS_ERR_INVALID;
    }
    GrammarId grammar_id = GRAMMAR_NULL;
    ExecStatus status = find_lang(workspace, args[0], &grammar_id);
    if (status != STATUS_OK) {
        return status;
    }
    ByteBuffer* path = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &path));
    status = expand_path(workspace, args[1], path);
    if (status == STATUS_OK) {
        status =
            grammar_set_highlights_path(workspace->grammars, grammar_id, byte_buffer_slice(path));
    }
    if (status == STATUS_OK && grammar_lang_is_loaded(workspace->grammars, grammar_id)) {
        CompileFileArgs file_args = {
            .grammar_id = grammar_id,
            .path = byte_buffer_slice(path),
            .quiet_if_missing = false,
            .report_warnings = true,
        };
        status = compile_file(workspace, scratch, &file_args);
    }
    byte_buffer_destroy(path);
    return status;
}

/**
 * apply extension and shebang matching rules from a catalog spec when unset.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param grammar_id target language identifier in the workspace registry.
 * @param spec catalog specification supplying default extension and shebang rules.
 * @return success or an error from rule registration.
 */
[[nodiscard]] ExecStatus gcmd_apply_spec(
    Workspace* workspace,
    GrammarId grammar_id,
    const GrammarSpec* spec
) {
    assert(workspace != nullptr);
    assert(spec != nullptr);
    ByteSlice items[LANGUAGE_ITEMS_MAX];
    if (spec->ext_count > 0) {
        if (!grammar_has_rules(workspace->grammars, grammar_id, GRAMMAR_RULE_EXT)) {
            u32 count = min_u32(spec->ext_count, LANGUAGE_ITEMS_MAX);
            for (u32 index = 0; index < count; index += 1U) {
                items[index] = slice_from_cstr(spec->exts[index]);
            }
            ExecStatus status = grammar_set_catalog_rules(
                workspace->grammars, grammar_id, GRAMMAR_RULE_EXT, items, count
            );
            if (status != STATUS_OK) {
                return status;
            }
        }
    }
    if (spec->shebang_count > 0) {
        if (!grammar_has_rules(workspace->grammars, grammar_id, GRAMMAR_RULE_SHEBANG)) {
            u32 count = min_u32(spec->shebang_count, LANGUAGE_ITEMS_MAX);
            for (u32 index = 0; index < count; index += 1U) {
                items[index] = slice_from_cstr(spec->shebangs[index]);
            }
            return grammar_set_catalog_rules(
                workspace->grammars, grammar_id, GRAMMAR_RULE_SHEBANG, items, count
            );
        }
    }
    return STATUS_OK;
}

/**
 * load an installed grammar shared library and its configured or default highlights.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param scratch scratch arena for reading and compiling highlight queries.
 * @param load_spec grammar identifier, shared library path, fallback query path, and warning flag.
 * @return success, invalid on load or query error, or an allocation error.
 */
[[nodiscard]] ExecStatus gcmd_load_installed_spec(
    Workspace* workspace,
    Arena* scratch,
    const GrammarLoadSpec* load_spec
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    assert(load_spec != nullptr);
    GrammarReport report = { 0 };
    ExecStatus status = grammar_load_library(
        workspace->grammars, load_spec->grammar_id, scratch, load_spec->so_path, &report
    );
    if (status == STATUS_ERR_INVALID) {
        report_failure(
            workspace, "grammar", grammar_lang_name(workspace->grammars, load_spec->grammar_id),
            load_spec->so_path, &report
        );
    }
    if (status != STATUS_OK) {
        return status;
    }
    return load_highlights_for(workspace, scratch, load_spec, false);
}
