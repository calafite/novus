/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-28
 */

#include "buffer/buffer.h"
#include "config/config.h"
#include "config/langconf.h"
#include "config/toml_doc.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/config_bridge.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/filter.h"
#include "editor/keymap.h"
#include "editor/picker.h"
#include "workspace_internal.h"
#include "grammar/grammar.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "selection/selection.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

constexpr uint64_t GUARD_NS = 15ULL * 1000000000ULL;
constexpr int32_t PUMP_MS = 10;
constexpr uint32_t POLL_CAP = LSP_POLL_CAP + 3U * FILTER_JOBS_MAX;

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

static void write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}

static void read_file(const char* path, ByteBuffer* out) {
    byte_buffer_clear(out);
    FILE* f = fopen(path, "rb");
    if (f == nullptr) {
        return;
    }
    uint8_t chunk[4096];
    size_t n = 0;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        TEST_ASSERT(byte_buffer_append(out, slice_from_parts(chunk, n)) == STATUS_OK);
    }
    fclose(f);
}

static bool file_is(const char* path, const char* expect) {
    ByteBuffer* data = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &data) == STATUS_OK);
    read_file(path, data);
    bool same = slice_eq(byte_buffer_slice(data), slice_from_cstr(expect));
    byte_buffer_destroy(data);
    return same;
}

static uint64_t count_sub(const char* path, const char* needle) {
    ByteBuffer* data = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &data) == STATUS_OK);
    read_file(path, data);
    const u8* buf = byte_buffer_data(data);
    uint64_t len = byte_buffer_length(data);
    uint64_t found = 0;
    uint64_t n = strlen(needle);
    for (uint64_t i = 0; i + n <= len; i += 1U) {
        if (memcmp(buf + i, needle, n) == 0) {
            found += 1U;
        }
    }
    byte_buffer_destroy(data);
    return found;
}

static bool message_has(const T* t, const char* needle) {
    ByteSlice msg = slice_from_parts(t->fx.ws->msg_log->message, t->fx.ws->msg_log->message_len);
    ByteSlice want = slice_from_cstr(needle);
    for (uint64_t i = 0; i + want.len <= msg.len; i += 1U) {
        if (slice_eq(slice_sub(msg, i, i + want.len), want)) {
            return true;
        }
    }
    return false;
}

static void pump(T* t) {
    PollEntry fds[POLL_CAP];
    uint32_t editor_count = editor_poll_fds(t->fx.ws, fds, POLL_CAP);
    uint32_t count = editor_count;
    count += lsp_poll_fds(t->fx.ws->lsp, fds + count, POLL_CAP - count);
    int32_t timeout = PUMP_MS;
    int32_t fmt = config_format_timeout_ms(config_bridge_port(t->fx.ws), fs_monotonic_ns());
    if (fmt >= 0 && fmt < timeout) {
        timeout = fmt;
    }
    bool expired = false;
    TEST_ASSERT(poll_wait(fds, count, timeout, &expired) == STATUS_OK);
    bool changed = false;
    TEST_ASSERT(editor_handle_poll(t->fx.ws, fds, editor_count, &changed) == STATUS_OK);
    TEST_ASSERT(lsp_handle_poll(t->fx.ws->lsp, &changed) == STATUS_OK);
    arena_reset(t->fx.frame);
    TEST_ASSERT(
        config_format_service(config_bridge_port(t->fx.ws), t->fx.frame, fs_monotonic_ns())
        == STATUS_OK
    );
}

#define WAIT_UNTIL(t, cond) \
    do { \
        uint64_t wait_start_ = fs_monotonic_ns(); \
        while (!(cond)) { \
            if (fs_monotonic_ns() - wait_start_ >= GUARD_NS) { \
                fprintf( \
                    stderr, "message: %.*s\n", (int)(t)->fx.ws->msg_log->message_len, \
                    (const char*)(t)->fx.ws->msg_log->message \
                ); \
                test_fail_at(__FILE__, (uint32_t)__LINE__, "timed out: " #cond); \
            } \
            pump(t); \
        } \
    } while (0)

static ExecStatus ex(T* t, const char* line) {
    arena_reset(t->fx.frame);
    return ex_exec_line(t->fx.ws, t->fx.frame, slice_from_cstr(line));
}

static void exf(T* t, const char* fmt, const char* a) {
    char line[2048];
    int32_t n = snprintf(line, sizeof(line), fmt, a);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(line));
    TEST_ASSERT(ex(t, line) == STATUS_OK);
}

static void path_in(T* t, char* out, size_t cap, const char* name) {
    int32_t n = snprintf(out, cap, "%s/%s", t->dir, name);
    TEST_ASSERT(n > 0 && (size_t)n < cap);
}

static ExecStatus load_flags(T* t, bool skip_rc, bool skip_languages) {
    arena_reset(t->fx.frame);
    ConfigLoadSpec spec = {
        .languages_path = slice_from_cstr(t->toml),
        .rc_path = slice_from_cstr(t->rc),
        .skip_rc = skip_rc,
        .skip_languages = skip_languages,
    };
    return config_load(config_bridge_port(t->fx.ws), t->fx.frame, &spec);
}

static ExecStatus load(T* t, bool skip) {
    return load_flags(t, skip, skip);
}

static void t_init(T* t, const char* toml, const char* rc) {
    *t = (T){ 0 };
    char tmpl[] = "/tmp/novus_lang_XXXXXX";
    TEST_ASSERT(mkdtemp(tmpl) != nullptr);
    TEST_ASSERT(strlen(tmpl) < sizeof(t->dir));
    strcpy(t->dir, tmpl);
    path_in(t, t->toml, sizeof(t->toml), "languages.toml");
    path_in(t, t->rc, sizeof(t->rc), "rc");
    path_in(t, t->log, sizeof(t->log), "log");
    path_in(t, t->doc, sizeof(t->doc), "doc");
    path_in(t, t->ctl, sizeof(t->ctl), "ctl");
    char mk[400];
    snprintf(mk, sizeof(mk), "mkdir -p '%s/resp'", t->dir);
    TEST_ASSERT(system(mk) == 0);
    write_file(t->toml, toml);
    write_file(t->rc, rc);
    fx_init_sized(&t->fx, "", 8, 120);
    TEST_ASSERT(load(t, false) == STATUS_OK);
}

static void t_destroy(T* t) {
    lsp_shutdown_all(t->fx.ws->lsp, 500);
    fx_destroy(&t->fx);
    char cmd[400];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", t->dir);
    TEST_ASSERT(system(cmd) == 0);
}

static void t_open(T* t, const char* name, const char* content) {
    char path[400];
    path_in(t, path, sizeof(path), name);
    write_file(path, content);
    exf(t, "e %s", path);
    fx_view(&t->fx)->cfg.show_line_numbers = false;
    fx_view(&t->fx)->cfg.wordwrap = false;
}

static const LangEntry* entry(T* t, const char* name) {
    return langconf_find(t->fx.ws->langconf, slice_from_cstr(name));
}

static bool errors_have(T* t, const char* needle) {
    ByteSlice all = langconf_errors(t->fx.ws->langconf);
    ByteSlice want = slice_from_cstr(needle);
    for (uint64_t i = 0; i + want.len <= all.len; i += 1U) {
        if (slice_eq(slice_sub(all, i, i + want.len), want)) {
            return true;
        }
    }
    return false;
}

/* checks the case: schema parses. */
static void test_schema_parses(void) {
    T t;
    t_init(
        &t,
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
    TEST_ASSERT(langconf_error_count(t.fx.ws->langconf) == 0);
    const LangEntry* e = entry(&t, "zlang");
    TEST_ASSERT(e != nullptr);
    ByteSlice comment = langconf_entry_comment(e);
    TEST_ASSERT(comment.len == 2 && memcmp(comment.ptr, "//", 2) == 0);
    LangIndent indent = langconf_entry_indent(e);
    TEST_ASSERT(indent.set && indent.tab_width == 2 && indent.unit_len == 2);
    TEST_ASSERT(indent.expandtab);
    TEST_ASSERT(langconf_autosave(e));
    TEST_ASSERT(slice_eq(langconf_entry_formatter(e), slice_from_cstr("'fmt' '-w'")));
    const LangServerDef* def = langconf_server_find(t.fx.ws->langconf, slice_from_cstr("fake"));
    TEST_ASSERT(def != nullptr);
    TEST_ASSERT(
        slice_eq(langconf_server_command(def), slice_from_cstr("'srv' '--stdio' 'it'\\''s'"))
    );
    TEST_ASSERT(slice_eq(langconf_server_json(def), slice_from_cstr("{\"level\":3}")));
    const GrammarRegistry* reg = t.fx.ws->grammars;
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
    uint32_t cfg = lsp_config_find(t.fx.ws->lsp, slice_from_cstr("zlang"));
    TEST_ASSERT(cfg != LSP_CONFIG_NONE);
    t_destroy(&t);
}

/* checks the case: errors skip entry and report lines. */
static void test_errors_skip_entry_and_report_lines(void) {
    T t;
    t_init(
        &t,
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
    TEST_ASSERT(langconf_error_count(t.fx.ws->langconf) == 5);
    TEST_ASSERT(errors_have(&t, "languages.toml:4: language.bad.indent.tab_width"));
    TEST_ASSERT(errors_have(&t, "languages.toml:7: language.worse.comment"));
    TEST_ASSERT(errors_have(&t, "languages.toml:14: language.typo.indnt: unknown key"));
    TEST_ASSERT(errors_have(&t, "language[5]"));
    TEST_ASSERT(errors_have(&t, "language_server.s"));
    TEST_ASSERT(entry(&t, "bad") == nullptr);
    TEST_ASSERT(entry(&t, "worse") == nullptr);
    TEST_ASSERT(entry(&t, "good") != nullptr);
    TEST_ASSERT(!grammar_id_is_null(
        grammar_detect_declared(t.fx.ws->grammars, slice_from_cstr("a.gd"), slice_empty())
    ));
    TEST_ASSERT(grammar_id_is_null(
        grammar_detect_declared(t.fx.ws->grammars, slice_from_cstr("a.bd"), slice_empty())
    ));
    TEST_ASSERT(message_has(&t, "config: 5 errors"));
    TEST_ASSERT(message_has(&t, "languages.toml:17:"));
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(t.fx.ws->picker.kind == PICKER_LOCATIONS);
    TEST_ASSERT(picker_item_count(&t.fx.ws->picker) == 5U);
    const PickerItem* first_item = picker_item_at(&t.fx.ws->picker, 0U);
    TEST_ASSERT(slice_eq(picker_item_path(&t.fx.ws->picker, first_item), slice_from_cstr(t.toml)));
    keys(&t.fx, "<Down><CR>");
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_NORMAL);
    uint64_t line_idx = 0;
    uint64_t line_start = 0;
    TEST_ASSERT(
        buffer_line_at(
            fx_buf_c(&t.fx), sel_set_primary(fx_view_c(&t.fx)->sel).head, &line_idx, &line_start
        )
        == STATUS_OK
    );
    TEST_ASSERT(line_idx == 3U);
    t_destroy(&t);
}

static bool slice_is(ByteSlice got, const char* want) {
    return slice_eq(got, slice_from_cstr(want));
}

/* checks the case: issue fields and column jump. */
static void test_issue_fields_and_column_jump(void) {
    T t;
    t_init(
        &t,
        "[[language]]\n"
        "name = \"bad\"\n"
        "indent = { tab_width = 99 }\n",
        ""
    );
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 1U);
    ConfigIssue issue = langconf_issue_at(conf, 0U);
    TEST_ASSERT(slice_is(issue.path, t.toml));
    TEST_ASSERT(issue.line == 3U);
    TEST_ASSERT(issue.col > 1U);
    TEST_ASSERT(issue.severity == CONFIG_SEVERITY_ERROR);
    TEST_ASSERT(slice_is(issue.key, "language.bad.indent.tab_width"));
    TEST_ASSERT(slice_is(issue.message, "expected an integer from 1 to 32"));
    TEST_ASSERT(errors_have(&t, "languages.toml:3: language.bad.indent.tab_width: expected"));

    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_PICKER);
    keys(&t.fx, "<CR>");
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_NORMAL);
    uint64_t line_idx = 0;
    uint64_t line_start = 0;
    uint64_t head = sel_set_primary(fx_view_c(&t.fx)->sel).head;
    TEST_ASSERT(buffer_line_at(fx_buf_c(&t.fx), head, &line_idx, &line_start) == STATUS_OK);
    TEST_ASSERT(line_idx == 2U);
    TEST_ASSERT(head - line_start == (uint64_t)issue.col - 1U);
    t_destroy(&t);
}

/* checks the case: rc issue has no column. */
static void test_rc_issue_has_no_column(void) {
    T t;
    t_init(&t, "", "set tabstop 6\nunknown_command\n");
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 1U);
    ConfigIssue issue = langconf_issue_at(conf, 0U);
    TEST_ASSERT(issue.line == 2U);
    TEST_ASSERT(issue.col == 0U);
    TEST_ASSERT(issue.severity == CONFIG_SEVERITY_ERROR);
    TEST_ASSERT(issue.key.len == 0);
    TEST_ASSERT(slice_is(issue.message, "unknown command"));
    t_destroy(&t);
}

/* checks the case: warning has severity and glyph. */
static void test_warning_has_severity_and_glyph(void) {
    if (!lsp_supported()) {
        return;
    }
    T t;
    t_init(
        &t,
        "[language_server.a]\n"
        "command = \"x\"\n"
        "[language_server.b]\n"
        "command = \"y\"\n"
        "[[language]]\n"
        "name = \"multi\"\n"
        "language_servers = [\"a\", \"b\"]\n",
        ""
    );
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 1U);
    ConfigIssue issue = langconf_issue_at(conf, 0U);
    TEST_ASSERT(issue.severity == CONFIG_SEVERITY_WARNING);
    TEST_ASSERT(slice_is(issue.message, "only the first language server is used"));
    TEST_ASSERT(entry(&t, "multi") != nullptr);
    t.fx.ws->options.ui.icons = true;
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    TEST_ASSERT(picker_item_count(&t.fx.ws->picker) == 1U);
    ByteSlice label = picker_item_label(&t.fx.ws->picker, picker_item_at(&t.fx.ws->picker, 0U));
    TEST_ASSERT(slice_starts_with(label, slice_from_cstr("\xE2\x96\xB2 ")));
    keys(&t.fx, "<Esc>");
    t_destroy(&t);
}

/* checks the case: edit distance is bounded. */
static void test_edit_distance_is_bounded(void) {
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
    ByteSlice big = slice_from_parts((const uint8_t*)long_text, sizeof(long_text));
    TEST_ASSERT(langconf_edit_distance(big, big, 2U) == 3U);
}

/* checks the case: suggest picks closest and is capped. */
static void test_suggest_picks_closest_and_is_capped(void) {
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
    for (uint32_t i = 0; i < LANGCONF_SUGGEST_CANDIDATES_MAX; i += 1U) {
        many[i] = slice_from_cstr("qqqqqqqq");
    }
    many[LANGCONF_SUGGEST_CANDIDATES_MAX] = slice_from_cstr("indent");
    TEST_ASSERT(!langconf_suggest(
        slice_from_cstr("indnt"), many, LANGCONF_SUGGEST_CANDIDATES_MAX + 1U, &hint
    ));
}

/* checks the case: unknown key suggests known key. */
static void test_unknown_key_suggests_known_key(void) {
    T t;
    t_init(
        &t,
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
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 3U);
    TEST_ASSERT(slice_is(langconf_issue_at(conf, 0U).message, "unknown key; did you mean indent?"));
    TEST_ASSERT(
        slice_is(langconf_issue_at(conf, 1U).message, "unknown key; did you mean tab_width?")
    );
    TEST_ASSERT(
        slice_is(langconf_issue_at(conf, 2U).message, "unknown key; did you mean language_server?")
    );
    TEST_ASSERT(errors_have(&t, "language.typo.indnt: unknown key; did you mean indent?"));
    t_destroy(&t);
}

/* checks the case: unknown key far from all has no hint. */
static void test_unknown_key_far_from_all_has_no_hint(void) {
    T t;
    t_init(&t, "[[language]]\nname = \"far\"\nunrelated_setting = 2\n", "");
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 1U);
    TEST_ASSERT(slice_is(langconf_issue_at(conf, 0U).message, "unknown key"));
    t_destroy(&t);
}

/* checks the case: syntax error has line. */
static void test_syntax_error_has_line(void) {
    T t;
    t_init(&t, "[[language]]\nname = \"a\"\nextensions = [\n", "");
    TEST_ASSERT(langconf_error_count(t.fx.ws->langconf) == 1);
    TEST_ASSERT(errors_have(&t, "languages.toml:"));
    TEST_ASSERT(message_has(&t, "languages.toml:"));
    t_destroy(&t);
}

/* checks the case: missing file is silent and skip ignores it. */
static void test_missing_file_is_silent_and_skip_ignores_it(void) {
    T t;
    t_init(&t, "", "");
    TEST_ASSERT(unlink(t.toml) == 0);
    TEST_ASSERT(load(&t, false) == STATUS_OK);
    TEST_ASSERT(langconf_error_count(t.fx.ws->langconf) == 1);
    write_file(t.toml, "[[language]]\nname = \"zlang\"\ncomment = \"#\"\n");
    TEST_ASSERT(load(&t, true) == STATUS_OK);
    TEST_ASSERT(entry(&t, "zlang") == nullptr);
    TEST_ASSERT(load(&t, false) == STATUS_OK);
    TEST_ASSERT(entry(&t, "zlang") != nullptr);
    t_destroy(&t);
}

/* checks the case: merge precedence. */
static void test_merge_precedence(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nroots = [\"toml.marker\"]\n"
        "language_servers = [\"one\"]\n"
        "[language_server.one]\ncommand = \"from-toml\"\n",
        "language zlang ext qq\nlsp zlang from-rc\n"
    );
    const GrammarRegistry* reg = t.fx.ws->grammars;
    TEST_ASSERT(
        grammar_id_is_null(grammar_detect_declared(reg, slice_from_cstr("a.zz"), slice_empty()))
    );
    TEST_ASSERT(
        !grammar_id_is_null(grammar_detect_declared(reg, slice_from_cstr("a.qq"), slice_empty()))
    );
    uint32_t cfg = lsp_config_find(t.fx.ws->lsp, slice_from_cstr("zlang"));
    TEST_ASSERT(cfg != LSP_CONFIG_NONE);
    LspConfigInfo cfg_info = { 0 };
    TEST_ASSERT(lsp_config_info(t.fx.ws->lsp, cfg, &cfg_info));
    TEST_ASSERT(slice_eq(cfg_info.command, slice_from_cstr("from-rc")));
    TEST_ASSERT(cfg_info.has_markers);
    t_destroy(&t);
}

/* checks the case: toml overrides builtin detection. */
static void test_toml_overrides_builtin_detection(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"mine\"\nextensions = [\"c\"]\nindent = { tab_width = 3, unit = \"  "
        " \" }\n",
        ""
    );
    t_open(&t, "a.c", "int x;\n");
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(t.fx.ws, fx_slot(&t.fx), &name));
    TEST_ASSERT(slice_eq(name, slice_from_cstr("mine")));
    TEST_ASSERT(fx_view(&t.fx)->cfg.tabstop == 3);
    t_destroy(&t);
}

/* checks the case: declared alias name stays authoritative. */
static void test_declared_alias_name_stays_authoritative(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"cpp\"\nextensions = [\"cc\"]\nindent = { tab_width = 2, unit = \"  "
        "\" }\n",
        ""
    );
    t_open(&t, "a.cc", "int x;\n");
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(t.fx.ws, fx_slot(&t.fx), &name));
    TEST_ASSERT(slice_eq(name, slice_from_cstr("cpp")));
    TEST_ASSERT(fx_slot(&t.fx)->indent.set);
    TEST_ASSERT(fx_view(&t.fx)->cfg.tabstop == 2);
    t_destroy(&t);
}

/* checks the case: indent applied to tab and indent commands. */
static void test_indent_applied_to_tab_and_indent_commands(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 2, unit = "
        "\"  \" }\n",
        ""
    );
    t_open(&t, "a.zz", "a\n");
    TEST_ASSERT(fx_view(&t.fx)->cfg.tabstop == 2);
    keys(&t.fx, "i<Tab>x<Esc>");
    FX_TEXT(&t.fx, "  xa\n");
    keys(&t.fx, "0>");
    FX_TEXT(&t.fx, "    xa\n");
    keys(&t.fx, "<");
    FX_TEXT(&t.fx, "  xa\n");
    t_destroy(&t);
}

/* checks the case: tab unit language. */
static void test_tab_unit_language(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 8, unit = "
        "\"\\t\" }\n",
        ""
    );
    t_open(&t, "a.zz", "a\n");
    keys(&t.fx, "i<Tab><Esc>");
    FX_TEXT(&t.fx, "\ta\n");
    TEST_ASSERT(fx_view(&t.fx)->cfg.tabstop == 8);
    t_destroy(&t);
}

/* checks the case: dedent always progresses across tab. */
static void test_dedent_always_progresses_across_tab(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 2, unit = "
        "\"  \" }\n",
        ""
    );
    t_open(&t, "a.zz", "\tx\n");
    keys(&t.fx, "<");
    FX_TEXT(&t.fx, "x\n");
    t_destroy(&t);
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 4, unit = "
        "\"    \" }\n",
        ""
    );
    t_open(&t, "a.zz", "\t\tx\n");
    keys(&t.fx, "<");
    FX_TEXT(&t.fx, "\tx\n");
    t_destroy(&t);
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 4, unit = "
        "\"    \" }\n",
        ""
    );
    t_open(&t, "a.zz", "  \tx\n");
    keys(&t.fx, "<");
    FX_TEXT(&t.fx, "x\n");
    t_destroy(&t);
}

/* checks the case: split takes tabstop from new buffer. */
static void test_split_takes_tabstop_from_new_buffer(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 2, unit = "
        "\"  \" }\n",
        ""
    );
    t_open(&t, "plain.txt", "p\n");
    TEST_ASSERT(fx_view(&t.fx)->cfg.tabstop == t.fx.ws->options.layout.tabstop);
    exf(&t, "vsplit %s", t.toml);
    char path[400];
    path_in(&t, path, sizeof(path), "b.zz");
    write_file(path, "b\n");
    exf(&t, "e %s", path);
    TEST_ASSERT(fx_view(&t.fx)->cfg.tabstop == 2);
    t_destroy(&t);
}

/* checks the case: language apply keeps view cfg. */
static void test_language_apply_keeps_view_cfg(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 2, unit = "
        "\"  \" }\n",
        ""
    );
    t_open(&t, "a.zz", "a\n");
    fx_view(&t.fx)->cfg.wordwrap = true;
    fx_view(&t.fx)->cfg.show_line_numbers = true;
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&t, "config reloaded"));
    TEST_ASSERT(fx_view(&t.fx)->cfg.wordwrap);
    TEST_ASSERT(fx_view(&t.fx)->cfg.show_line_numbers);
    TEST_ASSERT(fx_view(&t.fx)->cfg.tabstop == 2);
    t_destroy(&t);
}

/* checks the case: set overrides language indent. */
static void test_set_overrides_language_indent(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nindent = { tab_width = 2, unit = "
        "\"  \" }\n",
        ""
    );
    t_open(&t, "a.zz", "a\n");
    TEST_ASSERT(ex(&t, "set tabstop 6") == STATUS_OK);
    TEST_ASSERT(fx_view(&t.fx)->cfg.tabstop == 6);
    TEST_ASSERT(!fx_slot(&t.fx)->indent.set);
    keys(&t.fx, "i<Tab><Esc>");
    FX_TEXT(&t.fx, "      a\n");
    TEST_ASSERT(ex(&t, "set noexpandtab") == STATUS_OK);
    keys(&t.fx, "0i<Tab><Esc>");
    FX_TEXT(&t.fx, "      \ta\n");
    t_destroy(&t);
}

/* checks the case: formatter runs through filter. */
static void test_formatter_runs_through_filter(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\n"
        "formatter = { command = \"tr\", args = [\"a-z\", \"A-Z\"] }\n",
        ""
    );
    t_open(&t, "a.zz", "hello\nworld\n");
    TEST_ASSERT(ex(&t, "format") == STATUS_OK);
    WAIT_UNTIL(&t, !editor_has_filter(t.fx.ws));
    FX_TEXT(&t.fx, "HELLO\nWORLD\n");
    keys(&t.fx, "u");
    FX_TEXT(&t.fx, "hello\nworld\n");
    t_destroy(&t);
}

/* checks the case: format on save external. */
static void test_format_on_save_external(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nformat_on_save = true\n"
        "formatter = { command = \"tr\", args = [\"a-z\", \"A-Z\"] }\n",
        ""
    );
    t_open(&t, "a.zz", "hello\n");
    char path[400];
    path_in(&t, path, sizeof(path), "a.zz");
    keys(&t.fx, "ix<Esc>");
    TEST_ASSERT(ex(&t, "w") == STATUS_OK);
    WAIT_UNTIL(&t, file_is(path, "XHELLO\n"));
    FX_TEXT(&t.fx, "XHELLO\n");
    WAIT_UNTIL(&t, format_state_phase(t.fx.ws->fmtsave) == FMTSAVE_IDLE);
    t_destroy(&t);
}

/* checks the case: format on save failing formatter still saves. */
static void test_format_on_save_failing_formatter_still_saves(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nformat_on_save = true\n"
        "formatter = { command = \"false\" }\n",
        ""
    );
    t_open(&t, "a.zz", "hello\n");
    char path[400];
    path_in(&t, path, sizeof(path), "a.zz");
    keys(&t.fx, "ix<Esc>");
    TEST_ASSERT(ex(&t, "w") == STATUS_OK);
    WAIT_UNTIL(&t, file_is(path, "xhello\n"));
    t_destroy(&t);
}

/* checks the case: format on save timeout is bounded. */
static void test_format_on_save_timeout_is_bounded(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nformat_on_save = true\n"
        "formatter = { command = \"sleep\", args = [\"30\"] }\n",
        ""
    );
    t_open(&t, "a.zz", "hello\n");
    char path[400];
    path_in(&t, path, sizeof(path), "a.zz");
    keys(&t.fx, "ix<Esc>");
    TEST_ASSERT(ex(&t, "w") == STATUS_OK);
    TEST_ASSERT(format_state_phase(t.fx.ws->fmtsave) == FMTSAVE_WAITING);
    format_set_deadline(t.fx.ws->fmtsave, fs_monotonic_ns());
    WAIT_UNTIL(&t, file_is(path, "xhello\n"));
    TEST_ASSERT(message_has(&t, "timed out"));
    t_destroy(&t);
}

/* checks the case: format on save wq quits after write. */
static void test_format_on_save_wq_quits_after_write(void) {
    T t;
    t_init(
        &t,
        "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\nformat_on_save = true\n"
        "formatter = { command = \"tr\", args = [\"a-z\", \"A-Z\"] }\n",
        ""
    );
    t_open(&t, "a.zz", "hello\n");
    char path[400];
    path_in(&t, path, sizeof(path), "a.zz");
    TEST_ASSERT(ex(&t, "wq") == STATUS_OK);
    TEST_ASSERT(!t.fx.ws->modal.quit_requested);
    WAIT_UNTIL(&t, t.fx.ws->modal.quit_requested);
    TEST_ASSERT(file_is(path, "HELLO\n"));
    t_destroy(&t);
}

static void write_server_toml(T* t, const char* extra_config, const char* extra_lang) {
    char text[4096];
    snprintf(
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
        g_fake_path, t->log, t->doc, t->ctl, t->dir, extra_config, extra_lang
    );
    write_file(t->toml, text);
}

static bool doc_open(T* t) {
    return lsp_doc_state(fx_slot(&t->fx)->lsp) == LSP_DOC_OPEN;
}

/* checks the case: server config reaches initialize and configuration. */
static void test_server_config_reaches_initialize_and_configuration(void) {
    T t;
    t_init(&t, "", "");
    write_server_toml(&t, "alpha = { beta = 7 }\nname = \"x\"", "");
    TEST_ASSERT(load(&t, false) == STATUS_OK);
    TEST_ASSERT(langconf_error_count(t.fx.ws->langconf) == 0);
    t_open(&t, "a.fk", "x\n");
    WAIT_UNTIL(&t, doc_open(&t));
    TEST_ASSERT(
        count_sub(t.log, "\"initializationOptions\":{\"alpha\":{\"beta\":7},\"name\":\"x\"}") == 1U
    );
    write_file(
        t.ctl, "request workspace/configuration {\"items\":[{\"section\":\"alpha.beta\"},"
               "{\"section\":\"name\"},{\"section\":\"missing\"}]}\n"
    );
    WAIT_UNTIL(&t, count_sub(t.log, "\"result\":[7,\"x\",null]") == 1U);
    t_destroy(&t);
}

/* checks the case: lsp format sends language indent. */
static void test_lsp_format_sends_language_indent(void) {
    T t;
    t_init(&t, "", "");
    write_server_toml(&t, "", "");
    TEST_ASSERT(load(&t, false) == STATUS_OK);
    t_open(&t, "a.fk", "a  b\n");
    WAIT_UNTIL(&t, doc_open(&t));
    char resp[400];
    path_in(&t, resp, sizeof(resp), "resp/textDocument_formatting");
    write_file(
        resp, "[{\"range\":{\"start\":{\"line\":0,\"character\":1},\"end\":{\"line\":0,"
              "\"character\":3}},\"newText\":\" \"}]"
    );
    TEST_ASSERT(ex(&t, "format") == STATUS_OK);
    WAIT_UNTIL(&t, buffer_total_bytes(fx_buf_c(&t.fx)) == 4U);
    FX_TEXT(&t.fx, "a b\n");
    TEST_ASSERT(count_sub(t.log, "\"tabSize\":2") == 1U);
    TEST_ASSERT(count_sub(t.log, "\"insertSpaces\":true") == 1U);
    t_destroy(&t);
}

/* checks the case: format on save via lsp. */
static void test_format_on_save_via_lsp(void) {
    T t;
    t_init(&t, "", "");
    write_server_toml(&t, "", "format_on_save = true");
    TEST_ASSERT(load(&t, false) == STATUS_OK);
    t_open(&t, "a.fk", "a  b\n");
    WAIT_UNTIL(&t, doc_open(&t));
    char resp[400];
    path_in(&t, resp, sizeof(resp), "resp/textDocument_formatting");
    write_file(
        resp, "[{\"range\":{\"start\":{\"line\":0,\"character\":1},\"end\":{\"line\":0,"
              "\"character\":3}},\"newText\":\" \"}]"
    );
    char path[400];
    path_in(&t, path, sizeof(path), "a.fk");
    TEST_ASSERT(ex(&t, "w") == STATUS_OK);
    WAIT_UNTIL(&t, file_is(path, "a b\n"));
    t_destroy(&t);
}

/* checks the case: prefer formatter over lsp. */
static void test_prefer_formatter_over_lsp(void) {
    T t;
    t_init(&t, "", "");
    write_server_toml(
        &t, "",
        "prefer_formatter = true\nformatter = { command = \"tr\", args = [\"a-z\", \"A-Z\"] }"
    );
    TEST_ASSERT(load(&t, false) == STATUS_OK);
    t_open(&t, "a.fk", "abc\n");
    WAIT_UNTIL(&t, doc_open(&t));
    TEST_ASSERT(ex(&t, "format") == STATUS_OK);
    WAIT_UNTIL(&t, !editor_has_filter(t.fx.ws));
    FX_TEXT(&t.fx, "ABC\n");
    TEST_ASSERT(count_sub(t.log, "textDocument/formatting") == 0U);
    t_destroy(&t);
}

/* checks the case: reload reapplies everything. */
static void test_reload_reapplies_everything(void) {
    T t;
    t_init(&t, "", "map normal Q \":set tabstop 9\"\nset tabstop 7\n");
    TEST_ASSERT(t.fx.ws->options.layout.tabstop == 7);
    keys(&t.fx, "Q");
    TEST_ASSERT(t.fx.ws->options.layout.tabstop == 9);
    write_server_toml(&t, "v = 1", "");
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&t, "config reloaded"));
    t_open(&t, "a.fk", "x\n");
    WAIT_UNTIL(&t, doc_open(&t));
    TEST_ASSERT(count_sub(t.log, "\"method\":\"initialize\"") == 1U);
    TEST_ASSERT(fx_view(&t.fx)->cfg.tabstop == 2);

    write_file(t.rc, "set tabstop 3\n");
    write_server_toml(&t, "v = 1", "");
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&t, "config reloaded"));
    TEST_ASSERT(t.fx.ws->options.layout.tabstop == 3);
    TEST_ASSERT(fx_view(&t.fx)->cfg.tabstop == 2);
    TEST_ASSERT(count_sub(t.log, "\"method\":\"initialize\"") == 1U);

    write_server_toml(&t, "v = 2", "");
    write_file(t.rc, "");
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&t, "config reloaded"));
    TEST_ASSERT(t.fx.ws->options.layout.tabstop == 4);
    keys(&t.fx, "Q");
    TEST_ASSERT(t.fx.ws->options.layout.tabstop == 4);
    WAIT_UNTIL(&t, count_sub(t.log, "\"method\":\"initialize\"") == 2U);
    WAIT_UNTIL(&t, doc_open(&t));
    TEST_ASSERT(count_sub(t.log, "\"initializationOptions\":{\"v\":2}") == 1U);

    write_file(
        t.toml,
        "[[language]]\nname = \"fk\"\nextensions = [\"fk\"]\nindent = { tab_width = 5, unit = \"   "
        "  \" }\nbogus = 1\n"
    );
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&t, "config: 1 error"));
    TEST_ASSERT(fx_view(&t.fx)->cfg.tabstop == 4);
    TEST_ASSERT(langconf_error_count(t.fx.ws->langconf) == 1);
    t_destroy(&t);
}

/* checks the case: orthogonal skip flags. */
static void test_orthogonal_skip_flags(void) {
    T t;
    t_init(&t, "[[language]]\nname = \"zlang\"\nextensions = [\"zz\"]\n", "set tabstop 7\n");
    TEST_ASSERT(t.fx.ws->options.layout.tabstop == 7);
    TEST_ASSERT(entry(&t, "zlang") != nullptr);

    TEST_ASSERT(load_flags(&t, true, false) == STATUS_OK);
    t.fx.ws->options.layout.tabstop = 4;
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->options.layout.tabstop == 4);
    TEST_ASSERT(entry(&t, "zlang") != nullptr);

    TEST_ASSERT(load_flags(&t, false, true) == STATUS_OK);
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->options.layout.tabstop == 7);
    TEST_ASSERT(entry(&t, "zlang") == nullptr);

    t_destroy(&t);
}

/* checks the case: rc errors combine and reload. */
static void test_rc_errors_combine_and_reload(void) {
    T t;
    t_init(
        &t, "[[language]]\nname = \"bad\"\ncomment = 5\n",
        "set tabstop 2\n"
        "set bogus_option 1\n"
        "# comment on line 3\n"
        "set relativenumber false\n"
    );
    TEST_ASSERT(langconf_error_count(t.fx.ws->langconf) == 2U);
    TEST_ASSERT(t.fx.ws->options.layout.tabstop == 2U);
    TEST_ASSERT(!t.fx.ws->options.layout.relative_line_numbers);
    TEST_ASSERT(t.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(&t, "config: 2 errors, :config-errors; first: "));
    TEST_ASSERT(message_has(&t, "languages.toml:3: language.bad.comment"));

    char expect[1024];
    int32_t n = snprintf(
        expect, sizeof(expect),
        "%s:3: language.bad.comment: expected a string\n"
        "%s:2: unknown option\n",
        t.toml, t.rc
    );
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(expect));
    TEST_ASSERT(slice_eq(langconf_errors(t.fx.ws->langconf), slice_from_cstr(expect)));

    char line0[512];
    char line1[512];
    int32_t n0 = snprintf(
        line0, sizeof(line0), "\xE2\x9C\x97 %s:3: language.bad.comment: expected a string", t.toml
    );
    int32_t n1 = snprintf(line1, sizeof(line1), "\xE2\x9C\x97 %s:2: unknown option", t.rc);
    TEST_ASSERT(n0 > 0 && (size_t)n0 < sizeof(line0));
    TEST_ASSERT(n1 > 0 && (size_t)n1 < sizeof(line1));

    t.fx.ws->options.ui.icons = true;
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(t.fx.ws->picker.kind == PICKER_LOCATIONS);
    TEST_ASSERT(picker_item_count(&t.fx.ws->picker) == 2U);
    TEST_ASSERT(slice_eq(
        picker_item_label(&t.fx.ws->picker, picker_item_at(&t.fx.ws->picker, 0U)),
        slice_from_cstr(line0)
    ));
    TEST_ASSERT(slice_eq(
        picker_item_label(&t.fx.ws->picker, picker_item_at(&t.fx.ws->picker, 1U)),
        slice_from_cstr(line1)
    ));
    keys(&t.fx, "<Down><CR>");
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(slice_eq(buffer_file_path(fx_buf_c(&t.fx)), slice_from_cstr(t.rc)));
    uint64_t jump_line = 0;
    uint64_t jump_start = 0;
    TEST_ASSERT(
        buffer_line_at(
            fx_buf_c(&t.fx), sel_set_primary(fx_view_c(&t.fx)->sel).head, &jump_line, &jump_start
        )
        == STATUS_OK
    );
    TEST_ASSERT(jump_line == 1U);

    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    keys(&t.fx, "<C-v>");
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(ws_view_count(t.fx.ws) == 2U);
    TEST_ASSERT(slice_eq(buffer_file_path(fx_buf_c(&t.fx)), slice_from_cstr(t.toml)));
    TEST_ASSERT(
        buffer_line_at(
            fx_buf_c(&t.fx), sel_set_primary(fx_view_c(&t.fx)->sel).head, &jump_line, &jump_start
        )
        == STATUS_OK
    );
    TEST_ASSERT(jump_line == 2U);
    TEST_ASSERT(ex(&t, "only") == STATUS_OK);

    write_file(t.toml, "");
    write_file(
        t.rc, "set tabstop 6\n"
              "unknown_command\n"
              "set nowrap\n"
    );
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(langconf_error_count(t.fx.ws->langconf) == 1U);
    TEST_ASSERT(t.fx.ws->options.layout.tabstop == 6U);
    TEST_ASSERT(!t.fx.ws->options.layout.wrap);
    TEST_ASSERT(!message_has(&t, "config reloaded"));
    TEST_ASSERT(t.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(&t, "config: 1 error, :config-errors; first: "));
    TEST_ASSERT(message_has(&t, ":2: unknown command"));

    n = snprintf(expect, sizeof(expect), "\xE2\x9C\x97 %s:2: unknown command", t.rc);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(expect));
    t.fx.ws->options.ui.icons = true;
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(t.fx.ws->picker.kind == PICKER_LOCATIONS);
    TEST_ASSERT(picker_item_count(&t.fx.ws->picker) == 1U);
    TEST_ASSERT(slice_eq(
        picker_item_label(&t.fx.ws->picker, picker_item_at(&t.fx.ws->picker, 0U)),
        slice_from_cstr(expect)
    ));
    keys(&t.fx, "<CR>");
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(
        buffer_line_at(
            fx_buf_c(&t.fx), sel_set_primary(fx_view_c(&t.fx)->sel).head, &jump_line, &jump_start
        )
        == STATUS_OK
    );
    TEST_ASSERT(jump_line == 1U);

    write_file(
        t.rc, "set tabstop 6\n"
              "set nowrap\n"
    );
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(langconf_error_count(t.fx.ws->langconf) == 0U);
    TEST_ASSERT(langconf_errors(t.fx.ws->langconf).len == 0U);
    TEST_ASSERT(message_has(&t, "config reloaded"));
    TEST_ASSERT(!t.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(message_has(&t, "no configuration errors"));

    t_destroy(&t);
}

/* counts the newline bytes of a text, which is the number of lines it holds. */
static uint32_t count_lines(ByteSlice text) {
    uint32_t n = 0;
    for (uint64_t i = 0; i < text.len; i += 1U) {
        n += text.ptr[i] == '\n' ? 1U : 0U;
    }
    return n;
}

/* tells whether a text ends with the given bytes. */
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

/* checks the case: warning only counts as warning. */
static void test_warning_only_counts_as_warning(void) {
    if (!lsp_supported()) {
        return;
    }
    T t;
    t_init(&t, WARN_TOML, "");
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_error_count(conf) == 0U);
    TEST_ASSERT(langconf_warning_count(conf) == 1U);
    TEST_ASSERT(langconf_problem_count(conf) == 1U);
    TEST_ASSERT(!t.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(&t, "config: 1 warning, :config-errors; first: "));
    TEST_ASSERT(!message_has(&t, " error"));
    TEST_ASSERT(message_has(&t, "only the first language server is used"));

    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(langconf_error_count(conf) == 0U);
    TEST_ASSERT(langconf_warning_count(conf) == 1U);
    TEST_ASSERT(!t.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(&t, "config reloaded, 1 warning, :config-errors"));
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(picker_item_count(&t.fx.ws->picker) == 1U);
    keys(&t.fx, "<Esc>");
    t_destroy(&t);
}

/* checks the case: error only has no warning. */
static void test_error_only_has_no_warning(void) {
    T t;
    t_init(&t, "", "unknown_command\nbogus_command\n");
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_error_count(conf) == 2U);
    TEST_ASSERT(langconf_warning_count(conf) == 0U);
    TEST_ASSERT(t.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(&t, "config: 2 errors, :config-errors; first: "));
    TEST_ASSERT(!message_has(&t, "warning"));
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(!message_has(&t, "config reloaded"));
    t_destroy(&t);
}

/* checks the case: mixed reports both as error. */
static void test_mixed_reports_both_as_error(void) {
    if (!lsp_supported()) {
        return;
    }
    T t;
    t_init(&t, WARN_TOML, "unknown_command\n");
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_error_count(conf) == 1U);
    TEST_ASSERT(langconf_warning_count(conf) == 1U);
    TEST_ASSERT(langconf_problem_count(conf) == 2U);
    TEST_ASSERT(langconf_issue_count(conf) == 2U);
    TEST_ASSERT(t.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(message_has(&t, "config: 1 error, 1 warning, :config-errors; first: "));
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->msg_log->message_is_error);
    TEST_ASSERT(!message_has(&t, "config reloaded"));
    t_destroy(&t);
}

/* checks the case: no problems stays quiet. */
static void test_no_problems_stays_quiet(void) {
    T t;
    t_init(&t, "", "set tabstop 6\n");
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_problem_count(conf) == 0U);
    TEST_ASSERT(langconf_unlisted_count(conf) == 0U);
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(message_has(&t, "config reloaded"));
    TEST_ASSERT(!message_has(&t, "warning"));
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    TEST_ASSERT(message_has(&t, "no configuration errors"));
    t_destroy(&t);
}

/* checks the case: issue overflow is reported. */
static void test_issue_overflow_is_reported(void) {
    enum {
        EXTRA = 6
    };
    char rc[(LANGCONF_ERRORS_MAX + EXTRA) * 16U + 1U];
    size_t used = 0;
    for (uint32_t i = 0; i < LANGCONF_ERRORS_MAX + EXTRA; i += 1U) {
        int n = snprintf(rc + used, sizeof(rc) - used, "bogus_command\n");
        TEST_ASSERT(n > 0);
        used += (size_t)n;
    }
    T t;
    t_init(&t, "", rc);
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_error_count(conf) == LANGCONF_ERRORS_MAX + EXTRA);
    TEST_ASSERT(langconf_issue_count(conf) == LANGCONF_ERRORS_MAX);
    TEST_ASSERT(langconf_unlisted_count(conf) == EXTRA);
    TEST_ASSERT(message_has(&t, "config: 70 errors, :config-errors; first: "));
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(picker_item_count(&t.fx.ws->picker) == LANGCONF_ERRORS_MAX + 1U);
    uint32_t last = LANGCONF_ERRORS_MAX;
    TEST_ASSERT(slice_eq(
        picker_item_label(&t.fx.ws->picker, picker_item_at(&t.fx.ws->picker, last)),
        slice_from_cstr("... and 6 more")
    ));
    keys(&t.fx, "<Esc>");
    TEST_ASSERT(ends_with_line(langconf_errors(conf), "... and 6 more\n"));
    TEST_ASSERT(count_lines(langconf_errors(conf)) == LANGCONF_ERRORS_MAX + 1U);
    t_destroy(&t);
}

/* checks the case: issue cap exact has no overflow row. */
static void test_issue_cap_exact_has_no_overflow_row(void) {
    char rc[LANGCONF_ERRORS_MAX * 16U + 1U];
    size_t used = 0;
    for (uint32_t i = 0; i < LANGCONF_ERRORS_MAX; i += 1U) {
        int n = snprintf(rc + used, sizeof(rc) - used, "bogus_command\n");
        TEST_ASSERT(n > 0);
        used += (size_t)n;
    }
    T t;
    t_init(&t, "", rc);
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == LANGCONF_ERRORS_MAX);
    TEST_ASSERT(langconf_unlisted_count(conf) == 0U);
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    TEST_ASSERT(picker_item_count(&t.fx.ws->picker) == LANGCONF_ERRORS_MAX);
    keys(&t.fx, "<Esc>");
    t_destroy(&t);
}

/* checks the case: edit distance length bounds. */
static void test_edit_distance_length_bounds(void) {
    char longer[LANGCONF_SUGGEST_LEN_MAX + 2U];
    memset(longer, 'a', sizeof(longer));
    ByteSlice max_len = slice_from_parts((const uint8_t*)longer, LANGCONF_SUGGEST_LEN_MAX);
    ByteSlice over_len = slice_from_parts((const uint8_t*)longer, LANGCONF_SUGGEST_LEN_MAX + 1U);
    TEST_ASSERT(langconf_edit_distance(max_len, max_len, 2U) == 0U);
    TEST_ASSERT(langconf_edit_distance(over_len, over_len, 2U) == 3U);
    TEST_ASSERT(langconf_edit_distance(max_len, slice_empty(), 2U) == 3U);
    TEST_ASSERT(langconf_edit_distance(slice_empty(), slice_empty(), 0U) == 0U);
    TEST_ASSERT(langconf_edit_distance(slice_from_cstr("a"), slice_empty(), 0U) == 1U);
}

/* checks the case: reload does not keep stale issue text. */
static void test_reload_does_not_keep_stale_issue_text(void) {
    T t;
    t_init(&t, "", "bogus_command\n");
    LangConf* conf = t.fx.ws->langconf;
    TEST_ASSERT(langconf_issue_count(conf) == 1U);
    write_file(t.rc, "set tabstop 6\nfirst_bad\nsecond_bad\n");
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(langconf_issue_count(conf) == 2U);
    ConfigIssue issue = langconf_issue_at(conf, 0U);
    TEST_ASSERT(issue.line == 2U);
    TEST_ASSERT(slice_is(issue.message, "unknown command"));
    TEST_ASSERT(slice_starts_with(issue.path, slice_from_cstr(t.rc)));
    write_file(t.rc, "set tabstop 6\n");
    TEST_ASSERT(ex(&t, "config-reload") == STATUS_OK);
    TEST_ASSERT(langconf_issue_count(conf) == 0U);
    TEST_ASSERT(langconf_problem_count(conf) == 0U);
    TEST_ASSERT(langconf_errors(conf).len == 0U);
    t_destroy(&t);
}

/* adds many warnings and then errors straight to the store; the cap must keep room for errors. */
static void test_warnings_cannot_crowd_out_errors(void) {
    LangConf* conf = nullptr;
    TEST_ASSERT(langconf_create(allocator_heap(), &conf) == STATUS_OK);
    ByteSlice file = slice_from_cstr("f");
    for (uint32_t i = 0; i < 60U; i += 1U) {
        ConfigIssueSpec spec = {
            .severity = CONFIG_SEVERITY_WARNING,
            .file = file,
            .line = i + 1U,
            .column = 0U,
            .key = slice_empty(),
            .message = slice_from_cstr("w"),
        };
        TEST_ASSERT(langconf_add_issue(conf, &spec) == STATUS_OK);
    }
    TEST_ASSERT(langconf_issue_count(conf) == LANGCONF_WARNINGS_MAX);
    for (uint32_t i = 0; i < 10U; i += 1U) {
        TEST_ASSERT(
            langconf_add_error(conf, file, i + 1U, slice_empty(), slice_from_cstr("e")) == STATUS_OK
        );
    }
    TEST_ASSERT(langconf_warning_count(conf) == 60U);
    TEST_ASSERT(langconf_error_count(conf) == 10U);
    TEST_ASSERT(langconf_problem_count(conf) == 70U);
    TEST_ASSERT(langconf_issue_count(conf) == LANGCONF_WARNINGS_MAX + 10U);
    TEST_ASSERT(langconf_unlisted_count(conf) == 12U);
    uint32_t errors = 0;
    for (uint32_t i = 0; i < langconf_issue_count(conf); i += 1U) {
        errors += langconf_issue_at(conf, i).severity == CONFIG_SEVERITY_ERROR ? 1U : 0U;
    }
    TEST_ASSERT(errors == 10U);
    TEST_ASSERT(ends_with_line(langconf_errors(conf), "... and 12 more\n"));
    TEST_ASSERT(count_lines(langconf_errors(conf)) == langconf_issue_count(conf) + 1U);
    langconf_destroy(conf);
}

/* a failed store keeps the earlier issues intact and reports the lost one as left out. */
static void test_failed_store_rolls_back(void) {
    LangConf* conf = nullptr;
    TEST_ASSERT(langconf_create(allocator_heap(), &conf) == STATUS_OK);
    ByteSlice file = slice_from_cstr("file");
    TEST_ASSERT(
        langconf_add_error(conf, file, 1U, slice_empty(), slice_from_cstr("first")) == STATUS_OK
    );
    uint64_t pool_before = langconf_pool_len(conf);
    uint64_t text_before = langconf_errors_len(conf);
    langconf_cap_pool(conf, pool_before + 2U);
    ExecStatus st = langconf_add_error(conf, file, 2U, slice_empty(), slice_from_cstr("second"));
    TEST_ASSERT(st == STATUS_ERR_OVERFLOW);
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

/* the severity marker is a symbol with icons on and a plain letter with icons off. */
static void test_glyph_follows_icons_setting(void) {
    T t;
    t_init(&t, "", "bogus_command\n");
    t.fx.ws->options.ui.icons = false;
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    ByteSlice plain = picker_item_label(&t.fx.ws->picker, picker_item_at(&t.fx.ws->picker, 0U));
    TEST_ASSERT(slice_starts_with(plain, slice_from_cstr("E ")));
    keys(&t.fx, "<Esc>");
    t.fx.ws->options.ui.icons = true;
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    ByteSlice fancy = picker_item_label(&t.fx.ws->picker, picker_item_at(&t.fx.ws->picker, 0U));
    TEST_ASSERT(slice_starts_with(fancy, slice_from_cstr("\xE2\x9C\x97 ")));
    keys(&t.fx, "<Esc>");
    t_destroy(&t);
}

/* a warning gets the letter W when icons are off. */
static void test_warning_glyph_without_icons(void) {
    if (!lsp_supported()) {
        return;
    }
    T t;
    t_init(&t, WARN_TOML, "");
    t.fx.ws->options.ui.icons = false;
    TEST_ASSERT(ex(&t, "config-errors") == STATUS_OK);
    ByteSlice label = picker_item_label(&t.fx.ws->picker, picker_item_at(&t.fx.ws->picker, 0U));
    TEST_ASSERT(slice_starts_with(label, slice_from_cstr("W ")));
    keys(&t.fx, "<Esc>");
    t_destroy(&t);
}

/* every key a table lists is accepted by its reader, so the suggestions never name a dead key. */
static void check_keys_accepted(const char* header, const char* const* names, uint32_t count) {
    for (uint32_t i = 0; i < count; i += 1U) {
        char toml[256];
        int n = snprintf(toml, sizeof(toml), "%s%s = 1\n", header, names[i]);
        TEST_ASSERT(n > 0 && (size_t)n < sizeof(toml));
        T t;
        t_init(&t, toml, "");
        LangConf* conf = t.fx.ws->langconf;
        for (uint32_t k = 0; k < langconf_issue_count(conf); k += 1U) {
            ConfigIssue issue = langconf_issue_at(conf, k);
            TEST_ASSERT(!slice_starts_with(issue.message, slice_from_cstr("unknown key")));
        }
        t_destroy(&t);
    }
}

/* checks the case: listed keys are accepted. */
static void test_listed_keys_are_accepted(void) {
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

static const TestCase CASES[] = {
    { "schema_parses", test_schema_parses },
    { "errors_skip_entry_and_report_lines", test_errors_skip_entry_and_report_lines },
    { "syntax_error_has_line", test_syntax_error_has_line },
    { "edit_distance_is_bounded", test_edit_distance_is_bounded },
    { "suggest_picks_closest_and_is_capped", test_suggest_picks_closest_and_is_capped },
    { "unknown_key_suggests_known_key", test_unknown_key_suggests_known_key },
    { "unknown_key_far_has_no_hint", test_unknown_key_far_from_all_has_no_hint },
    { "issue_fields_and_column_jump", test_issue_fields_and_column_jump },
    { "rc_issue_has_no_column", test_rc_issue_has_no_column },
    { "warning_has_severity_and_glyph", test_warning_has_severity_and_glyph },
    { "warning_only_counts_as_warning", test_warning_only_counts_as_warning },
    { "error_only_has_no_warning", test_error_only_has_no_warning },
    { "mixed_reports_both_as_error", test_mixed_reports_both_as_error },
    { "no_problems_stays_quiet", test_no_problems_stays_quiet },
    { "issue_overflow_is_reported", test_issue_overflow_is_reported },
    { "issue_cap_exact_no_overflow_row", test_issue_cap_exact_has_no_overflow_row },
    { "edit_distance_length_bounds", test_edit_distance_length_bounds },
    { "reload_no_stale_issue_text", test_reload_does_not_keep_stale_issue_text },
    { "warnings_cannot_crowd_out_errors", test_warnings_cannot_crowd_out_errors },
    { "failed_store_rolls_back", test_failed_store_rolls_back },
    { "glyph_follows_icons_setting", test_glyph_follows_icons_setting },
    { "warning_glyph_without_icons", test_warning_glyph_without_icons },
    { "listed_keys_are_accepted", test_listed_keys_are_accepted },
    { "missing_file_and_skip", test_missing_file_is_silent_and_skip_ignores_it },
    { "merge_precedence", test_merge_precedence },
    { "toml_overrides_builtin_detection", test_toml_overrides_builtin_detection },
    { "declared_alias_name_authoritative", test_declared_alias_name_stays_authoritative },
    { "indent_applied", test_indent_applied_to_tab_and_indent_commands },
    { "tab_unit_language", test_tab_unit_language },
    { "dedent_progress_across_tab", test_dedent_always_progresses_across_tab },
    { "split_tabstop", test_split_takes_tabstop_from_new_buffer },
    { "language_apply_keeps_view_cfg", test_language_apply_keeps_view_cfg },
    { "set_overrides_language_indent", test_set_overrides_language_indent },
    { "formatter_through_filter", test_formatter_runs_through_filter },
    { "format_on_save_external", test_format_on_save_external },
    { "format_on_save_failing_formatter", test_format_on_save_failing_formatter_still_saves },
    { "format_on_save_timeout", test_format_on_save_timeout_is_bounded },
    { "format_on_save_wq", test_format_on_save_wq_quits_after_write },
    { "server_config", test_server_config_reaches_initialize_and_configuration },
    { "lsp_format_indent", test_lsp_format_sends_language_indent },
    { "format_on_save_lsp", test_format_on_save_via_lsp },
    { "prefer_formatter", test_prefer_formatter_over_lsp },
    { "reload", test_reload_reapplies_everything },
    { "orthogonal_skip_flags", test_orthogonal_skip_flags },
    { "rc_errors_combine_and_reload", test_rc_errors_combine_and_reload },
};

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: test_languages_toml <fake_lsp>\n");
        return 2;
    }
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 14, &scratch) == STATUS_OK);
    ByteBuffer* real = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &real) == STATUS_OK);
    TEST_ASSERT(fs_resolve_path(scratch, slice_from_cstr(argv[1]), real) == STATUS_OK);
    u64 real_len = byte_buffer_length(real);
    TEST_ASSERT(real_len < sizeof(g_fake_path));
    memcpy(g_fake_path, byte_buffer_data(real), real_len);
    g_fake_path[real_len] = 0;
    byte_buffer_destroy(real);
    arena_destroy(scratch);
    toml_runtime_init();
    test_run_all(CASES, (uint32_t)(sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
