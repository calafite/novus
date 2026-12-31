/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-30
 */
#include "buffer/buffer.h"
#include "buffer_test_internal.h"
#include "config/config.h"
#include "config/langconf.h"
#include "config/toml_doc.h"
#include "config_bridge.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "editor_test_util.h"
#include "ex.h"
#include "filter.h"
#include "grammar/grammar.h"
#include "keymap.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "picker.h"
#include "selection/selection.h"
#include "syntax/language_defaults.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

constexpr u64 GUARD_NS = 15ULL * 1000000000ULL;
constexpr i32 PUMP_MS = 10;
constexpr u32 POLL_CAP = LSP_POLL_CAP + 3U * FILTER_JOBS_MAX;

static char g_fake_path[1024];

typedef struct {
    Fx fx;
    char dir[256];
    char toml[300];
    char rc[300];
    char log[300];
    char doc[300];
    char ctl[300];
} T;

/**
 * write null-terminated text to a file path.
 *
 * @param path destination file path
 * @param text null-terminated contents to write
 */
static void write_file(const char* path, const char* text) {
    FILE* file = fopen(path, "wb");
    TEST_ASSERT(file != nullptr);
    static_cast(void, fwrite(text, 1, strlen(text), file));
    static_cast(void, fclose(file));
}

/**
 * read a file into an initialized byte buffer.
 *
 * @param path source file path
 * @param out destination byte buffer cleared before reading
 */
static void read_file(const char* path, ByteBuffer* out) {
    byte_buffer_clear(out);
    FILE* file = fopen(path, "rb");
    if (file == nullptr) {
        return;
    }
    u8 chunk[4096];
    usize bytes_read = 0;
    while ((bytes_read = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        TEST_ASSERT(byte_buffer_append(out, slice_from_parts(chunk, bytes_read)) == STATUS_OK);
    }
    static_cast(void, fclose(file));
}

/**
 * check whether a file contents exactly equal expected text.
 *
 * @param path file path to read
 * @param expect expected null-terminated content
 * @return true when file bytes match expect
 */
static bool file_is(const char* path, const char* expect) {
    ByteBuffer* data = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &data) == STATUS_OK);
    read_file(path, data);
    bool same = slice_eq(byte_buffer_slice(data), slice_from_cstr(expect));
    byte_buffer_destroy(data);
    return same;
}

/**
 * count occurrences of a substring within a file.
 *
 * @param path file path to scan
 * @param needle null-terminated substring to count
 * @return number of matching positions
 */
static u64 count_sub(const char* path, const char* needle) {
    ByteBuffer* data = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &data) == STATUS_OK);
    read_file(path, data);
    const u8* buf = byte_buffer_data(data);
    u64 len = byte_buffer_length(data);
    u64 found = 0;
    u64 needle_len = strlen(needle);
    for (u64 index = 0; index + needle_len <= len; index += 1U) {
        if (memcmp(buf + index, needle, needle_len) == 0) {
            found += 1U;
        }
    }
    byte_buffer_destroy(data);
    return found;
}

/**
 * check whether the workspace status message contains a substring.
 *
 * @param env test fixture state
 * @param needle null-terminated substring to find
 * @return true when needle occurs in the message log
 */
static bool message_has(const T* env, const char* needle) {
    ByteSlice msg =
        slice_from_parts(env->fx.ws->msg_log->message, env->fx.ws->msg_log->message_len);
    ByteSlice want = slice_from_cstr(needle);
    for (u64 index = 0; index + want.len <= msg.len; index += 1U) {
        if (slice_eq(slice_sub(msg, index, index + want.len), want)) {
            return true;
        }
    }
    return false;
}

/**
 * wait once for editor, lsp, and format-on-save descriptors and service them.
 *
 * @param env test fixture state
 */
static void pump(T* env) {
    PollEntry fds[POLL_CAP];
    u32 editor_count = editor_poll_fds(env->fx.ws, fds, POLL_CAP);
    u32 count = editor_count;
    count += lsp_poll_fds(env->fx.ws->lsp, fds + count, POLL_CAP - count);
    i32 timeout = PUMP_MS;
    i32 fmt = config_format_timeout_ms(config_bridge_port(env->fx.ws), fs_monotonic_ns());
    if (fmt >= 0 && fmt < timeout) {
        timeout = fmt;
    }
    bool expired = false;
    TEST_ASSERT(poll_wait(fds, count, timeout, &expired) == STATUS_OK);
    bool changed = false;
    TEST_ASSERT(editor_handle_poll(env->fx.ws, fds, editor_count, &changed) == STATUS_OK);
    TEST_ASSERT(lsp_handle_poll(env->fx.ws->lsp, &changed) == STATUS_OK);
    arena_reset(env->fx.frame);
    TEST_ASSERT(
        config_format_service(config_bridge_port(env->fx.ws), env->fx.frame, fs_monotonic_ns())
        == STATUS_OK
    );
}

#define WAIT_UNTIL(env, cond) \
    do { \
        u64 wait_start_ = fs_monotonic_ns(); \
        while (!(cond)) { \
            if (fs_monotonic_ns() - wait_start_ >= GUARD_NS) { \
                fprintf( \
                    stderr, "message: %.*s\n", \
                    static_cast(int, (env)->fx.ws->msg_log->message_len), \
                    reinterpret_cast(const char*, (env)->fx.ws->msg_log->message) \
                ); \
                test_fail_at(__FILE__, static_cast(u32, __LINE__), "timed out: " #cond); \
            } \
            pump(env); \
        } \
    } while (0)

/**
 * execute an ex command line against the fixture workspace.
 *
 * @param env test fixture state
 * @param line null-terminated ex command line
 * @return execution status
 */
static ExecStatus ex(T* env, const char* line) {
    arena_reset(env->fx.frame);
    return ex_exec_line(env->fx.ws, env->fx.frame, slice_from_cstr(line));
}

/**
 * execute a single-argument ex command and assert success.
 *
 * @param env test fixture state
 * @param command ex command verb
 * @param argument command argument text
 */
static void ex_cmd(T* env, const char* command, const char* argument) {
    char line[2048];
    i32 written = snprintf(line, sizeof(line), "%s %s", command, argument);
    TEST_ASSERT(written > 0 && static_cast(usize, written) < sizeof(line));
    TEST_ASSERT(ex(env, line) == STATUS_OK);
}

/**
 * join a relative filename onto the fixture temp directory.
 *
 * @param env test fixture state
 * @param out destination path buffer
 * @param capacity buffer capacity in bytes
 * @param name relative filename
 */
static void path_in(T* env, char* out, usize capacity, const char* name) {
    i32 written = snprintf(out, capacity, "%s/%s", env->dir, name);
    TEST_ASSERT(written > 0 && static_cast(usize, written) < capacity);
}

/**
 * load languages.toml and rc files with explicit skip flags.
 *
 * @param env test fixture state
 * @param skip_rc true to skip loading rc
 * @param skip_languages true to skip loading languages.toml
 * @return config load status
 */
static ExecStatus load_flags(T* env, bool skip_rc, bool skip_languages) {
    arena_reset(env->fx.frame);
    ConfigLoadSpec spec = {
        .languages_path = slice_from_cstr(env->toml),
        .rc_path = slice_from_cstr(env->rc),
        .skip_rc = skip_rc,
        .skip_languages = skip_languages,
    };
    return config_load(config_bridge_port(env->fx.ws), env->fx.frame, &spec);
}

/**
 * load languages.toml and rc files with matching skip flags.
 *
 * @param env test fixture state
 * @param skip true to skip both config files
 * @return config load status
 */
static ExecStatus load(T* env, bool skip) {
    return load_flags(env, skip, skip);
}

/**
 * initialize a temp directory with languages.toml and rc files and load them.
 *
 * @param env test fixture state to initialize
 * @param toml languages.toml contents
 * @param rc rc file contents
 */
static void t_init(T* env, const char* toml, const char* rc) {
    *env = (T){ 0 };
    char tmpl[] = "/tmp/novus_lang_XXXXXX";
    TEST_ASSERT(mkdtemp(tmpl) != nullptr);
    TEST_ASSERT(strlen(tmpl) < sizeof(env->dir));
    strcpy(env->dir, tmpl);
    path_in(env, env->toml, sizeof(env->toml), "languages.toml");
    path_in(env, env->rc, sizeof(env->rc), "rc");
    path_in(env, env->log, sizeof(env->log), "log");
    path_in(env, env->doc, sizeof(env->doc), "doc");
    path_in(env, env->ctl, sizeof(env->ctl), "ctl");
    char mk[400];
    test_fmt(mk, sizeof(mk), "mkdir -p '%s/resp'", env->dir);
    TEST_ASSERT(system(mk) == 0);
    write_file(env->toml, toml);
    write_file(env->rc, rc);
    fx_init_sized(&env->fx, "", 8, 120);
    TEST_ASSERT(load(env, false) == STATUS_OK);
}

/**
 * shut down lsp servers, destroy the editor fixture, and remove the temp directory.
 *
 * @param env test fixture state to tear down
 */
static void t_destroy(T* env) {
    lsp_shutdown_all(env->fx.ws->lsp, 500);
    fx_destroy(&env->fx);
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", env->dir);
    TEST_ASSERT(system(cmd) == 0);
}

/**
 * write a fixture file inside the temp directory and open it in the editor.
 *
 * @param env test fixture state
 * @param name relative filename
 * @param content initial file contents
 */
static void t_open(T* env, const char* name, const char* content) {
    char path[400];
    path_in(env, path, sizeof(path), name);
    write_file(path, content);
    ex_cmd(env, "e", path);
    fx_view(&env->fx)->cfg.show_line_numbers = false;
    fx_view(&env->fx)->cfg.wordwrap = false;
}

/**
 * look up a parsed language entry by name.
 *
 * @param env test fixture state
 * @param name language identifier
 * @return matching entry pointer or nullptr
 */
static const LangEntry* entry(T* env, const char* name) {
    return langconf_find(env->fx.ws->langconf, slice_from_cstr(name));
}

/**
 * check whether formatted langconf errors contain a substring.
 *
 * @param env test fixture state
 * @param needle null-terminated substring to find
 * @return true when needle occurs in the error text
 */
static bool errors_have(T* env, const char* needle) {
    ByteSlice all = langconf_errors(env->fx.ws->langconf);
    ByteSlice want = slice_from_cstr(needle);
    for (u64 index = 0; index + want.len <= all.len; index += 1U) {
        if (slice_eq(slice_sub(all, index, index + want.len), want)) {
            return true;
        }
    }
    return false;
}

/**
 * check whether a byte slice equals a null-terminated string.
 *
 * @param got slice to test
 * @param want expected null-terminated string
 * @return true when equal
 */
static bool slice_is(ByteSlice got, const char* want) {
    return slice_eq(got, slice_from_cstr(want));
}

/**
 * verify the full languages.toml schema parses into langconf, grammar, and lsp state.
 */
static void test_schema_parses(void) {
    T env = { 0 };
    t_init(
        &env,
        "[language_server.fake]\n"
        "command = \"srv\"\n"
        "args = [\"--stdio\", \"it's\"]\n"
        "[language_server.fake.config]\n"
        "level = 3\n"
        "[[language]]\n"
        "name = \"zlang\"\n"
        "extensions = [\".zz\", \"zy\"]\n"
        "filenames = [\"Zfile\"]\n"
        "shebangs = [\"zrun\"]\n"
        "roots = [\"z.toml\"]\n"
        "comment = \"//\"\n"
        "indent = { tab_width = 2, unit = \"  \" }\n"
        "language_servers = [\"fake\"]\n"
        "formatter = { command = \"fmt\", args = [\"-w\"] }\n"
        "format_on_save = true\n",
        ""
    );
    TEST_ASSERT(langconf_error_count(env.fx.ws->langconf) == 0);
    const LangEntry* lang = entry(&env, "zlang");
    TEST_ASSERT(lang != nullptr);
    ByteSlice comment = langconf_entry_comment(lang);
    TEST_ASSERT(comment.len == 2 && memcmp(comment.ptr, "//", 2) == 0);
    LangIndent indent = langconf_entry_indent(lang);
    TEST_ASSERT(indent.set && indent.tab_width == 2 && indent.unit_len == 2);
    TEST_ASSERT(indent.expandtab);
    TEST_ASSERT(langconf_autosave(lang));
    TEST_ASSERT(slice_eq(langconf_entry_formatter(lang), slice_from_cstr("'fmt' '-w'")));
    const LangServerDef* def = langconf_server_find(env.fx.ws->langconf, slice_from_cstr("fake"));
    TEST_ASSERT(def != nullptr);
    TEST_ASSERT(
        slice_eq(langconf_server_command(def), slice_from_cstr("'srv' '--stdio' 'it'\\''s'"))
    );
    TEST_ASSERT(slice_eq(langconf_server_json(def), slice_from_cstr("{\"level\":3}")));
    const GrammarRegistry* reg = env.fx.ws->grammars;
    TEST_ASSERT(
        !grammar_id_is_null(grammar_detect_declared(reg, slice_from_cstr("/x/a.zz"), slice_empty()))
    );
    TEST_ASSERT(
        !grammar_id_is_null(grammar_detect_declared(reg, slice_from_cstr("/x/a.zy"), slice_empty()))
    );
    TEST_ASSERT(!grammar_id_is_null(
        grammar_detect_declared(reg, slice_from_cstr("/x/Zfile"), slice_empty())
    ));
    TEST_ASSERT(!grammar_id_is_null(grammar_detect_declared(
        reg, slice_from_cstr("/x/q"), slice_from_cstr("#!/usr/bin/env zrun")
    )));
    u32 cfg = lsp_config_find(env.fx.ws->lsp, slice_from_cstr("zlang"));
    TEST_ASSERT(cfg != LSP_CONFIG_NONE);
    t_destroy(&env);
}

/**
 * verify invalid entries are skipped with line-numbered errors and picker jumps.
 */
static void test_errors_skip_entries(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\n"
        "name = \"bad\"\n"
        "extensions = [\"bd\"]\n"
        "indent = { tab_width = 99 }\n"
        "[[language]]\n"
        "name = \"worse\"\n"
        "comment = 5\n"
        "[[language]]\n"
        "name = \"good\"\n"
        "extensions = [\"gd\"]\n"
        "comment = \"#\"\n"
        "[[language]]\n"
        "name = \"typo\"\n"
        "indnt = 1\n"
        "[[language]]\n"
        "extensions = [\"nn\"]\n"
        "[language_server.s]\n"
        "args = []\n",
        ""
    );
    TEST_ASSERT(langconf_error_count(env.fx.ws->langconf) == 5);
    TEST_ASSERT(errors_have(&env, "languages.toml:4: language.bad.indent.tab_width"));
    TEST_ASSERT(errors_have(&env, "languages.toml:7: language.worse.comment"));
    TEST_ASSERT(errors_have(&env, "languages.toml:14: language.typo.indnt: unknown key"));
    TEST_ASSERT(errors_have(&env, "language[5]"));
    TEST_ASSERT(errors_have(&env, "language_server.s"));
    TEST_ASSERT(entry(&env, "bad") == nullptr);
    TEST_ASSERT(entry(&env, "worse") == nullptr);
    TEST_ASSERT(entry(&env, "good") != nullptr);
    TEST_ASSERT(!grammar_id_is_null(
        grammar_detect_declared(env.fx.ws->grammars, slice_from_cstr("a.gd"), slice_empty())
    ));
    TEST_ASSERT(grammar_id_is_null(
        grammar_detect_declared(env.fx.ws->grammars, slice_from_cstr("a.bd"), slice_empty())
    ));
    TEST_ASSERT(message_has(&env, "config: 5 errors"));
    TEST_ASSERT(message_has(&env, "languages.toml:17:"));
    TEST_ASSERT(ex(&env, "config-errors") == STATUS_OK);
    TEST_ASSERT(env.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(env.fx.ws->picker.kind == PICKER_LOCATIONS);
    TEST_ASSERT(picker_item_count(&env.fx.ws->picker) == 5U);
    const PickerItem* first_item = picker_item_at(&env.fx.ws->picker, 0U);
    TEST_ASSERT(
        slice_eq(picker_item_path(&env.fx.ws->picker, first_item), slice_from_cstr(env.toml))
    );
    keys(&env.fx, "<Down><CR>");
    TEST_ASSERT(env.fx.ws->modal.mode == MODE_NORMAL);
    u64 line_idx = 0;
    u64 line_start = 0;
    TEST_ASSERT(
        buffer_line_at(
            fx_buf_c(&env.fx), sel_set_primary(fx_view_c(&env.fx)->sel).head, &line_idx, &line_start
        )
        == STATUS_OK
    );
    TEST_ASSERT(line_idx == 3U);
    t_destroy(&env);
}

/**
 * verify structured issue fields and column-accurate jumps from config-errors.
 */
static void test_issue_column_jump(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\n"
        "name = \"bad\"\n"
        "indent = { tab_width = 99 }\n",
        ""
    );
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 1U);
    ConfigIssue issue = langconf_issue_at(conf, 0U);
    TEST_ASSERT(slice_is(issue.path, env.toml));
    TEST_ASSERT(issue.line == 3U);
    TEST_ASSERT(issue.col > 1U);
    TEST_ASSERT(issue.severity == CONFIG_SEVERITY_ERROR);
    TEST_ASSERT(slice_is(issue.key, "language.bad.indent.tab_width"));
    TEST_ASSERT(slice_is(issue.message, "expected an integer from 1 to 32"));
    TEST_ASSERT(errors_have(&env, "languages.toml:3: language.bad.indent.tab_width: expected"));

    TEST_ASSERT(ex(&env, "config-errors") == STATUS_OK);
    TEST_ASSERT(env.fx.ws->modal.mode == MODE_PICKER);
    keys(&env.fx, "<CR>");
    TEST_ASSERT(env.fx.ws->modal.mode == MODE_NORMAL);
    u64 line_idx = 0;
    u64 line_start = 0;
    u64 head = sel_set_primary(fx_view_c(&env.fx)->sel).head;
    TEST_ASSERT(buffer_line_at(fx_buf_c(&env.fx), head, &line_idx, &line_start) == STATUS_OK);
    TEST_ASSERT(line_idx == 2U);
    TEST_ASSERT(head - line_start == static_cast(u64, issue.col) - 1U);
    t_destroy(&env);
}

/**
 * verify rc file errors leave the column unset.
 */
static void test_rc_nocol(void) {
    T env = { 0 };
    t_init(&env, "", "set tabstop 6\nunknown_command\n");
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 1U);
    ConfigIssue issue = langconf_issue_at(conf, 0U);
    TEST_ASSERT(issue.line == 2U);
    TEST_ASSERT(issue.col == 0U);
    TEST_ASSERT(issue.severity == CONFIG_SEVERITY_ERROR);
    TEST_ASSERT(issue.key.len == 0);
    TEST_ASSERT(slice_is(issue.message, "unknown command"));
    t_destroy(&env);
}

/**
 * verify warnings carry warning severity and the triangle icon glyph.
 */
static void test_warn_severity_glyph(void) {
    if (!lsp_supported()) {
        return;
    }
    T env = { 0 };
    t_init(
        &env,
        "[language_server.a]\n"
        "command = \"x\"\n"
        "[language_server.b]\n"
        "command = \"y\"\n"
        "[[language]]\n"
        "name = \"multi\"\n"
        "language_servers = [\"a\", \"b\"]\n",
        ""
    );
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 1U);
    ConfigIssue issue = langconf_issue_at(conf, 0U);
    TEST_ASSERT(issue.severity == CONFIG_SEVERITY_WARNING);
    TEST_ASSERT(slice_is(issue.message, "only the first language server is used"));
    TEST_ASSERT(entry(&env, "multi") != nullptr);
    env.fx.ws->options.ui.icons = true;
    TEST_ASSERT(ex(&env, "config-errors") == STATUS_OK);
    TEST_ASSERT(picker_item_count(&env.fx.ws->picker) == 1U);
    ByteSlice label = picker_item_label(&env.fx.ws->picker, picker_item_at(&env.fx.ws->picker, 0U));
    TEST_ASSERT(slice_starts_with(label, slice_from_cstr("\xE2\x96\xB2 ")));
    keys(&env.fx, "<Esc>");
    t_destroy(&env);
}

/**
 * verify bounded edit distance computation across exact, near, far, and long inputs.
 */
static void test_edit_dist_bounded(void) {
    ByteSlice abc = slice_from_cstr("abc");
    TEST_ASSERT(langconf_edit_distance(abc, abc, 2U) == 0U);
    TEST_ASSERT(langconf_edit_distance(abc, slice_from_cstr("abd"), 2U) == 1U);
    TEST_ASSERT(langconf_edit_distance(abc, slice_from_cstr("ab"), 2U) == 1U);
    TEST_ASSERT(langconf_edit_distance(abc, slice_from_cstr("xbcz"), 2U) == 2U);
    TEST_ASSERT(langconf_edit_distance(abc, slice_from_cstr("xyz"), 2U) == 3U);
    TEST_ASSERT(langconf_edit_distance(slice_empty(), abc, 3U) == 3U);
    TEST_ASSERT(langconf_edit_distance(abc, slice_from_cstr("abcdef"), 2U) == 3U);
    char long_text[64];
    memset(long_text, 'a', sizeof(long_text));
    ByteSlice big = slice_from_parts(reinterpret_cast(const u8*, long_text), sizeof(long_text));
    TEST_ASSERT(langconf_edit_distance(big, big, 2U) == 3U);
}

/**
 * verify suggestion matching selects the closest key and enforces candidate caps.
 */
static void test_suggest_closest_cap(void) {
    ByteSlice known[] = { slice_from_cstr("indent"), slice_from_cstr("indents"),
                          slice_from_cstr("comment") };
    ByteSlice hint = slice_empty();
    TEST_ASSERT(langconf_suggest(slice_from_cstr("indnt"), known, 3U, &hint));
    TEST_ASSERT(slice_is(hint, "indent"));
    TEST_ASSERT(langconf_suggest(slice_from_cstr("indentss"), known, 3U, &hint));
    TEST_ASSERT(slice_is(hint, "indents"));
    TEST_ASSERT(!langconf_suggest(slice_from_cstr("zzzzzz"), known, 3U, &hint));
    TEST_ASSERT(!langconf_suggest(slice_from_cstr("indent"), known, 3U, &hint));

    ByteSlice many[LANGCONF_SUGGEST_CANDIDATES_MAX + 1U];
    for (u32 index = 0; index < LANGCONF_SUGGEST_CANDIDATES_MAX; index += 1U) {
        many[index] = slice_from_cstr("qqqqqqqq");
    }
    many[LANGCONF_SUGGEST_CANDIDATES_MAX] = slice_from_cstr("indent");
    TEST_ASSERT(!langconf_suggest(
        slice_from_cstr("indnt"), many, LANGCONF_SUGGEST_CANDIDATES_MAX + 1U, &hint
    ));
}

/**
 * verify unknown keys emit did-you-mean suggestions for close matches.
 */
static void test_unknown_key_hint(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\n"
        "name = \"typo\"\n"
        "indnt = 1\n"
        "[[language]]\n"
        "name = \"nest\"\n"
        "indent = { tab_widht = 2 }\n"
        "[languag_server.x]\n"
        "command = \"c\"\n",
        ""
    );
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 3U);
    TEST_ASSERT(slice_is(langconf_issue_at(conf, 0U).message, "unknown key; did you mean indent?"));
    TEST_ASSERT(
        slice_is(langconf_issue_at(conf, 1U).message, "unknown key; did you mean tab_width?")
    );
    TEST_ASSERT(
        slice_is(langconf_issue_at(conf, 2U).message, "unknown key; did you mean language_server?")
    );
    TEST_ASSERT(errors_have(&env, "language.typo.indnt: unknown key; did you mean indent?"));
    t_destroy(&env);
}

/**
 * verify unknown keys far from known names omit suggestions.
 */
static void test_unknown_no_hint(void) {
    T env = { 0 };
    t_init(&env, "[[language]]\nname = \"far\"\nunrelated_setting = 2\n", "");
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 1U);
    TEST_ASSERT(slice_is(langconf_issue_at(conf, 0U).message, "unknown key"));
    t_destroy(&env);
}

/**
 * verify toml syntax errors report the failing file and line.
 */
static void test_syntax_error_line(void) {
    T env = { 0 };
    t_init(&env, "[[language]]\nname = \"a\"\nextensions = [\n", "");
    TEST_ASSERT(langconf_error_count(env.fx.ws->langconf) == 1);
    TEST_ASSERT(errors_have(&env, "languages.toml:"));
    TEST_ASSERT(message_has(&env, "languages.toml:"));
    t_destroy(&env);
}

/**
 * verify missing file reporting and skip-languages handling.
 */
static void test_missing_file_skip(void) {
    T env = { 0 };
    t_init(&env, "", "");
    TEST_ASSERT(unlink(env.toml) == 0);
    TEST_ASSERT(load(&env, false) == STATUS_OK);
    TEST_ASSERT(langconf_error_count(env.fx.ws->langconf) == 1);
    write_file(env.toml, "[[language]]\nname = \"zlang\"\ncomment = \"#\"\n");
    TEST_ASSERT(load(&env, true) == STATUS_OK);
    TEST_ASSERT(entry(&env, "zlang") == nullptr);
    TEST_ASSERT(load(&env, false) == STATUS_OK);
    TEST_ASSERT(entry(&env, "zlang") != nullptr);
    t_destroy(&env);
}

/**
 * verify rc directives override languages.toml entries while preserving roots.
 */
static void test_merge_precedence(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nroots = [\"toml.marker\"]\n"
        "language_servers = [\"one\"]\n"
        "[language_server.one]\ncommand = \"from-toml\"\n",
        "language zlang ext qq\nlsp zlang from-rc\n"
    );
    const GrammarRegistry* reg = env.fx.ws->grammars;
    TEST_ASSERT(
        grammar_id_is_null(grammar_detect_declared(reg, slice_from_cstr("a.zz"), slice_empty()))
    );
    TEST_ASSERT(
        !grammar_id_is_null(grammar_detect_declared(reg, slice_from_cstr("a.qq"), slice_empty()))
    );
    u32 cfg = lsp_config_find(env.fx.ws->lsp, slice_from_cstr("zlang"));
    TEST_ASSERT(cfg != LSP_CONFIG_NONE);
    LspConfigInfo cfg_info = { 0 };
    TEST_ASSERT(lsp_config_info(env.fx.ws->lsp, cfg, &cfg_info));
    TEST_ASSERT(slice_eq(cfg_info.command, slice_from_cstr("from-rc")));
    TEST_ASSERT(cfg_info.has_markers);
    t_destroy(&env);
}

/**
 * verify languages.toml declarations override built-in extension detection.
 */
static void test_toml_overrides_detect(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"mine\"\nextensions = [\"c\"]\nindent = { tab_width = 3, unit = \"  "
        " \" }\n",
        ""
    );
    t_open(&env, "a.c", "int x;\n");
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(env.fx.ws, fx_slot(&env.fx), &name));
    TEST_ASSERT(slice_eq(name, slice_from_cstr("mine")));
    TEST_ASSERT(fx_view(&env.fx)->cfg.tabstop == 3);
    t_destroy(&env);
}

/**
 * verify a declared alias name takes precedence over the built-in canonical name.
 */
static void test_alias_name_wins(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"cpp\"\nextensions = [\"cc\"]\nindent = { tab_width = 2, unit = \"  "
        "\" }\n",
        ""
    );
    t_open(&env, "a.cc", "int x;\n");
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(env.fx.ws, fx_slot(&env.fx), &name));
    TEST_ASSERT(slice_eq(name, slice_from_cstr("cpp")));
    TEST_ASSERT(fx_slot(&env.fx)->indent.set);
    TEST_ASSERT(fx_view(&env.fx)->cfg.tabstop == 2);
    t_destroy(&env);
}

/**
 * verify language indent settings apply to tab insertion and shift commands.
 */
static void test_indent_tab_commands(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 2, unit = "
        "\"  \" }\n",
        ""
    );
    t_open(&env, "a.zz", "a\n");
    TEST_ASSERT(fx_view(&env.fx)->cfg.tabstop == 2);
    keys(&env.fx, "i<Tab>x<Esc>");
    FX_TEXT(&env.fx, "  xa\n");
    keys(&env.fx, "0>");
    FX_TEXT(&env.fx, "    xa\n");
    keys(&env.fx, "<");
    FX_TEXT(&env.fx, "  xa\n");
    t_destroy(&env);
}

/**
 * verify tab-unit indent configuration inserts literal tabs with declared width.
 */
static void test_tab_unit_language(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 8, unit = "
        "\"\\t\" }\n",
        ""
    );
    t_open(&env, "a.zz", "a\n");
    keys(&env.fx, "i<Tab><Esc>");
    FX_TEXT(&env.fx, "\ta\n");
    TEST_ASSERT(fx_view(&env.fx)->cfg.tabstop == 8);
    t_destroy(&env);
}

/**
 * verify dedent always advances across literal tabs and mixed indentation.
 */
static void test_dedent_across_tab(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 2, unit = "
        "\"  \" }\n",
        ""
    );
    t_open(&env, "a.zz", "\tx\n");
    keys(&env.fx, "<");
    FX_TEXT(&env.fx, "x\n");
    t_destroy(&env);
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 4, unit = "
        "\"    \" }\n",
        ""
    );
    t_open(&env, "a.zz", "\t\tx\n");
    keys(&env.fx, "<");
    FX_TEXT(&env.fx, "\tx\n");
    t_destroy(&env);
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 4, unit = "
        "\"    \" }\n",
        ""
    );
    t_open(&env, "a.zz", "  \tx\n");
    keys(&env.fx, "<");
    FX_TEXT(&env.fx, "x\n");
    t_destroy(&env);
}

/**
 * verify opening a file in a split adopts the new buffer tabstop.
 */
static void test_split_tabstop(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 2, unit = "
        "\"  \" }\n",
        ""
    );
    t_open(&env, "plain.txt", "p\n");
    TEST_ASSERT(fx_view(&env.fx)->cfg.tabstop == env.fx.ws->options.layout.tabstop);
    ex_cmd(&env, "vsplit", env.toml);
    char path[400];
    path_in(&env, path, sizeof(path), "b.zz");
    write_file(path, "b\n");
    ex_cmd(&env, "e", path);
    TEST_ASSERT(fx_view(&env.fx)->cfg.tabstop == 2);
    t_destroy(&env);
}

/**
 * verify config reload preserves per-view display toggles.
 */
static void test_keep_view_cfg(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 2, unit = "
        "\"  \" }\n",
        ""
    );
    t_open(&env, "a.zz", "a\n");
    fx_view(&env.fx)->cfg.wordwrap = true;
    fx_view(&env.fx)->cfg.show_line_numbers = true;
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&env, "config reloaded"));
    TEST_ASSERT(fx_view(&env.fx)->cfg.wordwrap);
    TEST_ASSERT(fx_view(&env.fx)->cfg.show_line_numbers);
    TEST_ASSERT(fx_view(&env.fx)->cfg.tabstop == 2);
    t_destroy(&env);
}

/**
 * verify explicit set commands override per-language indent defaults.
 */
static void test_set_overrides_indent(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 2, unit = "
        "\"  \" }\n",
        ""
    );
    t_open(&env, "a.zz", "a\n");
    TEST_ASSERT(ex(&env, "set tabstop 6") == STATUS_OK);
    TEST_ASSERT(fx_view(&env.fx)->cfg.tabstop == 6);
    TEST_ASSERT(fx_slot(&env.fx)->indent.set);
    TEST_ASSERT(fx_slot(&env.fx)->indent.tab_width == 6U);
    keys(&env.fx, "i<Tab><Esc>");
    FX_TEXT(&env.fx, "      a\n");
    TEST_ASSERT(ex(&env, "set noexpandtab") == STATUS_OK);
    keys(&env.fx, "0i<Tab><Esc>");
    FX_TEXT(&env.fx, "      \ta\n");
    t_destroy(&env);
}

/**
 * verify external formatter execution routes through the async filter pipeline.
 */
static void test_formatter_filter(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\n"
        "formatter = { command = \"tr\", args = [\"a-z\", \"A-Z\"] }\n",
        ""
    );
    t_open(&env, "a.zz", "hello\nworld\n");
    TEST_ASSERT(ex(&env, "format") == STATUS_OK);
    WAIT_UNTIL(&env, !editor_has_filter(env.fx.ws));
    FX_TEXT(&env.fx, "HELLO\nWORLD\n");
    keys(&env.fx, "u");
    FX_TEXT(&env.fx, "hello\nworld\n");
    t_destroy(&env);
}

/**
 * verify format_on_save runs an external formatter before writing to disk.
 */
static void test_fmt_save_external(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nformat_on_save = true\n"
        "formatter = { command = \"tr\", args = [\"a-z\", \"A-Z\"] }\n",
        ""
    );
    t_open(&env, "a.zz", "hello\n");
    char path[400];
    path_in(&env, path, sizeof(path), "a.zz");
    keys(&env.fx, "ix<Esc>");
    TEST_ASSERT(ex(&env, "w") == STATUS_OK);
    WAIT_UNTIL(&env, file_is(path, "XHELLO\n"));
    FX_TEXT(&env.fx, "XHELLO\n");
    WAIT_UNTIL(&env, format_state_phase(env.fx.ws->fmtsave) == FMTSAVE_IDLE);
    t_destroy(&env);
}

/** verifies jsx formatting does not inherit the javascript formatter. */
static void test_fmt_alias_save(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"javascript\"\nformat_on_save = true\n"
        "formatter = { command = \"tr\", args = [\"a-z\", \"A-Z\"] }\n",
        "language jsx ext tpl\n"
    );
    t_open(&env, "page.tpl", "hello\n");
    char path[400];
    path_in(&env, path, sizeof(path), "page.tpl");
    keys(&env.fx, "ix<Esc>");
    TEST_ASSERT(ex(&env, "w") == STATUS_OK);
    WAIT_UNTIL(&env, file_is(path, "xhello\n"));
    t_destroy(&env);
}

/**
 * verify a failing external formatter still saves the buffer contents.
 */
static void test_save_fail_writes(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nformat_on_save = true\n"
        "formatter = { command = \"false\" }\n",
        ""
    );
    t_open(&env, "a.zz", "hello\n");
    char path[400];
    path_in(&env, path, sizeof(path), "a.zz");
    keys(&env.fx, "ix<Esc>");
    TEST_ASSERT(ex(&env, "w") == STATUS_OK);
    WAIT_UNTIL(&env, file_is(path, "xhello\n"));
    t_destroy(&env);
}

/**
 * verify format_on_save timeout saves the unformatted buffer and reports timeout.
 */
static void test_fmt_save_timeout(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nformat_on_save = true\n"
        "formatter = { command = \"sleep\", args = [\"30\"] }\n",
        ""
    );
    t_open(&env, "a.zz", "hello\n");
    char path[400];
    path_in(&env, path, sizeof(path), "a.zz");
    keys(&env.fx, "ix<Esc>");
    TEST_ASSERT(ex(&env, "w") == STATUS_OK);
    TEST_ASSERT(format_state_phase(env.fx.ws->fmtsave) == FMTSAVE_WAITING);
    format_set_deadline(env.fx.ws->fmtsave, fs_monotonic_ns());
    WAIT_UNTIL(&env, file_is(path, "xhello\n"));
    TEST_ASSERT(message_has(&env, "timed out"));
    t_destroy(&env);
}

/**
 * verify wq waits for format_on_save to write before requesting quit.
 */
static void test_save_wq_quits(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nformat_on_save = true\n"
        "formatter = { command = \"tr\", args = [\"a-z\", \"A-Z\"] }\n",
        ""
    );
    t_open(&env, "a.zz", "hello\n");
    char path[400];
    path_in(&env, path, sizeof(path), "a.zz");
    TEST_ASSERT(ex(&env, "wq") == STATUS_OK);
    TEST_ASSERT(!env.fx.ws->modal.quit_requested);
    WAIT_UNTIL(&env, env.fx.ws->modal.quit_requested);
    TEST_ASSERT(file_is(path, "HELLO\n"));
    t_destroy(&env);
}

/** move the published file's parent before the real directory sync. */
static void move_saved_parent(void* context, ByteSlice path) {
    static_cast(void, context);
    char parent[512];
    TEST_ASSERT(path.len < sizeof(parent));
    memcpy(parent, path.ptr, static_cast(usize, path.len));
    parent[path.len] = 0;
    char* separator = strrchr(parent, '/');
    TEST_ASSERT(separator != nullptr);
    *separator = 0;
    char moved[540];
    test_fmt(moved, sizeof(moved), "%s-moved", parent);
    TEST_ASSERT(rename(parent, moved) == 0);
}

/** save with a real parent-directory sync error for deferred format tests. */
static ExecStatus save_with_sync_error(void* context, Arena* scratch, u32 buffer_id, bool force) {
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId id = { .raw = buffer_id };
    Buffer* buffer = ws_buffer_const(workspace, id)->buf;
    BufferSaveInjection injection = { .publish_hook = move_saved_parent };
    return buffer_save_with_hook(buffer, scratch, slice_empty(), force, &injection);
}

/** close the saved buffer before deferred save feedback runs. */
static ExecStatus save_then_close(void* context, Arena* scratch, u32 buffer_id, bool force) {
    Workspace* workspace = static_cast(Workspace*, context);
    BufferId id = { .raw = buffer_id };
    TRY(ws_save_buffer(workspace, id, scratch, slice_empty(), force));
    return ws_close_buffer(workspace, id, false);
}

/** handle a buffer closed during deferred save. */
static void test_deferred_close(void) {
    T env = { 0 };
    t_init(&env, "", "");
    t_open(&env, "a.zz", "hello\n");
    u32 id = ws_focused_view(env.fx.ws)->buffer.raw;
    FormatBeginSpec spec = { .buffer_id = id };
    format_state_begin(env.fx.ws->fmtsave, &spec);
    TEST_ASSERT(format_external_done(env.fx.ws->fmtsave, id, true));
    ConfigPort port = config_bridge_port(env.fx.ws);
    port.format.save_buffer = save_then_close;
    TEST_ASSERT(config_format_service(port, env.fx.frame, fs_monotonic_ns()) == STATUS_OK);
    t_destroy(&env);
}

/** keep the editor open and report a real deferred save durability warning. */
static void test_save_wq_warning(void) {
    T env = { 0 };
    t_init(&env, "", "");
    char parent[400];
    path_in(&env, parent, sizeof(parent), "save-dir");
    TEST_ASSERT(mkdir(parent, 0700) == 0);
    t_open(&env, "save-dir/a.zz", "hello\n");
    keys(&env.fx, "ix<Esc>");
    TEST_ASSERT(buffer_is_dirty(ws_focused_buffer_const(env.fx.ws)->buf));
    u32 id = ws_focused_view(env.fx.ws)->buffer.raw;
    FormatBeginSpec spec = { .buffer_id = id, .then_quit = true };
    format_state_begin(env.fx.ws->fmtsave, &spec);
    TEST_ASSERT(format_external_done(env.fx.ws->fmtsave, id, true));
    ConfigPort port = config_bridge_port(env.fx.ws);
    port.format.save_buffer = save_with_sync_error;
    TEST_ASSERT(config_format_service(port, env.fx.frame, fs_monotonic_ns()) == STATUS_OK);
    TEST_ASSERT(message_has(&env, "may not survive a power loss"));
    TEST_ASSERT(!env.fx.ws->modal.quit_requested);
    TEST_ASSERT(!buffer_is_dirty(ws_buffer_const(env.fx.ws, (BufferId){ .raw = id })->buf));
    TEST_ASSERT(ex(&env, "q") == STATUS_OK);
    TEST_ASSERT(env.fx.ws->modal.quit_requested);
    t_destroy(&env);
}

/**
 * write a languages.toml configured to launch the fake lsp server.
 *
 * @param env test fixture state
 * @param extra_config additional keys under language_server.fake.config
 * @param extra_lang additional keys under [[language]]
 */
static void write_server_toml(T* env, const char* extra_config, const char* extra_lang) {
    char text[4096];
    test_fmt(
        text, sizeof(text),
        "[language_server.fake]\n"
        "command = \"%s\"\n"
        "args = [\"--log=%s\", \"--doc=%s\", \"--ctl=%s\", \"--resp=%s/resp\", \"--caps=all\","
        " \"--enc=utf-8\"]\n"
        "[language_server.fake.config]\n"
        "%s\n"
        "[[language]]\n"
        "name = \"fk\"\n"
        "extensions = [\"fk\"]\n"
        "language_servers = [\"fake\"]\n"
        "indent = { tab_width = 2, unit = \"  \" }\n"
        "%s\n",
        g_fake_path, env->log, env->doc, env->ctl, env->dir, extra_config, extra_lang
    );
    write_file(env->toml, text);
}

/**
 * check whether the focused buffer lsp document has finished opening.
 *
 * @param env test fixture state
 * @return true when document state is LSP_DOC_OPEN
 */
static bool doc_open(T* env) {
    return lsp_doc_state(fx_slot(&env->fx)->lsp) == LSP_DOC_OPEN;
}

/**
 * verify server config json reaches initializationOptions and workspace/configuration.
 */
static void test_server_config_lsp(void) {
    T env = { 0 };
    t_init(&env, "", "");
    write_server_toml(&env, "alpha = { beta = 7 }\nname = \"x\"", "");
    TEST_ASSERT(load(&env, false) == STATUS_OK);
    TEST_ASSERT(langconf_error_count(env.fx.ws->langconf) == 0);
    t_open(&env, "a.fk", "x\n");
    WAIT_UNTIL(&env, doc_open(&env));
    TEST_ASSERT(
        count_sub(env.log, "\"initializationOptions\":{\"alpha\":{\"beta\":7},\"name\":\"x\"}")
        == 1U
    );
    write_file(
        env.ctl, "request workspace/configuration {\"items\":[{\"section\":\"alpha.beta\"},"
                 "{\"section\":\"name\"},{\"section\":\"missing\"}]}\n"
    );
    WAIT_UNTIL(&env, count_sub(env.log, "\"result\":[7,\"x\",null]") == 1U);
    t_destroy(&env);
}

/**
 * verify lsp formatting sends the configured language indent settings.
 */
static void test_lsp_fmt_indent(void) {
    T env = { 0 };
    t_init(&env, "", "");
    write_server_toml(&env, "", "");
    TEST_ASSERT(load(&env, false) == STATUS_OK);
    t_open(&env, "a.fk", "a  b\n");
    WAIT_UNTIL(&env, doc_open(&env));
    char resp[400];
    path_in(&env, resp, sizeof(resp), "resp/textDocument_formatting");
    write_file(
        resp, "[{\"range\":{\"start\":{\"line\":0,\"character\":1},\"end\":{\"line\":0,"
              "\"character\":3}},\"newText\":\" \"}]"
    );
    TEST_ASSERT(ex(&env, "format") == STATUS_OK);
    WAIT_UNTIL(&env, buffer_total_bytes(fx_buf_c(&env.fx)) == 4U);
    FX_TEXT(&env.fx, "a b\n");
    TEST_ASSERT(count_sub(env.log, "\"tabSize\":2") == 1U);
    TEST_ASSERT(count_sub(env.log, "\"insertSpaces\":true") == 1U);
    t_destroy(&env);
}

/**
 * verify format_on_save uses lsp formatting when configured.
 */
static void test_fmt_save_lsp(void) {
    T env = { 0 };
    t_init(&env, "", "");
    write_server_toml(&env, "", "format_on_save = true");
    TEST_ASSERT(load(&env, false) == STATUS_OK);
    t_open(&env, "a.fk", "a  b\n");
    WAIT_UNTIL(&env, doc_open(&env));
    char resp[400];
    path_in(&env, resp, sizeof(resp), "resp/textDocument_formatting");
    write_file(
        resp, "[{\"range\":{\"start\":{\"line\":0,\"character\":1},\"end\":{\"line\":0,"
              "\"character\":3}},\"newText\":\" \"}]"
    );
    char path[400];
    path_in(&env, path, sizeof(path), "a.fk");
    TEST_ASSERT(ex(&env, "w") == STATUS_OK);
    WAIT_UNTIL(&env, file_is(path, "a b\n"));
    t_destroy(&env);
}

/**
 * verify prefer_formatter routes formatting to the external command instead of lsp.
 */
static void test_prefer_formatter(void) {
    T env = { 0 };
    t_init(&env, "", "");
    write_server_toml(
        &env, "",
        "prefer_formatter = true\nformatter = { command = \"tr\", args = [\"a-z\", \"A-Z\"] }"
    );
    TEST_ASSERT(load(&env, false) == STATUS_OK);
    t_open(&env, "a.fk", "abc\n");
    WAIT_UNTIL(&env, doc_open(&env));
    TEST_ASSERT(ex(&env, "format") == STATUS_OK);
    WAIT_UNTIL(&env, !editor_has_filter(env.fx.ws));
    FX_TEXT(&env.fx, "ABC\n");
    TEST_ASSERT(count_sub(env.log, "textDocument/formatting") == 0U);
    t_destroy(&env);
}

/**
 * verify config-reload reapplies rc options, keymaps, servers, and keeps old state on error.
 */
static void test_reload_reapplies_all(void) {
    T env = { 0 };
    t_init(&env, "", "map normal Q \":set tabstop 9\"\nset tabstop 7\n");
    TEST_ASSERT(env.fx.ws->options.layout.tabstop == 7);
    keys(&env.fx, "Q");
    TEST_ASSERT(env.fx.ws->options.layout.tabstop == 9);
    write_server_toml(&env, "v = 1", "");
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&env, "config reloaded"));
    t_open(&env, "a.fk", "x\n");
    WAIT_UNTIL(&env, doc_open(&env));
    TEST_ASSERT(count_sub(env.log, "\"method\":\"initialize\"") == 1U);
    TEST_ASSERT(fx_view(&env.fx)->cfg.tabstop == 7);

    write_file(env.rc, "set tabstop 3\n");
    write_server_toml(&env, "v = 1", "");
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&env, "config reloaded"));
    TEST_ASSERT(env.fx.ws->options.layout.tabstop == 3);
    TEST_ASSERT(fx_view(&env.fx)->cfg.tabstop == 3);
    TEST_ASSERT(count_sub(env.log, "\"method\":\"initialize\"") == 1U);

    write_server_toml(&env, "v = 2", "");
    write_file(env.rc, "");
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&env, "config reloaded"));
    TEST_ASSERT(env.fx.ws->options.layout.tabstop == 4);
    keys(&env.fx, "Q");
    TEST_ASSERT(env.fx.ws->options.layout.tabstop == 4);
    WAIT_UNTIL(&env, count_sub(env.log, "\"method\":\"initialize\"") == 2U);
    WAIT_UNTIL(&env, doc_open(&env));
    TEST_ASSERT(count_sub(env.log, "\"initializationOptions\":{\"v\":2}") == 1U);

    write_file(
        env.toml,
        "[[language]]\nname = \"fk\"\nextensions = [\"fk\"]\nindent = { tab_width = 5, unit = \"   "
        "  \" }\nbogus = 1\n"
    );
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&env, "config: 1 error"));
    TEST_ASSERT(fx_view(&env.fx)->cfg.tabstop == 4);
    TEST_ASSERT(langconf_error_count(env.fx.ws->langconf) == 1);
    t_destroy(&env);
}

/**
 * verify skip_rc and skip_languages flags operate independently on reload.
 */
static void test_orthogonal_skip_flags(void) {
    T env = { 0 };
    t_init(&env, "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\n", "set tabstop 7\n");
    TEST_ASSERT(env.fx.ws->options.layout.tabstop == 7);
    TEST_ASSERT(entry(&env, "zlang") != nullptr);

    TEST_ASSERT(load_flags(&env, true, false) == STATUS_OK);
    env.fx.ws->options.layout.tabstop = 4;
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(env.fx.ws->options.layout.tabstop == 4);
    TEST_ASSERT(entry(&env, "zlang") != nullptr);

    TEST_ASSERT(load_flags(&env, false, true) == STATUS_OK);
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(env.fx.ws->options.layout.tabstop == 7);
    TEST_ASSERT(entry(&env, "zlang") == nullptr);

    t_destroy(&env);
}

/**
 * verify combined initial toml and rc errors populate picker entries and jumps.
 *
 * @param env test fixture state
 */
static void verify_rc_initial(T* env) {
    TEST_ASSERT(langconf_error_count(env->fx.ws->langconf) == 2U);
    TEST_ASSERT(env->fx.ws->options.layout.tabstop == 2U);
    TEST_ASSERT(!env->fx.ws->options.layout.relative_line_numbers);
    TEST_ASSERT(env->fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(env, "config: 2 errors, :config-errors; first: "));
    TEST_ASSERT(message_has(env, "languages.toml:3: language.bad.comment"));
    char expect[1024];
    i32 written = snprintf(
        expect, sizeof(expect),
        "%s:3: language.bad.comment: expected a string\n"
        "%s:2: unknown option\n",
        env->toml, env->rc
    );
    TEST_ASSERT(written > 0 && static_cast(usize, written) < sizeof(expect));
    TEST_ASSERT(slice_eq(langconf_errors(env->fx.ws->langconf), slice_from_cstr(expect)));
    char line0[512];
    char line1[512];
    test_fmt(
        line0, sizeof(line0), "\xE2\x9C\x97 %s:3: language.bad.comment: expected a string",
        env->toml
    );
    test_fmt(line1, sizeof(line1), "\xE2\x9C\x97 %s:2: unknown option", env->rc);
    env->fx.ws->options.ui.icons = true;
    TEST_ASSERT(ex(env, "config-errors") == STATUS_OK);
    TEST_ASSERT(env->fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(env->fx.ws->picker.kind == PICKER_LOCATIONS);
    TEST_ASSERT(picker_item_count(&env->fx.ws->picker) == 2U);
    TEST_ASSERT(slice_eq(
        picker_item_label(&env->fx.ws->picker, picker_item_at(&env->fx.ws->picker, 0U)),
        slice_from_cstr(line0)
    ));
    TEST_ASSERT(slice_eq(
        picker_item_label(&env->fx.ws->picker, picker_item_at(&env->fx.ws->picker, 1U)),
        slice_from_cstr(line1)
    ));
    keys(&env->fx, "<Down><CR>");
    TEST_ASSERT(env->fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(slice_eq(buffer_file_path(fx_buf_c(&env->fx)), slice_from_cstr(env->rc)));
    u64 jump_line = 0;
    u64 jump_start = 0;
    TEST_ASSERT(
        buffer_line_at(
            fx_buf_c(&env->fx), sel_set_primary(fx_view_c(&env->fx)->sel).head, &jump_line,
            &jump_start
        )
        == STATUS_OK
    );
    TEST_ASSERT(jump_line == 1U);
    TEST_ASSERT(ex(env, "config-errors") == STATUS_OK);
    keys(&env->fx, "<C-v>");
    TEST_ASSERT(env->fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(ws_view_count(env->fx.ws) == 2U);
    TEST_ASSERT(slice_eq(buffer_file_path(fx_buf_c(&env->fx)), slice_from_cstr(env->toml)));
    TEST_ASSERT(
        buffer_line_at(
            fx_buf_c(&env->fx), sel_set_primary(fx_view_c(&env->fx)->sel).head, &jump_line,
            &jump_start
        )
        == STATUS_OK
    );
    TEST_ASSERT(jump_line == 2U);
    TEST_ASSERT(ex(env, "only") == STATUS_OK);
}

/**
 * verify reloading updates and then clears combined rc error state.
 *
 * @param env test fixture state
 */
static void verify_rc_reload(T* env) {
    write_file(env->toml, "");
    write_file(
        env->rc, "set tabstop 6\n"
                 "unknown_command\n"
                 "set nowrap\n"
    );
    TEST_ASSERT(ex(env, "config-reload") == STATUS_OK);
    TEST_ASSERT(langconf_error_count(env->fx.ws->langconf) == 1U);
    TEST_ASSERT(env->fx.ws->options.layout.tabstop == 6U);
    TEST_ASSERT(!env->fx.ws->options.layout.wrap);
    TEST_ASSERT(!message_has(env, "config reloaded"));
    TEST_ASSERT(env->fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(env, "config: 1 error, :config-errors; first: "));
    TEST_ASSERT(message_has(env, ":2: unknown command"));
    char expect[1024];
    test_fmt(expect, sizeof(expect), "\xE2\x9C\x97 %s:2: unknown command", env->rc);
    env->fx.ws->options.ui.icons = true;
    TEST_ASSERT(ex(env, "config-errors") == STATUS_OK);
    TEST_ASSERT(env->fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(env->fx.ws->picker.kind == PICKER_LOCATIONS);
    TEST_ASSERT(picker_item_count(&env->fx.ws->picker) == 1U);
    TEST_ASSERT(slice_eq(
        picker_item_label(&env->fx.ws->picker, picker_item_at(&env->fx.ws->picker, 0U)),
        slice_from_cstr(expect)
    ));
    keys(&env->fx, "<CR>");
    TEST_ASSERT(env->fx.ws->modal.mode == MODE_NORMAL);
    u64 jump_line = 0;
    u64 jump_start = 0;
    TEST_ASSERT(
        buffer_line_at(
            fx_buf_c(&env->fx), sel_set_primary(fx_view_c(&env->fx)->sel).head, &jump_line,
            &jump_start
        )
        == STATUS_OK
    );
    TEST_ASSERT(jump_line == 1U);
    write_file(
        env->rc, "set tabstop 6\n"
                 "set nowrap\n"
    );
    TEST_ASSERT(ex(env, "config-reload") == STATUS_OK);
    TEST_ASSERT(langconf_error_count(env->fx.ws->langconf) == 0U);
    TEST_ASSERT(langconf_errors(env->fx.ws->langconf).len == 0U);
    TEST_ASSERT(message_has(env, "config reloaded"));
    TEST_ASSERT(!env->fx.ws->msg_log->message_is_error);
    TEST_ASSERT(ex(env, "config-errors") == STATUS_OK);
    TEST_ASSERT(env->fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(message_has(env, "no configuration errors"));
}

/**
 * verify toml and rc errors combine in config-errors and clear cleanly on reload.
 */
static void test_rc_errors_reload(void) {
    T env = { 0 };
    t_init(
        &env, "[[language]]\nname = \"bad\"\ncomment = 5\n",
        "set tabstop 2\n"
        "set bogus_option 1\n"
        "# comment on line 3\n"
        "set relativenumber false\n"
    );
    verify_rc_initial(&env);
    verify_rc_reload(&env);
    t_destroy(&env);
}

/**
 * count newline bytes in a byte slice.
 *
 * @param text slice to inspect
 * @return number of newline bytes
 */
static u32 count_lines(ByteSlice text) {
    u32 count = 0;
    for (u64 index = 0; index < text.len; index += 1U) {
        if (text.ptr[index] == '\n') {
            count += 1U;
        }
    }
    return count;
}

/**
 * check whether a byte slice ends with the supplied suffix.
 *
 * @param text slice to inspect
 * @param tail null-terminated expected suffix
 * @return true when text ends with tail
 */
static bool ends_with_line(ByteSlice text, const char* tail) {
    ByteSlice want = slice_from_cstr(tail);
    return text.len >= want.len && slice_eq(slice_drop(text, text.len - want.len), want);
}

#define WARN_TOML \
    "[language_server.a]\n" \
    "command = \"x\"\n" \
    "[language_server.b]\n" \
    "command = \"y\"\n" \
    "[[language]]\n" \
    "name = \"multi\"\n" \
    "language_servers = [\"a\", \"b\"]\n"

/**
 * verify warning-only configs report non-error warning status.
 */
static void test_warning_only_counts(void) {
    if (!lsp_supported()) {
        return;
    }
    T env = { 0 };
    t_init(&env, WARN_TOML, "");
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_error_count(conf) == 0U);
    TEST_ASSERT(langconf_warning_count(conf) == 1U);
    TEST_ASSERT(langconf_problem_count(conf) == 1U);
    TEST_ASSERT(!env.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(&env, "config: 1 warning, :config-errors; first: "));
    TEST_ASSERT(!message_has(&env, " error"));
    TEST_ASSERT(message_has(&env, "only the first language server is used"));

    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(langconf_error_count(conf) == 0U);
    TEST_ASSERT(langconf_warning_count(conf) == 1U);
    TEST_ASSERT(!env.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(&env, "config reloaded, 1 warning, :config-errors"));
    TEST_ASSERT(ex(&env, "config-errors") == STATUS_OK);
    TEST_ASSERT(env.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(picker_item_count(&env.fx.ws->picker) == 1U);
    keys(&env.fx, "<Esc>");
    t_destroy(&env);
}

/**
 * verify error-only configs omit warning labels.
 */
static void test_error_only_message(void) {
    T env = { 0 };
    t_init(&env, "", "unknown_command\nbogus_command\n");
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_error_count(conf) == 2U);
    TEST_ASSERT(langconf_warning_count(conf) == 0U);
    TEST_ASSERT(env.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(&env, "config: 2 errors, :config-errors; first: "));
    TEST_ASSERT(!message_has(&env, "warning"));
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(env.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(!message_has(&env, "config reloaded"));
    t_destroy(&env);
}

/**
 * verify mixed error and warning configs report both and mark status as error.
 */
static void test_mixed_reports_error(void) {
    if (!lsp_supported()) {
        return;
    }
    T env = { 0 };
    t_init(&env, WARN_TOML, "unknown_command\n");
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_error_count(conf) == 1U);
    TEST_ASSERT(langconf_warning_count(conf) == 1U);
    TEST_ASSERT(langconf_problem_count(conf) == 2U);
    TEST_ASSERT(langconf_issue_count(conf) == 2U);
    TEST_ASSERT(env.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(&env, "config: 1 error, 1 warning, :config-errors; first: "));
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(env.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(!message_has(&env, "config reloaded"));
    t_destroy(&env);
}

/**
 * verify clean configs report zero problems and no warnings.
 */
static void test_no_problems_quiet(void) {
    T env = { 0 };
    t_init(&env, "", "set tabstop 6\n");
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_problem_count(conf) == 0U);
    TEST_ASSERT(langconf_unlisted_count(conf) == 0U);
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&env, "config reloaded"));
    TEST_ASSERT(!message_has(&env, "warning"));
    TEST_ASSERT(ex(&env, "config-errors") == STATUS_OK);
    TEST_ASSERT(message_has(&env, "no configuration errors"));
    t_destroy(&env);
}

/**
 * verify excess config issues emit an overflow summary row.
 */
static void test_issue_overflow(void) {
    enum {
        EXTRA = 6
    };
    char rc[(LANGCONF_ERRORS_MAX + EXTRA) * 16U + 1U];
    usize used = 0;
    for (u32 index = 0; index < LANGCONF_ERRORS_MAX + EXTRA; index += 1U) {
        i32 written = snprintf(rc + used, sizeof(rc) - used, "bogus_command\n");
        TEST_ASSERT(written > 0);
        used += static_cast(usize, written);
    }
    T env = { 0 };
    t_init(&env, "", rc);
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_error_count(conf) == LANGCONF_ERRORS_MAX + EXTRA);
    TEST_ASSERT(langconf_issue_count(conf) == LANGCONF_ERRORS_MAX);
    TEST_ASSERT(langconf_unlisted_count(conf) == EXTRA);
    TEST_ASSERT(message_has(&env, "config: 70 errors, :config-errors; first: "));
    TEST_ASSERT(ex(&env, "config-errors") == STATUS_OK);
    TEST_ASSERT(env.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(picker_item_count(&env.fx.ws->picker) == LANGCONF_ERRORS_MAX + 1U);
    u32 last = LANGCONF_ERRORS_MAX;
    TEST_ASSERT(slice_eq(
        picker_item_label(&env.fx.ws->picker, picker_item_at(&env.fx.ws->picker, last)),
        slice_from_cstr("... and 6 more")
    ));
    keys(&env.fx, "<Esc>");
    TEST_ASSERT(ends_with_line(langconf_errors(conf), "... and 6 more\n"));
    TEST_ASSERT(count_lines(langconf_errors(conf)) == LANGCONF_ERRORS_MAX + 1U);
    t_destroy(&env);
}

/**
 * verify reaching the exact issue cap omits any overflow row.
 */
static void test_issue_cap_exact(void) {
    char rc[LANGCONF_ERRORS_MAX * 16U + 1U];
    usize used = 0;
    for (u32 index = 0; index < LANGCONF_ERRORS_MAX; index += 1U) {
        i32 written = snprintf(rc + used, sizeof(rc) - used, "bogus_command\n");
        TEST_ASSERT(written > 0);
        used += static_cast(usize, written);
    }
    T env = { 0 };
    t_init(&env, "", rc);
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == LANGCONF_ERRORS_MAX);
    TEST_ASSERT(langconf_unlisted_count(conf) == 0U);
    TEST_ASSERT(ex(&env, "config-errors") == STATUS_OK);
    TEST_ASSERT(picker_item_count(&env.fx.ws->picker) == LANGCONF_ERRORS_MAX);
    keys(&env.fx, "<Esc>");
    t_destroy(&env);
}

/**
 * verify edit distance handles exact max-length and over-length inputs.
 */
static void test_edit_dist_bounds(void) {
    char longer[LANGCONF_SUGGEST_LEN_MAX + 2U];
    memset(longer, 'a', sizeof(longer));
    ByteSlice max_len =
        slice_from_parts(reinterpret_cast(const u8*, longer), LANGCONF_SUGGEST_LEN_MAX);
    ByteSlice over_len =
        slice_from_parts(reinterpret_cast(const u8*, longer), LANGCONF_SUGGEST_LEN_MAX + 1U);
    TEST_ASSERT(langconf_edit_distance(max_len, max_len, 2U) == 0U);
    TEST_ASSERT(langconf_edit_distance(over_len, over_len, 2U) == 3U);
    TEST_ASSERT(langconf_edit_distance(max_len, slice_empty(), 2U) == 3U);
    TEST_ASSERT(langconf_edit_distance(slice_empty(), slice_empty(), 0U) == 0U);
    TEST_ASSERT(langconf_edit_distance(slice_from_cstr("a"), slice_empty(), 0U) == 1U);
}

/**
 * verify reloading clears stale issue records and slices.
 */
static void test_reload_no_stale(void) {
    T env = { 0 };
    t_init(&env, "", "bogus_command\n");
    LangConf* conf = env.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 1U);
    write_file(env.rc, "set tabstop 6\nfirst_bad\nsecond_bad\n");
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(langconf_issue_count(conf) == 2U);
    ConfigIssue issue = langconf_issue_at(conf, 0U);
    TEST_ASSERT(issue.line == 2U);
    TEST_ASSERT(slice_is(issue.message, "unknown command"));
    TEST_ASSERT(slice_starts_with(issue.path, slice_from_cstr(env.rc)));
    write_file(env.rc, "set tabstop 6\n");
    TEST_ASSERT(ex(&env, "config-reload") == STATUS_OK);
    TEST_ASSERT(langconf_issue_count(conf) == 0U);
    TEST_ASSERT(langconf_problem_count(conf) == 0U);
    TEST_ASSERT(langconf_errors(conf).len == 0U);
    t_destroy(&env);
}

/**
 * verify warning cap reserves room so errors are never crowded out.
 */
static void test_warnings_capped(void) {
    LangConf* conf = nullptr;
    TEST_ASSERT(langconf_create(test_allocator(), &conf) == STATUS_OK);
    ByteSlice file = slice_from_cstr("f");
    for (u32 index = 0; index < 60U; index += 1U) {
        ConfigIssueSpec spec = {
            .severity = CONFIG_SEVERITY_WARNING,
            .file = file,
            .line = index + 1U,
            .column = 0U,
            .key = slice_empty(),
            .message = slice_from_cstr("w"),
        };
        TEST_ASSERT(langconf_add_issue(conf, &spec) == STATUS_OK);
    }
    TEST_ASSERT(langconf_issue_count(conf) == LANGCONF_WARNINGS_MAX);
    for (u32 index = 0; index < 10U; index += 1U) {
        TEST_ASSERT(
            langconf_add_error(conf, file, index + 1U, slice_empty(), slice_from_cstr("e"))
            == STATUS_OK
        );
    }
    TEST_ASSERT(langconf_warning_count(conf) == 60U);
    TEST_ASSERT(langconf_error_count(conf) == 10U);
    TEST_ASSERT(langconf_problem_count(conf) == 70U);
    TEST_ASSERT(langconf_issue_count(conf) == LANGCONF_WARNINGS_MAX + 10U);
    TEST_ASSERT(langconf_unlisted_count(conf) == 12U);
    u32 errors = 0;
    for (u32 index = 0; index < langconf_issue_count(conf); index += 1U) {
        if (langconf_issue_at(conf, index).severity == CONFIG_SEVERITY_ERROR) {
            errors += 1U;
        }
    }
    TEST_ASSERT(errors == 10U);
    TEST_ASSERT(ends_with_line(langconf_errors(conf), "... and 12 more\n"));
    TEST_ASSERT(count_lines(langconf_errors(conf)) == langconf_issue_count(conf) + 1U);
    langconf_destroy(conf);
}

/**
 * verify failed issue storage rolls back pool state and counts the dropped entry.
 */
static void test_failed_store_rollback(void) {
    LangConf* conf = nullptr;
    TEST_ASSERT(langconf_create(test_allocator(), &conf) == STATUS_OK);
    ByteSlice file = slice_from_cstr("file");
    TEST_ASSERT(
        langconf_add_error(conf, file, 1U, slice_empty(), slice_from_cstr("first")) == STATUS_OK
    );
    u64 pool_before = langconf_pool_len(conf);
    u64 text_before = langconf_errors_len(conf);
    langconf_cap_pool(conf, pool_before + 2U);
    ExecStatus status =
        langconf_add_error(conf, file, 2U, slice_empty(), slice_from_cstr("second"));
    TEST_ASSERT(status == STATUS_ERR_OVERFLOW);
    TEST_ASSERT(langconf_pool_len(conf) == pool_before);
    langconf_cap_pool(conf, UINT32_MAX);
    TEST_ASSERT(langconf_issue_count(conf) == 1U);
    TEST_ASSERT(langconf_error_count(conf) == 2U);
    TEST_ASSERT(langconf_unlisted_count(conf) == 1U);
    TEST_ASSERT(langconf_errors_len(conf) == text_before);
    TEST_ASSERT(ends_with_line(langconf_errors(conf), "... and 1 more\n"));
    TEST_ASSERT(slice_is(langconf_issue_at(conf, 0U).message, "first"));
    TEST_ASSERT(
        langconf_add_error(conf, file, 3U, slice_empty(), slice_from_cstr("third")) == STATUS_OK
    );
    TEST_ASSERT(langconf_issue_count(conf) == 2U);
    TEST_ASSERT(ends_with_line(langconf_errors(conf), "... and 1 more\n"));
    TEST_ASSERT(count_lines(langconf_errors(conf)) == 3U);
    langconf_destroy(conf);
}

/**
 * verify error severity markers follow the ui.icons option.
 */
static void test_glyph_follows_icons(void) {
    T env = { 0 };
    t_init(&env, "", "bogus_command\n");
    env.fx.ws->options.ui.icons = false;
    TEST_ASSERT(ex(&env, "config-errors") == STATUS_OK);
    ByteSlice plain = picker_item_label(&env.fx.ws->picker, picker_item_at(&env.fx.ws->picker, 0U));
    TEST_ASSERT(slice_starts_with(plain, slice_from_cstr("E ")));
    keys(&env.fx, "<Esc>");
    env.fx.ws->options.ui.icons = true;
    TEST_ASSERT(ex(&env, "config-errors") == STATUS_OK);
    ByteSlice fancy = picker_item_label(&env.fx.ws->picker, picker_item_at(&env.fx.ws->picker, 0U));
    TEST_ASSERT(slice_starts_with(fancy, slice_from_cstr("\xE2\x9C\x97 ")));
    keys(&env.fx, "<Esc>");
    t_destroy(&env);
}

/**
 * verify warning severity uses the plain W marker when icons are disabled.
 */
static void test_warn_glyph_ascii(void) {
    if (!lsp_supported()) {
        return;
    }
    T env = { 0 };
    t_init(&env, WARN_TOML, "");
    env.fx.ws->options.ui.icons = false;
    TEST_ASSERT(ex(&env, "config-errors") == STATUS_OK);
    ByteSlice label = picker_item_label(&env.fx.ws->picker, picker_item_at(&env.fx.ws->picker, 0U));
    TEST_ASSERT(slice_starts_with(label, slice_from_cstr("W ")));
    keys(&env.fx, "<Esc>");
    t_destroy(&env);
}

/**
 * verify every candidate key name in a table is accepted without unknown-key errors.
 *
 * @param header toml table header prefix
 * @param names array of key names
 * @param count number of entries in names
 */
static void check_keys_accepted(const char* header, const char* const* names, u32 count) {
    for (u32 index = 0; index < count; index += 1U) {
        char toml[256];
        i32 written = snprintf(toml, sizeof(toml), "%s%s = 1\n", header, names[index]);
        TEST_ASSERT(written > 0 && static_cast(usize, written) < sizeof(toml));
        T env = { 0 };
        t_init(&env, toml, "");
        LangConf* conf = env.fx.ws->langconf;
        for (u32 issue_idx = 0; issue_idx < langconf_issue_count(conf); issue_idx += 1U) {
            ConfigIssue issue = langconf_issue_at(conf, issue_idx);
            TEST_ASSERT(!slice_starts_with(issue.message, slice_from_cstr("unknown key")));
        }
        t_destroy(&env);
    }
}

/**
 * verify every key listed for suggestion matching is accepted by the schema reader.
 */
static void test_listed_keys_ok(void) {
    const char* const language[] = {
        "name",           "extensions",      "filenames",        "shebangs",
        "roots",          "comment",         "indent",           "auto_pairs",
        "grammar",        "highlights",      "language_servers", "formatter",
        "format_on_save", "prefer_formatter"
    };
    check_keys_accepted("[[language]]\nname = \"x\"\n", language, 14U);
    const char* const indent[] = { "tab_width", "unit" };
    check_keys_accepted("[[language]]\nname = \"x\"\n[language.indent]\n", indent, 2U);
    const char* const formatter[] = { "command", "args" };
    check_keys_accepted("[[language]]\nname = \"x\"\n[language.formatter]\n", formatter, 2U);
    const char* const server[] = { "command", "args", "config" };
    check_keys_accepted("[language_server.s]\n", server, 3U);
}

/**
 * verifies rc tab settings override built-in indentation for a cpp file.
 */
static void test_rc_cpp_indent(void) {
    T env = { 0 };
    t_init(
        &env, "[[language]]\nname = \"c\"\nindent = { unit = \"  \", tab_width = 2 }\n",
        "set tabstop 8\nset noexpandtab\n"
    );
    t_open(&env, "main.cpp", "int main() {}\n");
    const BufferSlot* slot = ws_focused_buffer(env.fx.ws);
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(env.fx.ws, slot, &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("c")));
    TEST_ASSERT(!ws_buffer_expandtab(env.fx.ws, slot));
    TEST_ASSERT(ws_buffer_layout(env.fx.ws, slot).tabstop == 8U);
    TEST_ASSERT(ws_indent_width(env.fx.ws, slot, 8U) == 8U);
    t_destroy(&env);
}

/** verifies an rc tabstop preserves a language-specific expanded indent unit. */
static void test_rc_tabstop_unit(void) {
    T env = { 0 };
    t_init(&env, "[[language]]\nname = \"ruby\"\nindent = { unit = \"   \" }\n", "set tabstop 8\n");
    t_open(&env, "main.rb", "puts 'ok'\n");
    const BufferSlot* slot = ws_focused_buffer(env.fx.ws);
    TEST_ASSERT(ws_buffer_expandtab(env.fx.ws, slot));
    TEST_ASSERT(ws_buffer_layout(env.fx.ws, slot).tabstop == 8U);
    TEST_ASSERT(ws_indent_width(env.fx.ws, slot, 8U) == 3U);
    t_destroy(&env);
}

/** verifies rc expandtab converts a configured tab unit using the tab width. */
static void test_rc_expandtab_width(void) {
    T env = { 0 };
    t_init(
        &env, "[[language]]\nname = \"c\"\nindent = { unit = \"\\t\" }\n",
        "set tabstop 8\nset expandtab\n"
    );
    t_open(&env, "main.cpp", "int main() {}\n");
    const BufferSlot* slot = ws_focused_buffer(env.fx.ws);
    TEST_ASSERT(ws_buffer_expandtab(env.fx.ws, slot));
    TEST_ASSERT(ws_buffer_layout(env.fx.ws, slot).tabstop == 8U);
    TEST_ASSERT(ws_indent_width(env.fx.ws, slot, 8U) == 8U);
    t_destroy(&env);
}

/** verifies changing expandtab preserves another buffer's existing space unit. */
static void test_expandtab_space(void) {
    T env = { 0 };
    t_init(&env, "[[language]]\nname = \"ruby\"\nindent = { unit = \"   \", tab_width = 8 }\n", "");
    t_open(&env, "main.rb", "puts 'ok'\n");
    t_open(&env, "main.js", "const ok = true;\n");
    TEST_ASSERT(ex(&env, "set expandtab") == STATUS_OK);
    BufferSlot* slot = nullptr;
    for (BufferId id = ws_next_buffer(env.fx.ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(env.fx.ws, id)) {
        BufferSlot* candidate = ws_buffer(env.fx.ws, id);
        if (slice_ends_with(buffer_file_path(candidate->buf), SLICE_LIT("main.rb"))) {
            slot = candidate;
        }
    }
    TEST_ASSERT(slot != nullptr);
    TEST_ASSERT(ws_buffer_expandtab(env.fx.ws, slot));
    TEST_ASSERT(ws_indent_width(env.fx.ws, slot, 8U) == 3U);
    t_destroy(&env);
}

/**
 * verifies rc indentation widths are kept beyond the language-unit limit.
 */
static void test_rc_wide_indent(void) {
    T env = { 0 };
    t_init(&env, "", "set tabstop 16\nset expandtab\n");
    t_open(&env, "main.cpp", "int main() {}\n");
    const BufferSlot* slot = ws_focused_buffer(env.fx.ws);
    TEST_ASSERT(ws_buffer_layout(env.fx.ws, slot).tabstop == 16U);
    TEST_ASSERT(ws_indent_width(env.fx.ws, slot, 16U) == 16U);
    t_destroy(&env);
}

/**
 * verifies built-in filename rules beat shebangs and ruby scripts use shebangs.
 */
static void test_shebang_priority(void) {
    T env = { 0 };
    t_init(&env, "", "");
    t_open(&env, "Makefile", "#!/usr/bin/env ruby\nall:\n");
    ByteSlice name = slice_empty();
    BufferSlot* slot = ws_focused_buffer(env.fx.ws);
    TEST_ASSERT(ws_buffer_language(env.fx.ws, slot, &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("makefile")));
    TEST_ASSERT(slot->indent.unit[0] == '\t');
    t_open(&env, "run", "#!/usr/bin/env ruby3.2\nputs 'ok'\n");
    slot = ws_focused_buffer(env.fx.ws);
    TEST_ASSERT(ws_buffer_language(env.fx.ws, slot, &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("ruby")));
    t_destroy(&env);
}

/** verifies reloading a changed shebang refreshes language editing defaults. */
static void test_reload_shebang(void) {
    T env = { 0 };
    t_init(&env, "", "");
    t_open(&env, "run", "#!/usr/bin/env ruby\nputs 'ok'\n");
    char path[400];
    path_in(&env, path, sizeof(path), "run");
    write_file(path, "#!/usr/bin/env python3\nprint('ok')\n");
    BufferId id = session_focused_view(env.fx.ws->session)->buffer;
    TEST_ASSERT(ws_reload_buffer(env.fx.ws, id, env.fx.frame, true) == STATUS_OK);
    BufferSlot* slot = ws_buffer(env.fx.ws, id);
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(env.fx.ws, slot, &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("python")));
    TEST_ASSERT(ws_buffer_expandtab(env.fx.ws, slot));
    TEST_ASSERT(ws_indent_width(env.fx.ws, slot, 4U) == 4U);
    t_destroy(&env);
}

/** verifies editing a shebang does not split active language settings. */
static void test_shebang_edit(void) {
    T env = { 0 };
    t_init(&env, "[[language]]\nname = \"nodejs\"\nshebangs = [\"node\"]\ncomment = \";\"\n", "");
    t_open(&env, "run", "#!/usr/bin/env ruby\nputs 'ok'\n");
    Buffer* buffer = fx_slot(&env.fx)->buf;
    TEST_ASSERT(
        buffer_apply_edit(
            buffer,
            (BufferApplySpec){
                .offset = 0U,
                .delete_length = strlen("#!/usr/bin/env ruby"),
                .text = SLICE_LIT("#!/usr/bin/env node"),
                .pre_selection = slice_empty(),
                .post_selection = slice_empty(),
            },
            nullptr
        )
        == STATUS_OK
    );
    keys(&env.fx, "j:toggle-comment<CR>");
    FX_TEXT(&env.fx, "#!/usr/bin/env node\n# puts 'ok'\n");
    t_destroy(&env);
}

/** verifies registry growth cannot invalidate a detected buffer language name. */
static void test_registry_name_ownership(void) {
    T env = { 0 };
    t_init(&env, "[[language]]\nname = \"custom0\"\ncomment = \"#\"\n", "");
    TEST_ASSERT(ex(&env, "language custom0 ext xx0") == STATUS_OK);
    t_open(&env, "main.xx0", "content\n");
    TEST_ASSERT(ex(&env, "set syntax off") == STATUS_OK);
    char command[96];
    for (u32 index = 0; index < 48U; index += 1U) {
        test_fmt(command, sizeof(command), "language custom%u ext xx%u", index, index);
        TEST_ASSERT(ex(&env, command) == STATUS_OK);
    }
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(env.fx.ws, ws_focused_buffer(env.fx.ws), &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("custom0")));
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "# content\n");
    t_destroy(&env);
}

/** verifies reload clears a manual syntax override before language resolution. */
static void test_reload_custom(void) {
    T env = { 0 };
    t_init(&env, "[[language]]\nname = \"custompy\"\nextensions = [\"py\"]\ncomment = \"\"\n", "");
    t_open(&env, "main.py", "print('ok')\n");
    TEST_ASSERT(ex(&env, "set syntax off") == STATUS_OK);
    BufferId id = session_focused_view(env.fx.ws->session)->buffer;
    TEST_ASSERT(ws_reload_buffer(env.fx.ws, id, env.fx.frame, true) == STATUS_OK);
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(env.fx.ws, ws_buffer(env.fx.ws, id), &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("custompy")));
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "print('ok')\n");
    t_destroy(&env);
}

/**
 * verifies jsx and tsx paths use their javascript and typescript names.
 */
static void test_script_path_names(void) {
    T env = { 0 };
    t_init(&env, "", "");
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_path_language(env.fx.ws, SLICE_LIT("view.jsx"), &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("javascript")));
    TEST_ASSERT(ws_path_language(env.fx.ws, SLICE_LIT("view.tsx"), &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("typescript")));
    t_destroy(&env);
}

/** verifies explicit filename rules override the built-in script identity. */
static void test_script_explicit_rule(void) {
    T env = { 0 };
    t_init(
        &env, "[[language]]\nname = \"template\"\nfilenames = [\"view.tsx\"]\ncomment = \"\"\n", ""
    );
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_path_language(env.fx.ws, SLICE_LIT("view.tsx"), &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("template")));
    t_open(&env, "view.tsx", "const value = true;\n");
    TEST_ASSERT(ws_buffer_language(env.fx.ws, ws_focused_buffer(env.fx.ws), &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("template")));
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "const value = true;\n");
    t_destroy(&env);
}

/** verifies jsx and tsx use their javascript and typescript settings. */
static void test_script_settings_aliases(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"javascript\"\ncomment = \";;\"\n"
        "indent = { unit = \"    \" }\n"
        "[[language]]\nname = \"typescript\"\nextensions = [\"tsx\"]\ncomment = \"\"\n"
        "indent = { unit = \"    \" }\n",
        ""
    );
    t_open(&env, "view.jsx", "const value = true;\n");
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(env.fx.ws, ws_focused_buffer(env.fx.ws), &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("javascript")));
    TEST_ASSERT(ws_indent_width(env.fx.ws, ws_focused_buffer(env.fx.ws), 4U) == 4U);
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, ";; const value = true;\n");
    t_open(&env, "view.tsx", "const value = true;\n");
    TEST_ASSERT(ws_buffer_language(env.fx.ws, ws_focused_buffer(env.fx.ws), &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("typescript")));
    TEST_ASSERT(ws_indent_width(env.fx.ws, ws_focused_buffer(env.fx.ws), 4U) == 4U);
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "const value = true;\n");
    t_destroy(&env);
}

/** verifies an explicit syntax change updates comment language settings. */
static void test_syntax_comment_language(void) {
    T env = { 0 };
    t_init(&env, "", "");
    t_open(&env, "main.c", "print('ok')\n");
    keys(&env.fx, ":set syntax python<CR>:toggle-comment<CR>");
    FX_TEXT(&env.fx, "# print('ok')\n");
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(env.fx.ws, ws_focused_buffer(env.fx.ws), &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("python")));
    t_destroy(&env);
}

/**
 * verifies changing tabstop refreshes every open buffer without losing make tabs.
 */
static void test_make_after_tabstop(void) {
    T env = { 0 };
    t_init(
        &env, "[[language]]\nname = \"makefile\"\nindent = { unit = \"\\t\" }\n", "set expandtab\n"
    );
    t_open(&env, "Makefile", "all:\n");
    keys(&env.fx, ":set tabstop 8<CR>Go<Tab>recipe<Esc>");
    FX_TEXT(&env.fx, "all:\n\trecipe\n");
    t_destroy(&env);
}

/** verifies interactive expandtab converts a make recipe indent to spaces. */
static void test_make_expandtab(void) {
    T env = { 0 };
    t_init(&env, "[[language]]\nname = \"makefile\"\nindent = { unit = \"\\t\" }\n", "");
    t_open(&env, "Makefile", "all:\n");
    keys(&env.fx, ":set expandtab<CR>Go<Tab>recipe<Esc>");
    FX_TEXT(&env.fx, "all:\n    recipe\n");
    t_destroy(&env);
}

/**
 * verifies block-only html comments wrap and unwrap the selected line.
 */
static void test_html_block_comment(void) {
    T env = { 0 };
    t_init(&env, "", "");
    t_open(&env, "page.html", "<p>hello</p>\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "<!--<p>hello</p>-->\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "<p>hello</p>\n");
    t_destroy(&env);
}

/**
 * verifies an existing block closer prevents ambiguous wrapping.
 */
static void test_html_block_close(void) {
    T env = { 0 };
    t_init(&env, "", "");
    t_open(&env, "page.html", "value --> text\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "value --> text\n");
    t_destroy(&env);

    t_init(&env, "", "");
    t_open(&env, "page.xml", "text-  \n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "text-  \n");
    t_destroy(&env);

    t_init(&env, "", "");
    t_open(&env, "page.html", ">hello\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, ">hello\n");
    t_destroy(&env);

    t_init(&env, "", "");
    t_open(&env, "page.html", "value --> text\n<p>ok</p>\n");
    FX_SET(&env.fx, 0, fwd(0, 24));
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "value --> text\n<!--<p>ok</p>-->\n");
    TEST_ASSERT(fx_message_is(&env.fx, "markup comment would close inside selected line"));
    t_destroy(&env);
}

/** verifies a haskell arrow operator is preserved while toggling comments. */
static void test_haskell_operator(void) {
    T env = { 0 };
    t_init(&env, "", "");
    t_open(&env, "main.hs", "do\n  --> second\n");
    keys(&env.fx, "j:toggle-comment<CR>");
    FX_TEXT(&env.fx, "do\n  -- --> second\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "do\n  --> second\n");
    t_open(&env, "unicode.hs", "--⊕ b\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "-- --⊕ b\n");
    t_open(&env, "unicode-cross.hs", "--× b\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "-- --× b\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "--× b\n");
    t_open(&env, "todo.hs", "--TODO\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "TODO\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "-- TODO\n");
    t_destroy(&env);
}

/** verifies blank selected lines do not prevent block comment toggling. */
static void test_css_blank_blocks(void) {
    T env = { 0 };
    t_init(&env, "", "");
    t_open(&env, "page.css", "a {}\n\nb {}\n");
    FX_SET(&env.fx, 0, fwd(0, 11));
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "/*a {}*/\n\n/*b {}*/\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "a {}\n\nb {}\n");
    t_destroy(&env);
}

/** verifies one overlapping delimiter does not cancel other selected lines. */
static void test_css_overlap(void) {
    T env = { 0 };
    t_init(&env, "", "");
    t_open(&env, "page.css", "/*/\na {}\n");
    FX_SET(&env.fx, 0, fwd(0, 8));
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "/*/\n/*a {}*/\n");
    t_destroy(&env);
}

/**
 * verifies existing block delimiters reject wrapping and ambiguous unwrapping.
 */
static void test_block_delimiter_safety(void) {
    T env = { 0 };
    t_init(&env, "", "");
    t_open(&env, "page.css", "/* a */\nb {}\n");
    FX_SET(&env.fx, 0, fwd(0, 13));
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, " a \n/*b {}*/\n");
    t_destroy(&env);

    t_init(&env, "", "");
    t_open(&env, "page.css", "a::before { content: \"/*\"; }\np {}\n");
    FX_SET(&env.fx, 0, fwd(29, 33));
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "a::before { content: \"/*\"; }\n/*p {}*/\n");
    t_destroy(&env);

    t_init(&env, "", "");
    t_open(&env, "page.css", "/*\nbody { display: none; }\n*/\n");
    FX_SET(&env.fx, 0, fwd(0, 2));
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "/*\nbody { display: none; }\n*/\n");
    t_destroy(&env);

    t_init(&env, "", "");
    t_open(&env, "page.css", "/* a */ b {} /* c */\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "/* a */ b {} /* c */\n");
    t_destroy(&env);
}

/**
 * verifies xml comments reject content that cannot appear inside a comment.
 */
static void test_xml_double_hyphen(void) {
    T env = { 0 };
    t_init(&env, "", "");
    t_open(&env, "page.xml", "<tag>foo--bar</tag>\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "<tag>foo--bar</tag>\n");
    TEST_ASSERT(message_has(&env, "would close inside selected line"));
    t_destroy(&env);

    t_init(&env, "", "");
    t_open(&env, "page.xml", "text-\n");
    keys(&env.fx, ":toggle-comment<CR>");
    FX_TEXT(&env.fx, "text-\n");
    TEST_ASSERT(message_has(&env, "would close inside selected line"));
    t_destroy(&env);
}

/**
 * verifies a partial language indent override inherits the other table field.
 */
static void test_indent_field_merge(void) {
    T env = { 0 };
    t_init(
        &env,
        "[[language]]\nname = \"ruby\"\nextensions = [\"rb\"]\n"
        "indent = { unit = \"   \" }\n",
        ""
    );
    t_open(&env, "main.rb", "puts 'ok'\n");
    const BufferSlot* slot = ws_focused_buffer(env.fx.ws);
    TEST_ASSERT(ws_buffer_layout(env.fx.ws, slot).tabstop == 2U);
    TEST_ASSERT(ws_indent_width(env.fx.ws, slot, 2U) == 3U);
    TEST_ASSERT(ws_buffer_expandtab(env.fx.ws, slot));
    t_destroy(&env);
}

/**
 * toggles the default comment form on a clean-profile language buffer.
 */
static void check_default_comment(T* env, const BuiltinLanguage* language) {
    char expected[128];
    const char* opener = language->line_comment;
    const char* closer = "";
    if (opener == nullptr) {
        opener = language->block_open;
        closer = language->block_close;
    }
    if (opener == nullptr) {
        keys(&env->fx, ":toggle-comment<CR>");
        FX_TEXT(&env->fx, "value\n");
        TEST_ASSERT(message_has(env, "no comment form for language"));
        return;
    }
    if (closer[0] == '\0') {
        test_fmt(expected, sizeof(expected), "%s value\n", opener);
    } else {
        test_fmt(expected, sizeof(expected), "%svalue%s\n", opener, closer);
    }
    keys(&env->fx, ":toggle-comment<CR>");
    fx_expect_text_at(static_cast(u32, __LINE__), &env->fx, expected);
    keys(&env->fx, ":toggle-comment<CR>");
    FX_TEXT(&env->fx, "value\n");
}

/**
 * opens every built-in language and checks its resolved name and indentation.
 */
static void test_builtin_language_open(void) {
    T env = { 0 };
    t_init(&env, "", "");
    for (u32 index = 0; index < language_defaults_count(); index += 1U) {
        const BuiltinLanguage* language = language_defaults_at(index);
        char path[128];
        if (language->extensions.count > 0U) {
            test_fmt(path, sizeof(path), "default-%u.%s", index, language->extensions.values[0]);
        } else {
            test_fmt(path, sizeof(path), "%s", language->filenames.values[0]);
        }
        t_open(&env, path, "value\n");
        ByteSlice name = slice_empty();
        BufferSlot* slot = ws_focused_buffer(env.fx.ws);
        TEST_ASSERT(ws_buffer_language(env.fx.ws, slot, &name));
        TEST_ASSERT(slice_eq(name, slice_from_cstr(language->name)));
        TEST_ASSERT(slot->indent.set);
        TEST_ASSERT(slot->indent.tab_width == language->tab_width);
        TEST_ASSERT(slot->indent.unit_len == strlen(language->indent_unit));
        TEST_ASSERT(memcmp(slot->indent.unit, language->indent_unit, slot->indent.unit_len) == 0);
        TEST_ASSERT(ws_buffer_expandtab(env.fx.ws, slot) == (language->indent_unit[0] != '\t'));
        ByteSlice comment = language_comment(slice_from_cstr(language->name));
        TEST_ASSERT((comment.len > 0U) == (language->line_comment != nullptr));
        check_default_comment(&env, language);
        if (slice_eq(slice_from_cstr(language->name), SLICE_LIT("makefile"))) {
            keys(&env.fx, "Go<Tab>recipe<Esc>");
            FX_TEXT(&env.fx, "value\n\trecipe\n");
        }
    }
    t_open(&env, "script.unknown", "#!/usr/bin/env fish\nvalue\n");
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(env.fx.ws, ws_focused_buffer(env.fx.ws), &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("fish")));
    t_destroy(&env);
}

static const TestCase CASES[] = {
    { "schema_parses", test_schema_parses },
    { "errors_skip_entry_and_report_lines", test_errors_skip_entries },
    { "syntax_error_has_line", test_syntax_error_line },
    { "edit_distance_is_bounded", test_edit_dist_bounded },
    { "suggest_picks_closest_and_is_capped", test_suggest_closest_cap },
    { "unknown_key_suggests_known_key", test_unknown_key_hint },
    { "unknown_key_far_has_no_hint", test_unknown_no_hint },
    { "issue_fields_and_column_jump", test_issue_column_jump },
    { "rc_issue_has_no_column", test_rc_nocol },
    { "warning_has_severity_and_glyph", test_warn_severity_glyph },
    { "warning_only_counts_as_warning", test_warning_only_counts },
    { "error_only_has_no_warning", test_error_only_message },
    { "mixed_reports_both_as_error", test_mixed_reports_error },
    { "no_problems_stays_quiet", test_no_problems_quiet },
    { "issue_overflow_is_reported", test_issue_overflow },
    { "issue_cap_exact_no_overflow_row", test_issue_cap_exact },
    { "edit_distance_length_bounds", test_edit_dist_bounds },
    { "reload_no_stale_issue_text", test_reload_no_stale },
    { "warnings_cannot_crowd_out_errors", test_warnings_capped },
    { "failed_store_rolls_back", test_failed_store_rollback },
    { "glyph_follows_icons_setting", test_glyph_follows_icons },
    { "warning_glyph_without_icons", test_warn_glyph_ascii },
    { "listed_keys_are_accepted", test_listed_keys_ok },
    { "missing_file_and_skip", test_missing_file_skip },
    { "merge_precedence", test_merge_precedence },
    { "toml_overrides_builtin_detection", test_toml_overrides_detect },
    { "declared_alias_name_authoritative", test_alias_name_wins },
    { "indent_applied", test_indent_tab_commands },
    { "tab_unit_language", test_tab_unit_language },
    { "dedent_progress_across_tab", test_dedent_across_tab },
    { "split_tabstop", test_split_tabstop },
    { "language_apply_keeps_view_cfg", test_keep_view_cfg },
    { "set_overrides_language_indent", test_set_overrides_indent },
    { "formatter_through_filter", test_formatter_filter },
    { "formatter_alias_isolation", test_fmt_alias_save },
    { "format_on_save_external", test_fmt_save_external },
    { "format_on_save_failing_formatter", test_save_fail_writes },
    { "format_on_save_timeout", test_fmt_save_timeout },
    { "format_on_save_wq", test_save_wq_quits },
    { "format_on_save_wq_warning", test_save_wq_warning },
    { "format_on_save_close", test_deferred_close },
    { "server_config", test_server_config_lsp },
    { "lsp_format_indent", test_lsp_fmt_indent },
    { "format_on_save_lsp", test_fmt_save_lsp },
    { "prefer_formatter", test_prefer_formatter },
    { "reload", test_reload_reapplies_all },
    { "orthogonal_skip_flags", test_orthogonal_skip_flags },
    { "rc_errors_combine_and_reload", test_rc_errors_reload },
    { "rc_cpp_indent", test_rc_cpp_indent },
    { "rc_tabstop_preserves_unit", test_rc_tabstop_unit },
    { "rc_expandtab_uses_tab_width", test_rc_expandtab_width },
    { "expandtab_keeps_space_unit", test_expandtab_space },
    { "rc_wide_indent", test_rc_wide_indent },
    { "shebang_priority", test_shebang_priority },
    { "reload_shebang", test_reload_shebang },
    { "shebang_edit", test_shebang_edit },
    { "registry_name_ownership", test_registry_name_ownership },
    { "reload_clears_syntax_override", test_reload_custom },
    { "script_path_names", test_script_path_names },
    { "script_explicit_rule", test_script_explicit_rule },
    { "script_settings_aliases", test_script_settings_aliases },
    { "syntax_comment_language", test_syntax_comment_language },
    { "make_after_tabstop", test_make_after_tabstop },
    { "make_interactive_expandtab", test_make_expandtab },
    { "html_block_comment", test_html_block_comment },
    { "html_block_close", test_html_block_close },
    { "haskell_operator", test_haskell_operator },
    { "css_blank_block_lines", test_css_blank_blocks },
    { "css_overlapping_delimiters", test_css_overlap },
    { "block_delimiter_safety", test_block_delimiter_safety },
    { "xml_double_hyphen", test_xml_double_hyphen },
    { "indent_field_merge", test_indent_field_merge },
    { "builtin_language_open", test_builtin_language_open },
};

/**
 * resolve the fake lsp binary path, initialize toml runtime, and run all config tests.
 *
 * @param argc argument count
 * @param argv argument vector carrying the fake lsp binary path at index 1
 * @return zero on success or two when the fake lsp path argument is missing
 */
int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: test_languages_toml <fake_lsp>\n");
        return 2;
    }
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 14, &scratch) == STATUS_OK);
    ByteBuffer* real = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &real) == STATUS_OK);
    TEST_ASSERT(fs_resolve_path(scratch, slice_from_cstr(argv[1]), real) == STATUS_OK);
    u64 real_len = byte_buffer_length(real);
    TEST_ASSERT(real_len < sizeof(g_fake_path));
    memcpy(g_fake_path, byte_buffer_data(real), real_len);
    g_fake_path[real_len] = 0;
    byte_buffer_destroy(real);
    arena_destroy(scratch);
    toml_runtime_init();
    test_run_all(CASES, static_cast(u32, sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
