/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-29
 */
#include "buffer/buffer.h"
#include "config/config.h"
#include "config/langconf.h"
#include "config/toml_doc.h"
#include "config_bridge.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "ex.h"
#include "workspace_internal.h"
#include "selection/selection.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/**
 * execute an ex command line against the fixture workspace using a reset frame arena.
 *
 * @param fx active editor fixture
 * @param line null-terminated ex command string
 * @return execution status returned by the ex parser and handler
 */
static ExecStatus run_ex(Fx* fx, const char* line) {
    arena_reset(fx->frame);
    return ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line));
}

/**
 * initialize an editor fixture with auto-pairs enabled.
 *
 * @param fx output fixture instance
 * @param text initial buffer text
 */
static void pairs_init(Fx* fx, const char* text) {
    fx_init(fx, text);
    fx->ws->options.auto_pairs = true;
}

/**
 * place a single point cursor at the given byte offset.
 *
 * @param fx active editor fixture
 * @param offset byte offset for the cursor
 */
static void put_cursor(Fx* fx, u64 offset) {
    FX_SET(fx, 0, sel_point(offset));
}

/**
 * verify opening delimiters insert matching closers with the cursor between them.
 */
static void test_openers_pair(void) {
    static const char* const OPEN = "([{\"'`";
    static const char* const WANT[] = { "(x)", "[x]", "{x}", "\"x\"", "'x'", "`x`" };
    for (u32 index = 0; index < 6U; index += 1U) {
        Fx fx = { 0 };
        pairs_init(&fx, "");
        char script[8] = { 'i', OPEN[index], 'x', 0 };
        keys(&fx, script);
        FX_TEXT(&fx, WANT[index]);
        keys(&fx, "<Esc>");
        FX_TEXT(&fx, WANT[index]);
        fx_destroy(&fx);
    }
}

/**
 * verify typing a closing delimiter skips an identical closer already at the cursor.
 */
static void test_closer_skip(void) {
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

/**
 * verify quote pairing suppresses pairing adjacent to word characters.
 */
static void test_quotes_prose(void) {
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

/**
 * verify single quotes do not auto-pair inside Rust-style generic angle brackets.
 */
static void test_rust_lifetimes(void) {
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

/**
 * verify backspace between an empty matching pair deletes both delimiters.
 */
static void test_backspace_pair(void) {
    static const char* const OPEN = "([{\"'`";
    for (u32 index = 0; index < 6U; index += 1U) {
        Fx fx = { 0 };
        pairs_init(&fx, "a ");
        char script[8] = { 'A', OPEN[index], 0 };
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

/**
 * verify enter between matching brackets opens an indented middle line.
 */
static void test_enter_brackets(void) {
    static const char* const OPEN = "([{";
    static const char* const WANT[] = { "(\n    x\n)", "[\n    x\n]", "{\n    x\n}" };
    for (u32 index = 0; index < 3U; index += 1U) {
        Fx fx = { 0 };
        pairs_init(&fx, "");
        char script[8] = { 'i', OPEN[index], '<', 'C', 'R', '>', 'x', 0 };
        keys(&fx, script);
        FX_TEXT(&fx, WANT[index]);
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

/**
 * verify enter between brackets respects language indent strings and expandtab settings.
 */
static void test_enter_lang_indent(void) {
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

/**
 * verify typing an opener in select mode wraps each selection in a delimiter pair.
 */
static void test_select_surround(void) {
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

/**
 * verify auto-pairs handles pairing, skipping, enter, and backspace across multiple cursors.
 */
static void test_multi_cursor(void) {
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

/**
 * verify bracketed paste inserts characters literally without auto-pairing.
 */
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

/**
 * verify an entire insert session with paired edits reverts in one undo step.
 */
static void test_one_undo_group(void) {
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

/**
 * verify toggling the auto_pairs option enables, disables, and validates values.
 */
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

/**
 * verify default options enable auto-pairs and completion while fixtures start disabled.
 */
static void test_defaults_state(void) {
    Fx fx = { 0 };
    fx_init(&fx, "");
    TEST_ASSERT(!fx.ws->options.auto_pairs && !fx.ws->options.auto_completion);
    fx_destroy(&fx);
    WsOptions defaults = ws_options_default();
    TEST_ASSERT(defaults.auto_pairs && defaults.auto_completion);
    TEST_ASSERT(defaults.completion_delay_ms == 150U && defaults.completion_min_chars == 2U);
}

/**
 * verify accepting a completion item allows subsequent openers to pair normally.
 */
static void test_popup_then_pairs(void) {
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

/**
 * write null-terminated text to a file path, aborting if opening fails.
 *
 * @param path destination file path
 * @param text contents to write
 */
static void write_file(const char* path, const char* text) {
    FILE* file = fopen(path, "wb");
    TEST_ASSERT(file != nullptr);
    fwrite(text, 1, strlen(text), file);
    fclose(file);
}

/**
 * create a temporary configuration directory populated with languages.toml and empty rc.
 *
 * @param config output configuration directory handles
 * @param toml contents written to languages.toml
 */
static void cfg_init(Cfg* config, const char* toml) {
    char tmpl[] = "/tmp/novus_pairs_XXXXXX";
    TEST_ASSERT(mkdtemp(tmpl) != nullptr);
    TEST_ASSERT(strlen(tmpl) < sizeof(config->dir));
    strcpy(config->dir, tmpl);
    test_fmt(config->toml, sizeof(config->toml), "%s/languages.toml", config->dir);
    test_fmt(config->rc, sizeof(config->rc), "%s/rc", config->dir);
    write_file(config->toml, toml);
    write_file(config->rc, "");
}

/**
 * remove a temporary configuration directory created by cfg_init.
 *
 * @param config configuration directory handles to delete
 */
static void cfg_destroy(Cfg* config) {
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", config->dir);
    TEST_ASSERT(system(cmd) == 0);
}

/**
 * load configuration files into the fixture workspace.
 *
 * @param fx active editor fixture
 * @param config configuration paths to load
 */
static void cfg_load(Fx* fx, const Cfg* config) {
    arena_reset(fx->frame);
    ConfigLoadSpec spec = {
        .languages_path = slice_from_cstr(config->toml),
        .rc_path = slice_from_cstr(config->rc),
        .skip_rc = false,
        .skip_languages = false,
    };
    TEST_ASSERT(config_load(config_bridge_port(fx->ws), fx->frame, &spec) == STATUS_OK);
}

/**
 * create an empty file in the config directory and open it in the fixture editor.
 *
 * @param fx active editor fixture
 * @param config configuration directory owning the file
 * @param name basename of the file to create and open
 */
static void open_in(Fx* fx, const Cfg* config, const char* name) {
    char path[400];
    test_fmt(path, sizeof(path), "%s/%s", config->dir, name);
    write_file(path, "");
    char line[500];
    test_fmt(line, sizeof(line), "e %s", path);
    arena_reset(fx->frame);
    TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line)) == STATUS_OK);
    fx_view(fx)->cfg.show_line_numbers = false;
    fx_view(fx)->cfg.wordwrap = false;
}

/**
 * verify per-language auto_pairs tables override or clear the default pair list.
 */
static void test_lang_pair_list(void) {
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
    LangPairs zl_pairs = { 0 };
    if (zl != nullptr) {
        zl_pairs = langconf_entry_pairs(zl);
    }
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

/**
 * check whether the language configuration error buffer contains a substring.
 *
 * @param fx active editor fixture
 * @param needle substring to search for
 * @return true when needle appears in langconf errors
 */
static bool errors_have(const Fx* fx, const char* needle) {
    ByteSlice all = langconf_errors(fx->ws->langconf);
    ByteSlice want = slice_from_cstr(needle);
    for (u64 index = 0; index + want.len <= all.len; index += 1U) {
        if (slice_eq(slice_sub(all, index, index + want.len), want)) {
            return true;
        }
    }
    return false;
}

/**
 * verify malformed per-language auto_pairs entries produce diagnostics without dropping valid ones.
 */
static void test_lang_pair_errors(void) {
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

/**
 * register and execute all auto-pairs unit tests.
 *
 * @return zero on success
 */
int main(void) {
    toml_runtime_init();
    static const TestCase cases[] = {
        { "openers_pair_with_cursor_between", test_openers_pair },
        { "typing_a_closer_skips_the_same_closer", test_closer_skip },
        { "quotes_follow_the_prose_rule", test_quotes_prose },
        { "rust_lifetimes", test_rust_lifetimes },
        { "backspace_between_an_empty_pair", test_backspace_pair },
        { "enter_between_brackets", test_enter_brackets },
        { "enter_uses_the_language_indent", test_enter_lang_indent },
        { "select_mode_surround", test_select_surround },
        { "multi_cursor", test_multi_cursor },
        { "paste_never_pairs", test_paste_never_pairs },
        { "one_undo_group", test_one_undo_group },
        { "option_disables_pairs", test_option_disables_pairs },
        { "defaults", test_defaults_state },
        { "popup_acceptance_then_pairs", test_popup_then_pairs },
        { "language_pair_list", test_lang_pair_list },
        { "language_pair_list_errors", test_lang_pair_errors },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
