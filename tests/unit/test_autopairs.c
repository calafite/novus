/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "config/config.h"
#include "config/langconf.h"
#include "config/toml_doc.h"
#include "editor/config_bridge.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "workspace_internal.h"
#include "selection/selection.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static ExecStatus run_ex(Fx* fx, const char* line) {
    arena_reset(fx->frame);
    return ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line));
}

static void pairs_init(Fx* fx, const char* text) {
    fx_init(fx, text);
    fx->ws->options.auto_pairs = true;
}

static void put_cursor(Fx* fx, uint64_t pos) {
    FX_SET(fx, 0, sel_point(pos));
}

static void test_openers_pair_with_cursor_between(void) {
    static const char* const OPEN = "([{\"'`";
    static const char* const WANT[] = { "(x)", "[x]", "{x}", "\"x\"", "'x'", "`x`" };
    for (uint32_t i = 0; i < 6U; i += 1U) {
        Fx fx = { 0 };
        pairs_init(&fx, "");
        char script[8] = { 'i', OPEN[i], 'x', 0 };
        keys(&fx, script);
        FX_TEXT(&fx, WANT[i]);
        keys(&fx, "<Esc>");
        FX_TEXT(&fx, WANT[i]);
        fx_destroy(&fx);
    }
}

static void test_typing_a_closer_skips_the_same_closer(void) {
    Fx fx = { 0 };
    pairs_init(&fx, "");
    keys(&fx, "i(a[b]c)");
    FX_TEXT(&fx, "(a[b]c)");
    keys(&fx, "x");
    FX_TEXT(&fx, "(a[b]c)x");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "");
    keys(&fx, "i\"abc\"");
    FX_TEXT(&fx, "\"abc\"");
    keys(&fx, "d");
    FX_TEXT(&fx, "\"abc\"d");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "");
    keys(&fx, "i)");
    FX_TEXT(&fx, ")");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "(x)");
    put_cursor(&fx, 2);
    keys(&fx, "i]");
    FX_TEXT(&fx, "(x])");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_quotes_follow_the_prose_rule(void) {
    Fx fx = { 0 };
    pairs_init(&fx, "don");
    keys(&fx, "A't");
    FX_TEXT(&fx, "don't");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "x");
    keys(&fx, "i\"");
    FX_TEXT(&fx, "\"x");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "f()");
    put_cursor(&fx, 2);
    keys(&fx, "i\"");
    FX_TEXT(&fx, "f(\"\")");
    keys(&fx, "y");
    FX_TEXT(&fx, "f(\"y\")");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "a b");
    put_cursor(&fx, 2);
    keys(&fx, "i'");
    FX_TEXT(&fx, "a 'b");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "a  b");
    put_cursor(&fx, 2);
    keys(&fx, "i'");
    FX_TEXT(&fx, "a '' b");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "x[]");
    put_cursor(&fx, 2);
    keys(&fx, "i`");
    FX_TEXT(&fx, "x[``]");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "x[a]");
    put_cursor(&fx, 3);
    keys(&fx, "i`");
    FX_TEXT(&fx, "x[a`]");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_rust_lifetimes_do_not_pair_before_a_generic_closer(void) {
    Fx fx = { 0 };
    pairs_init(&fx, "fn f<>(x: &str)");
    put_cursor(&fx, 5);
    keys(&fx, "i'a");
    FX_TEXT(&fx, "fn f<'a>(x: &str)");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "struct S<>");
    put_cursor(&fx, 9);
    keys(&fx, "i'a");
    FX_TEXT(&fx, "struct S<'a>");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_backspace_between_an_empty_pair_deletes_both(void) {
    static const char* const OPEN = "([{\"'`";
    for (uint32_t i = 0; i < 6U; i += 1U) {
        Fx fx = { 0 };
        pairs_init(&fx, "a ");
        char script[8] = { 'A', OPEN[i], 0 };
        keys(&fx, script);
        TEST_ASSERT(buffer_total_bytes(fx_buf_c(&fx)) == 4U);
        keys(&fx, "<BS>");
        FX_TEXT(&fx, "a ");
        keys(&fx, "<Esc>");
        fx_destroy(&fx);
    }

    Fx fx = { 0 };
    pairs_init(&fx, "");
    keys(&fx, "i([x<BS>");
    FX_TEXT(&fx, "([])");
    keys(&fx, "<BS><BS>");
    FX_TEXT(&fx, "");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "");
    keys(&fx, "i(x<BS><BS>");
    FX_TEXT(&fx, "");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "()");
    put_cursor(&fx, 1);
    keys(&fx, "i<BS>");
    FX_TEXT(&fx, "");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "(]");
    put_cursor(&fx, 1);
    keys(&fx, "i<BS>");
    FX_TEXT(&fx, "]");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_enter_between_brackets_opens_an_indented_line(void) {
    static const char* const OPEN = "([{";
    static const char* const WANT[] = { "(\n    x\n)", "[\n    x\n]", "{\n    x\n}" };
    for (uint32_t i = 0; i < 3U; i += 1U) {
        Fx fx = { 0 };
        pairs_init(&fx, "");
        char script[8] = { 'i', OPEN[i], '<', 'C', 'R', '>', 'x', 0 };
        keys(&fx, script);
        FX_TEXT(&fx, WANT[i]);
        keys(&fx, "<Esc>");
        fx_destroy(&fx);
    }

    Fx fx = { 0 };
    pairs_init(&fx, "  call");
    keys(&fx, "A{<CR>y");
    FX_TEXT(&fx, "  call{\n      y\n  }");
    keys(&fx, "<Esc>");
    keys(&fx, "u");
    FX_TEXT(&fx, "  call");
    fx_destroy(&fx);

    pairs_init(&fx, "");
    keys(&fx, "i(x<CR>");
    FX_TEXT(&fx, "(x\n)");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "");
    keys(&fx, "i\"<CR>");
    FX_TEXT(&fx, "\"\n\"");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "");
    keys(&fx, "i{<CR><CR>");
    FX_TEXT(&fx, "{\n    \n\n}");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_enter_uses_the_language_indent(void) {
    Fx fx = { 0 };
    pairs_init(&fx, "\tfoo");
    TEST_ASSERT(langconf_indent_make(&fx_slot(&fx)->indent, 2, slice_from_cstr("  ")));
    keys(&fx, "A(<CR>y");
    FX_TEXT(&fx, "\tfoo(\n\t  y\n\t)");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "if x");
    TEST_ASSERT(langconf_indent_make(&fx_slot(&fx)->indent, 8, slice_from_cstr("\t")));
    keys(&fx, "A {<CR>y");
    FX_TEXT(&fx, "if x {\n\ty\n}");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "a");
    fx.ws->options.expandtab = false;
    keys(&fx, "A[<CR>y");
    FX_TEXT(&fx, "a[\n\ty\n]");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_select_mode_opener_surrounds_the_selection(void) {
    Fx fx = { 0 };
    pairs_init(&fx, "hello world");
    keys(&fx, "vlllli(");
    FX_TEXT(&fx, "(hello) world");
    keys(&fx, "x");
    FX_TEXT(&fx, "(hello)x world");
    keys(&fx, "<Esc>");
    keys(&fx, "u");
    FX_TEXT(&fx, "hello world");
    fx_destroy(&fx);

    pairs_init(&fx, "hello world");
    keys(&fx, "vlllli\"");
    FX_TEXT(&fx, "\"hello\" world");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "ab cd");
    FX_SET(&fx, 0, fwd(0, 2), fwd(3, 5));
    keys(&fx, "vi{");
    FX_TEXT(&fx, "{ab} {cd}");
    keys(&fx, "<Esc>");
    keys(&fx, "u");
    FX_TEXT(&fx, "ab cd");
    fx_destroy(&fx);

    pairs_init(&fx, "ab");
    keys(&fx, "i(");
    FX_TEXT(&fx, "()ab");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "ab");
    keys(&fx, "va(");
    FX_TEXT(&fx, "a()b");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_multi_cursor_pairs_skips_and_mixes(void) {
    Fx fx = { 0 };
    pairs_init(&fx, "a\nb\nc");
    FX_SET(&fx, 1, sel_point(1), sel_point(3), sel_point(5));
    keys(&fx, "i(");
    FX_TEXT(&fx, "a()\nb()\nc()");
    keys(&fx, "x");
    FX_TEXT(&fx, "a(x)\nb(x)\nc(x)");
    keys(&fx, ")");
    FX_TEXT(&fx, "a(x)\nb(x)\nc(x)");
    keys(&fx, "z");
    FX_TEXT(&fx, "a(x)z\nb(x)z\nc(x)z");
    keys(&fx, "<Esc>");
    keys(&fx, "u");
    FX_TEXT(&fx, "a\nb\nc");
    fx_destroy(&fx);

    pairs_init(&fx, "ab\n");
    FX_SET(&fx, 0, sel_point(2), sel_point(3));
    keys(&fx, "i\"");
    FX_TEXT(&fx, "ab\"\n\"\"");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "()\n(");
    FX_SET(&fx, 0, sel_point(1), sel_point(4));
    keys(&fx, "i)");
    FX_TEXT(&fx, "()\n()");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "{}\n{}");
    FX_SET(&fx, 0, sel_point(1), sel_point(4));
    keys(&fx, "i<CR>x");
    FX_TEXT(&fx, "{\n    x\n}\n{\n    x\n}");
    keys(&fx, "<Esc>");
    keys(&fx, "u");
    FX_TEXT(&fx, "{}\n{}");
    fx_destroy(&fx);

    pairs_init(&fx, "(\n(");
    FX_SET(&fx, 0, sel_point(1), sel_point(3));
    keys(&fx, "i");
    keys(&fx, "[");
    FX_TEXT(&fx, "([]\n([]");
    keys(&fx, "<BS>");
    FX_TEXT(&fx, "(\n(");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_paste_never_pairs(void) {
    Fx fx = { 0 };
    pairs_init(&fx, "");
    keys(&fx, "i");
    fx_paste(&fx, "(\"{");
    FX_TEXT(&fx, "(\"{");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "");
    keys(&fx, "i(");
    fx_paste(&fx, "x)");
    FX_TEXT(&fx, "(x))");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "a\nb");
    FX_SET(&fx, 0, sel_point(1), sel_point(3));
    keys(&fx, "i");
    fx_paste(&fx, "[");
    FX_TEXT(&fx, "a[\nb[");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_whole_session_is_one_undo_group(void) {
    Fx fx = { 0 };
    pairs_init(&fx, "");
    keys(&fx, "i(a{b<CR>c");
    FX_TEXT(&fx, "(a{b\nc})");
    keys(&fx, "<Esc>");
    FX_TEXT(&fx, "(a{b\nc})");
    keys(&fx, "u");
    FX_TEXT(&fx, "");
    fx_destroy(&fx);
}

static void test_option_disables_pairs(void) {
    Fx fx = { 0 };
    pairs_init(&fx, "");
    arena_reset(fx.frame);
    TEST_ASSERT(run_ex(&fx, "set auto_pairs false") == STATUS_OK);
    TEST_ASSERT(!fx.ws->options.auto_pairs);
    keys(&fx, "i(x\"");
    FX_TEXT(&fx, "(x\"");
    keys(&fx, ")<BS><CR>");
    FX_TEXT(&fx, "(x\"\n");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);

    pairs_init(&fx, "()");
    TEST_ASSERT(run_ex(&fx, "set noauto_pairs") == STATUS_OK);
    put_cursor(&fx, 1);
    keys(&fx, "i<BS>");
    FX_TEXT(&fx, ")");
    keys(&fx, "<Esc>");
    TEST_ASSERT(run_ex(&fx, "set auto_pairs true") == STATUS_OK);
    TEST_ASSERT(fx.ws->options.auto_pairs);
    TEST_ASSERT(run_ex(&fx, "set auto_pairs maybe") != STATUS_OK);
    fx_destroy(&fx);
}

static void test_defaults_are_on_and_fixture_pins_off(void) {
    Fx fx = { 0 };
    fx_init(&fx, "");
    TEST_ASSERT(!fx.ws->options.auto_pairs && !fx.ws->options.auto_completion);
    fx_destroy(&fx);
    WsOptions defaults = ws_options_default();
    TEST_ASSERT(defaults.auto_pairs && defaults.auto_completion);
    TEST_ASSERT(defaults.completion_delay_ms == 150U && defaults.completion_min_chars == 2U);
}

static void test_popup_acceptance_then_pairs(void) {
    Fx fx = { 0 };
    pairs_init(&fx, "foobar\n");
    fx.ws->options.auto_completion = true;
    FX_SET(&fx, 0, sel_point(7));
    keys(&fx, "ifo<C-x>");
    TEST_ASSERT(fx.ws->comp.open);
    keys(&fx, "<Tab>(");
    FX_TEXT(&fx, "foobar\nfoobar()");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

typedef struct {
    char dir[256];
    char toml[300];
    char rc[300];
} Cfg;

static void write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}

static void cfg_init(Cfg* cfg, const char* toml) {
    char tmpl[] = "/tmp/novus_pairs_XXXXXX";
    TEST_ASSERT(mkdtemp(tmpl) != nullptr);
    TEST_ASSERT(strlen(tmpl) < sizeof(cfg->dir));
    strcpy(cfg->dir, tmpl);
    test_fmt(cfg->toml, sizeof(cfg->toml), "%s/languages.toml", cfg->dir);
    test_fmt(cfg->rc, sizeof(cfg->rc), "%s/rc", cfg->dir);
    write_file(cfg->toml, toml);
    write_file(cfg->rc, "");
}

static void cfg_destroy(Cfg* cfg) {
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", cfg->dir);
    TEST_ASSERT(system(cmd) == 0);
}

static void cfg_load(Fx* fx, const Cfg* cfg) {
    arena_reset(fx->frame);
    ConfigLoadSpec spec = {
        .languages_path = slice_from_cstr(cfg->toml),
        .rc_path = slice_from_cstr(cfg->rc),
        .skip_rc = false,
        .skip_languages = false,
    };
    TEST_ASSERT(config_load(config_bridge_port(fx->ws), fx->frame, &spec) == STATUS_OK);
}

static void open_in(Fx* fx, const Cfg* cfg, const char* name) {
    char path[400];
    test_fmt(path, sizeof(path), "%s/%s", cfg->dir, name);
    write_file(path, "");
    char line[500];
    test_fmt(line, sizeof(line), "e %s", path);
    arena_reset(fx->frame);
    TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line)) == STATUS_OK);
    fx_view(fx)->cfg.show_line_numbers = false;
    fx_view(fx)->cfg.wordwrap = false;
}

static void test_language_pair_list_overrides_the_defaults(void) {
    if (!toml_supported()) {
        return;
    }
    Cfg cfg = { 0 };
    cfg_init(
        &cfg, "[[language]]\n"
              "name = \"zl\"\n"
              "extensions = [\"zl\"]\n"
              "auto_pairs = { \"<\" = \">\", \"(\" = \")\" }\n"
              "[[language]]\n"
              "name = \"zn\"\n"
              "extensions = [\"zn\"]\n"
              "auto_pairs = {}\n"
    );
    Fx fx = { 0 };
    pairs_init(&fx, "");
    cfg_load(&fx, &cfg);
    TEST_ASSERT(langconf_error_count(fx.ws->langconf) == 0);
    const LangEntry* zl = langconf_find(fx.ws->langconf, slice_from_cstr("zl"));
    LangPairs zl_pairs = zl != nullptr ? langconf_entry_pairs(zl) : (LangPairs){ 0 };
    TEST_ASSERT(zl != nullptr && zl_pairs.set && zl_pairs.count == 2U);
    TEST_ASSERT(zl_pairs.open[0] == '<' && zl_pairs.close[0] == '>');

    open_in(&fx, &cfg, "a.zl");
    TEST_ASSERT(fx_slot(&fx)->pairs.set);
    keys(&fx, "i<(\"x");
    FX_TEXT(&fx, "<(\"x)>");
    keys(&fx, "<Esc>");
    keys(&fx, "u");
    FX_TEXT(&fx, "");
    keys(&fx, "i<<BS>");
    FX_TEXT(&fx, "");
    keys(&fx, "<Esc>");
    keys(&fx, "i{<CR>");
    FX_TEXT(&fx, "{\n");
    keys(&fx, "<Esc>");

    open_in(&fx, &cfg, "b.zn");
    keys(&fx, "i(\"");
    FX_TEXT(&fx, "(\"");
    keys(&fx, "<Esc>");

    open_in(&fx, &cfg, "c.txt");
    TEST_ASSERT(!fx_slot(&fx)->pairs.set);
    keys(&fx, "i(");
    FX_TEXT(&fx, "()");
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
    cfg_destroy(&cfg);
}

static bool errors_have(const Fx* fx, const char* needle) {
    ByteSlice all = langconf_errors(fx->ws->langconf);
    ByteSlice want = slice_from_cstr(needle);
    for (uint64_t i = 0; i + want.len <= all.len; i += 1U) {
        if (slice_eq(slice_sub(all, i, i + want.len), want)) {
            return true;
        }
    }
    return false;
}

static void test_language_pair_list_errors_are_reported(void) {
    if (!toml_supported()) {
        return;
    }
    Cfg cfg = { 0 };
    cfg_init(
        &cfg, "[[language]]\n"
              "name = \"bad1\"\n"
              "auto_pairs = { \"ab\" = \")\" }\n"
              "[[language]]\n"
              "name = \"bad2\"\n"
              "auto_pairs = \"()\"\n"
              "[[language]]\n"
              "name = \"bad3\"\n"
              "auto_pairs = { \"(\" = 1 }\n"
              "[[language]]\n"
              "name = \"good\"\n"
              "auto_pairs = { \"(\" = \")\" }\n"
    );
    Fx fx = { 0 };
    pairs_init(&fx, "");
    cfg_load(&fx, &cfg);
    TEST_ASSERT(langconf_error_count(fx.ws->langconf) == 3U);
    TEST_ASSERT(errors_have(&fx, "language.bad1.ab: expected distinct ASCII graphic characters"));
    TEST_ASSERT(errors_have(&fx, "language.bad2.auto_pairs: expected a table of opener"));
    TEST_ASSERT(errors_have(&fx, "language.bad3.(: expected a one-character string"));
    TEST_ASSERT(langconf_find(fx.ws->langconf, slice_from_cstr("bad1")) == nullptr);
    const LangEntry* good = langconf_find(fx.ws->langconf, slice_from_cstr("good"));
    TEST_ASSERT(good != nullptr && langconf_entry_pairs(good).count == 1U);
    fx_destroy(&fx);
    cfg_destroy(&cfg);
}

int main(void) {
    toml_runtime_init();
    static const TestCase cases[] = {
        { "openers_pair_with_cursor_between", test_openers_pair_with_cursor_between },
        { "typing_a_closer_skips_the_same_closer", test_typing_a_closer_skips_the_same_closer },
        { "quotes_follow_the_prose_rule", test_quotes_follow_the_prose_rule },
        { "rust_lifetimes", test_rust_lifetimes_do_not_pair_before_a_generic_closer },
        { "backspace_between_an_empty_pair", test_backspace_between_an_empty_pair_deletes_both },
        { "enter_between_brackets", test_enter_between_brackets_opens_an_indented_line },
        { "enter_uses_the_language_indent", test_enter_uses_the_language_indent },
        { "select_mode_surround", test_select_mode_opener_surrounds_the_selection },
        { "multi_cursor", test_multi_cursor_pairs_skips_and_mixes },
        { "paste_never_pairs", test_paste_never_pairs },
        { "one_undo_group", test_whole_session_is_one_undo_group },
        { "option_disables_pairs", test_option_disables_pairs },
        { "defaults", test_defaults_are_on_and_fixture_pins_off },
        { "popup_acceptance_then_pairs", test_popup_acceptance_then_pairs },
        { "language_pair_list", test_language_pair_list_overrides_the_defaults },
        { "language_pair_list_errors", test_language_pair_list_errors_are_reported },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
