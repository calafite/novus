/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-10
 */
#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/ex.h"
#include "editor/workspace.h"
#include "syntax/lex.h"
#include "syntax/lex_shell.h"
#include "syntax/state_table.h"
#include "syntax/syntax.h"
#include "editor_test_util.h"
#include "lex_test_util.h"
#include "syntax_test_util.h"
#include "test_harness.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

constexpr uint32_t ALL_KIND_COUNT = 7;

static const LexerKind ALL_KINDS[ALL_KIND_COUNT] = {
    LEXER_PLAIN, LEXER_C, LEXER_SHELL, LEXER_MARKDOWN, LEXER_DIFF, LEXER_JSON, LEXER_TOML,
};

static bool state_is(const LexFx* fx, const char* bytes, uint64_t len) {
    ByteSlice rec = state_table_get(&fx->table, fx->state);
    return slice_eq(rec, slice_from_parts((const uint8_t*)bytes, len));
}

static bool state_is_default(const LexFx* fx) {
    return line_state_eq(fx->state, LINE_STATE_DEFAULT);
}

static void test_shell_words_and_comments(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_SHELL);
    EXPECT_LINE(&fx, "#!/bin/sh", "C0-9");
    EXPECT_LINE(
        &fx, "if [ -f x ]; then echo hi; fi # c",
        "K0-2 F3-4 F10-11 O11-12 K13-17 F18-22 O25-26 K27-29 C30-33"
    );
    EXPECT_LINE(&fx, "echo a#b # c", "F0-4 C9-12");
    EXPECT_LINE(&fx, "echo 'x'#y", "F0-4 S5-8");
    EXPECT_LINE(&fx, "while true; do :; done", "K0-5 F6-10 O10-11 K12-14 F15-16 O16-17 K18-22");
    EXPECT_LINE(&fx, "echo if then fi", "F0-4");
    EXPECT_LINE(&fx, "! cmd || ls &", "K0-1 O6-8 O12-13");
    EXPECT_LINE(&fx, "[[ -n $x ]] && exit 1", "F0-2 V6-8 F9-11 O12-14 F15-19 N20-21");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

static void test_shell_quotes(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_SHELL);
    EXPECT_LINE(&fx, "echo 'it''s' \"a\\\"b\"", "F0-4 S5-12 S13-19");
    EXPECT_LINE(&fx, "echo 'open", "F0-4 S5-10");
    TEST_ASSERT(state_is(&fx, "\x01\x00", 2));
    EXPECT_LINE(&fx, "still $x # not a comment", "S0-24");
    EXPECT_LINE(&fx, "end' done", "S0-4");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(
        &fx, "echo \"a $b ${c:-d} $(e f) `g` $1 $@ $?\" x",
        "F0-4 S5-8 V8-10 S10-11 V11-18 S18-19 V19-25 S25-26 V26-29 S29-30 V30-32 S32-33 V33-35 "
        "S35-36 V36-38 S38-39"
    );
    EXPECT_LINE(&fx, "echo \"multi", "F0-4 S5-11");
    TEST_ASSERT(state_is(&fx, "\x02\x00", 2));
    EXPECT_LINE(&fx, "line \\\" $v", "S0-8 V8-10");
    EXPECT_LINE(&fx, "close\" echo done", "S0-6");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

static void test_shell_variables_assignments_functions(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_SHELL);
    EXPECT_LINE(&fx, "FOO=bar BAZ+=1 cmd", "V0-3 O3-4 V8-11 O11-13 N13-14");
    EXPECT_LINE(&fx, "export A=5 B", "F0-6 V7-8 O8-9 N9-10");
    EXPECT_LINE(&fx, "echo a=b", "F0-4");
    EXPECT_LINE(&fx, "X=\"q\" echo", "V0-1 O1-2 S2-5 F6-10");
    EXPECT_LINE(&fx, "function f { :; }", "K0-8 F9-10 K11-12 F13-14 O14-15 K16-17");
    EXPECT_LINE(
        &fx, "g () { echo $$ $! $# $0; }",
        "F0-1 O2-4 K5-6 F7-11 V12-14 V15-17 V18-20 V21-23 O23-24 K25-26"
    );
    EXPECT_LINE(&fx, "for i in a b; do", "K0-3 K6-8 O12-13 K14-16");
    EXPECT_LINE(&fx, "case $x in a|b) ;; esac", "K0-4 V5-7 K8-10 O12-13 O14-15 O16-18 K19-23");
    EXPECT_LINE(&fx, "select s in x; do", "K0-6 K9-11 O13-14 K15-17");
    EXPECT_LINE(
        &fx, "echo $((1 + (2 * 3))) $(( $(x) ))",
        "F0-4 O5-8 N8-9 O12-13 N13-14 N17-18 O18-21 O22-25 O26-28 O29-30 O31-33"
    );
    lexfx_destroy(&fx);
}

static void test_shell_numbers_and_redirections(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_SHELL);
    EXPECT_LINE(&fx, "cmd 2>&1 >out 12 0x1F 1a", "O4-7 N7-8 O9-10 N14-16 N17-21");
    EXPECT_LINE(&fx, "diff <(a) >(b) <<< word", "O5-7 O8-9 O10-12 O13-14 O15-18");
    lexfx_destroy(&fx);
}

static void test_shell_heredoc_bare_and_carried_state(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_SHELL);
    EXPECT_LINE(&fx, "cat <<EOF | grep x", "O4-6 X6-9 O10-11");
    TEST_ASSERT(state_is(
        &fx,
        "\x03\x00"
        "EOF",
        5
    ));
    EXPECT_LINE(&fx, "plain $name and ${other} \"q\" 'r' # no", "S0-6 V6-11 S11-16 V16-24 S24-37");
    EXPECT_LINE(&fx, "", "");
    EXPECT_LINE(&fx, "  EOF", "S0-5");
    EXPECT_LINE(&fx, "EOF ", "S0-4");
    EXPECT_LINE(&fx, "EOFX", "S0-4");
    TEST_ASSERT(state_is(
        &fx,
        "\x03\x00"
        "EOF",
        5
    ));
    EXPECT_LINE(&fx, "EOF", "X0-3");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "EOF", "");
    lexfx_destroy(&fx);
}

static void test_shell_heredoc_quoting_forms(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_SHELL);
    EXPECT_LINE(&fx, "cat <<-EOF", "O4-7 X7-10");
    TEST_ASSERT(state_is(
        &fx,
        "\x03\x01"
        "EOF",
        5
    ));
    EXPECT_LINE(&fx, "\t\tbody $x", "S0-7 V7-9");
    EXPECT_LINE(&fx, "\t\tEOF", "X2-5");
    TEST_ASSERT(state_is_default(&fx));

    EXPECT_LINE(&fx, "cat <<'RAW'", "O4-6 X6-11");
    TEST_ASSERT(state_is(
        &fx,
        "\x03\x02"
        "RAW",
        5
    ));
    EXPECT_LINE(&fx, "no $expansion `here`", "S0-20");
    EXPECT_LINE(&fx, "RAW", "X0-3");
    TEST_ASSERT(state_is_default(&fx));

    EXPECT_LINE(&fx, "cat <<\"Q T\"", "O4-6 X6-11");
    TEST_ASSERT(state_is(
        &fx,
        "\x03\x02"
        "Q T",
        5
    ));
    EXPECT_LINE(&fx, "Q T", "X0-3");

    EXPECT_LINE(&fx, "cat <<\\E", "O4-6 X6-8");
    TEST_ASSERT(state_is(
        &fx,
        "\x03\x02"
        "E",
        3
    ));
    EXPECT_LINE(&fx, "E", "X0-1");

    EXPECT_LINE(&fx, "cat <<-'X'Y", "O4-7 X7-11");
    TEST_ASSERT(state_is(
        &fx,
        "\x03\x03"
        "XY",
        4
    ));
    EXPECT_LINE(&fx, "\tXY", "X1-3");
    TEST_ASSERT(state_is_default(&fx));

    EXPECT_LINE(&fx, "cat << EOF", "O4-6 X7-10");
    TEST_ASSERT(state_is(
        &fx,
        "\x03\x00"
        "EOF",
        5
    ));
    EXPECT_LINE(&fx, "EOF\r", "X0-3");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

static void test_shell_heredoc_limits(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_SHELL);
    EXPECT_LINE(&fx, "cat <<A <<B", "O4-6 X6-7 O8-10 X10-11");
    TEST_ASSERT(state_is(
        &fx,
        "\x03\x00"
        "A",
        3
    ));
    EXPECT_LINE(&fx, "A", "X0-1");
    TEST_ASSERT(state_is_default(&fx));

    const char* longest = "cat <<12345678901234567890123456789012";
    lexfx_line(&fx, longest);
    TEST_ASSERT(!state_is_default(&fx));
    TEST_ASSERT(state_table_get(&fx.table, fx.state).len == 2U + 32U);
    EXPECT_LINE(&fx, "12345678901234567890123456789012", "X0-32");
    TEST_ASSERT(state_is_default(&fx));

    lexfx_line(&fx, "cat <<123456789012345678901234567890123");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "cat <<<here", "O4-7");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_line(&fx, "echo $((1<<2))");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_line(&fx, "cat <<");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_line(&fx, "echo \"a <<X");
    TEST_ASSERT(state_is(&fx, "\x02\x00", 2));
    lexfx_line(&fx, "\" ; cat <<X ; echo 'y");
    TEST_ASSERT(state_is(&fx, "\x01\x00", 2));
    lexfx_destroy(&fx);
}

static void expect_interpreter(const char* first_line, const char* want) {
    ByteSlice got = lex_shell_interpreter(slice_from_cstr(first_line));
    TEST_ASSERT(slice_eq(got, slice_from_cstr(want)));
}

static void test_shell_shebang_interpreters(void) {
    expect_interpreter("#!/bin/sh", "sh");
    expect_interpreter("#!/bin/bash -e", "bash");
    expect_interpreter("#! /usr/bin/env bash", "bash");
    expect_interpreter("#!/usr/bin/env -S FOO=1 zsh -f", "zsh");
    expect_interpreter("#!/usr/bin/env", "");
    expect_interpreter("# comment", "");
    expect_interpreter("", "");
    TEST_ASSERT(lex_shell_is_interpreter(slice_from_cstr("dash")));
    TEST_ASSERT(!lex_shell_is_interpreter(slice_from_cstr("python3")));
    TEST_ASSERT(!lex_shell_is_interpreter(slice_empty()));
}

static void test_markdown_blocks(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_MARKDOWN);
    EXPECT_LINE(&fx, "# Title *x* `y`", "H0-15");
    EXPECT_LINE(&fx, "###### six", "H0-10");
    EXPECT_LINE(&fx, "####### seven", "");
    EXPECT_LINE(&fx, "#nospace", "");
    EXPECT_LINE(&fx, "  ## indented", "H2-13");
    EXPECT_LINE(&fx, "Setext", "");
    EXPECT_LINE(&fx, "======", "H0-6");
    EXPECT_LINE(&fx, "> quote **b**", "O0-1 B8-13");
    EXPECT_LINE(&fx, "> > nested", "O0-1 O2-3");
    EXPECT_LINE(&fx, "- item `c`", "O0-1 Q7-10");
    EXPECT_LINE(&fx, "  12. numbered", "O2-5");
    EXPECT_LINE(&fx, "+ plus", "O0-1");
    EXPECT_LINE(&fx, "-notalist", "");
    EXPECT_LINE(&fx, "* * *", "O0-5");
    EXPECT_LINE(&fx, "___", "O0-3");
    EXPECT_LINE(&fx, "- - -", "O0-5");
    EXPECT_LINE(&fx, "--", "");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

static void test_markdown_inline(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_MARKDOWN);
    EXPECT_LINE(&fx, "a *em* b **st** c ***both*** d", "E2-6 B9-15 B18-28");
    EXPECT_LINE(&fx, "_u_ __s__ snake_case_x", "E0-3 B4-9");
    EXPECT_LINE(&fx, "* not em", "O0-1");
    EXPECT_LINE(&fx, "2 * 3 * 4", "");
    EXPECT_LINE(&fx, "unclosed *star", "");
    EXPECT_LINE(&fx, "``a`b`` and `c` and `open", "Q0-7 Q12-15");
    EXPECT_LINE(&fx, "\\*esc\\* *y*", "E8-11");
    EXPECT_LINE(
        &fx, "[t](http://u 'x') [r][id] [plain] ![i](p)", "L0-3 S3-17 L18-21 S21-25 L34-38 S38-41"
    );
    EXPECT_LINE(&fx, "[ref]: http://x.y", "L0-5 S7-17");
    EXPECT_LINE(&fx, "<http://a.b> <me@x.y> <notlink> 1 < 2", "L0-12 L13-21");
    EXPECT_LINE(&fx, "x <!-- c --> y *e*", "C2-12 E15-18");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

static void test_markdown_html_comment_spans_lines(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_MARKDOWN);
    EXPECT_LINE(&fx, "<!-- start", "C0-10");
    TEST_ASSERT(state_is(&fx, "\x02\x00\x00\x00\x00", 5));
    EXPECT_LINE(&fx, "# still comment", "C0-15");
    EXPECT_LINE(&fx, "", "");
    EXPECT_LINE(&fx, "end --> after *e*", "C0-7 E14-17");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

static void test_markdown_fences_and_embedded_state(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_MARKDOWN);
    EXPECT_LINE(&fx, "```c", "O0-3 X3-4");
    TEST_ASSERT(state_is(&fx, "\x01\x00`\x03\x01", 5));
    EXPECT_LINE(&fx, "int x; /* open", "T0-3 C7-14");
    TEST_ASSERT(state_table_get(&fx.table, fx.state).len == 5U + 2U);
    TEST_ASSERT(state_table_get(&fx.table, fx.state).ptr[5] == 1);
    EXPECT_LINE(&fx, "``` still comment", "C0-17");
    EXPECT_LINE(&fx, "*/ int y;", "C0-2 T3-6");
    EXPECT_LINE(&fx, "```", "O0-3");
    TEST_ASSERT(state_is_default(&fx));

    EXPECT_LINE(&fx, "~~~~ Bash {x}", "O0-4 X5-13");
    TEST_ASSERT(state_is(&fx, "\x01\x00~\x04\x02", 5));
    EXPECT_LINE(&fx, "~~~", "");
    EXPECT_LINE(&fx, "cat <<EOF", "O4-6 X6-9");
    TEST_ASSERT(state_table_get(&fx.table, fx.state).len == 5U + 5U);
    EXPECT_LINE(&fx, "~~~~~ ", "O0-5");
    TEST_ASSERT(state_is_default(&fx));

    EXPECT_LINE(&fx, "```json", "O0-3 X3-7");
    EXPECT_LINE(&fx, "{\"k\": 1}", "O0-1 R1-4 O4-5 N6-7 O7-8");
    EXPECT_LINE(&fx, "```", "O0-3");
    EXPECT_LINE(&fx, "```toml", "O0-3 X3-7");
    EXPECT_LINE(&fx, "a = true", "R0-1 O2-3 X4-8");
    EXPECT_LINE(&fx, "```", "O0-3");
    EXPECT_LINE(&fx, "```diff", "O0-3 X3-7");
    EXPECT_LINE(&fx, "+added", "a0-6");
    EXPECT_LINE(&fx, "```", "O0-3");
    EXPECT_LINE(&fx, "```cobol", "O0-3 X3-8");
    EXPECT_LINE(&fx, "  plain code", "Q2-12");
    EXPECT_LINE(&fx, "", "");
    EXPECT_LINE(&fx, "```", "O0-3");
    EXPECT_LINE(&fx, "```md", "O0-3 X3-5");
    EXPECT_LINE(&fx, "# not nested", "Q0-12");
    EXPECT_LINE(&fx, "```", "O0-3");
    EXPECT_LINE(&fx, "``` has `tick`", "Q8-14");
    lexfx_destroy(&fx);
}

static void test_markdown_nested_state_is_bounded(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_MARKDOWN);
    lexfx_line(&fx, "```sh");
    lexfx_line(&fx, "cat <<12345678901234567890123456789012");
    TEST_ASSERT(state_table_get(&fx.table, fx.state).len == 5U + 2U + 32U);
    TEST_ASSERT(state_table_get(&fx.table, fx.state).len <= STATE_RECORD_MAX);
    EXPECT_LINE(&fx, "12345678901234567890123456789012", "X0-32");
    EXPECT_LINE(&fx, "```", "O0-3");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

static void test_diff_line_classes(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_DIFF);
    EXPECT_LINE(&fx, "commit abc", "m0-10");
    EXPECT_LINE(&fx, "diff --git a/x b/x", "m0-18");
    EXPECT_LINE(&fx, "index 1..2 100644", "m0-17");
    EXPECT_LINE(&fx, "new file mode 100644", "m0-20");
    EXPECT_LINE(&fx, "--- a/x", "m0-7");
    EXPECT_LINE(&fx, "+++ b/x", "m0-7");
    EXPECT_LINE(&fx, "@@ -1,2 +3,4 @@ void f(void)", "h0-15 F16-28");
    TEST_ASSERT(!state_is_default(&fx));
    EXPECT_LINE(&fx, " ctx", "");
    EXPECT_LINE(&fx, "", "");
    EXPECT_LINE(&fx, "-gone", "d0-5");
    EXPECT_LINE(&fx, "+new", "a0-4");
    EXPECT_LINE(&fx, "+new2", "a0-5");
    EXPECT_LINE(&fx, "\\ No newline at end of file", "C0-27");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "Binary files a and b differ", "m0-27");
    EXPECT_LINE(&fx, "stray text", "");
    lexfx_destroy(&fx);
}

static void test_diff_hunk_counts_decide_file_headers(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_DIFF);
    EXPECT_LINE(&fx, "@@ -5 +5 @@", "h0-11");
    EXPECT_LINE(&fx, "--- removed line", "d0-16");
    EXPECT_LINE(&fx, "+++ added line", "a0-14");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "--- a/next", "m0-10");
    EXPECT_LINE(&fx, "@@ -3 +3 @@", "h0-11");
    EXPECT_LINE(&fx, "-x", "d0-2");
    EXPECT_LINE(&fx, "+y", "a0-2");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "@@ -0,0 +1,2 @@", "h0-15");
    EXPECT_LINE(&fx, "+a", "a0-2");
    EXPECT_LINE(&fx, "diff cut short", "m0-14");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "@@ garbage", "h0-10");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "@@@ -1,2 -1,2 +1,2 @@@ ctx", "h0-22 F23-26");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "@@ -99999999999,1 +1 @@", "h0-23");
    lexfx_destroy(&fx);
}

static void test_json_tokens(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_JSON);
    EXPECT_LINE(
        &fx, "{ \"k\": \"v\", \"n\" : -1.5e+3, \"a\": [true,false,null,0] }",
        "O0-1 R2-5 O5-6 S7-10 O10-11 R12-15 O16-17 N18-25 O25-26 R27-30 O30-31 O32-33 X33-37 "
        "O37-38 X38-43 O43-44 X44-48 O48-49 N49-50 O50-51 O52-53"
    );
    EXPECT_LINE(&fx, "\"esc\\\"aped\"", "S0-11");
    EXPECT_LINE(&fx, "\"unterminated", "S0-13");
    EXPECT_LINE(&fx, "\"key\\\"\":1", "R0-7 O7-8 N8-9");
    EXPECT_LINE(&fx, "nul truth 12ab", "N10-12");
    EXPECT_LINE(&fx, "// line comment \"x\"", "C0-19");
    EXPECT_LINE(&fx, "1 /* a */ 2", "N0-1 C2-9 N10-11");
    EXPECT_LINE(&fx, "/* open", "C0-7");
    TEST_ASSERT(state_is(&fx, "\x01\x00", 2));
    EXPECT_LINE(&fx, "\"in\": comment", "C0-13");
    EXPECT_LINE(&fx, "*/ \"k\": 1", "C0-2 R3-6 O6-7 N8-9");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "[\"a\"\r", "O0-1 S1-4");
    lexfx_destroy(&fx);
}

static void test_toml_keys_tables_and_values(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_TOML);
    EXPECT_LINE(&fx, "# comment", "C0-9");
    EXPECT_LINE(&fx, "[a.\"b c\".d] # t", "O0-1 T1-2 T3-8 T9-10 O10-11 C12-15");
    EXPECT_LINE(&fx, "[[x.y]]", "O0-2 T2-3 T4-5 O5-7");
    EXPECT_LINE(&fx, "key = \"v\\\"q\" # c", "R0-3 O4-5 S6-12 C13-16");
    EXPECT_LINE(&fx, "'lit key' = 'v\\n'", "R0-9 O10-11 S12-17");
    EXPECT_LINE(&fx, "a.b.\"c\" = true", "R0-1 R2-3 R4-7 O8-9 X10-14");
    EXPECT_LINE(
        &fx, "n = [1, 0x1F, 0o7, 0b1, 1_000, +1.5e3, -3]",
        "R0-1 O2-3 O4-5 N5-6 O6-7 N8-12 O12-13 N14-17 O17-18 N19-22 O22-23 N24-29 O29-30 N31-37 "
        "O37-38 N39-41 O41-42"
    );
    EXPECT_LINE(&fx, "x = inf", "R0-1 O2-3 N4-7");
    EXPECT_LINE(
        &fx, "x = [-inf, +nan, nan]", "R0-1 O2-3 O4-5 N5-9 O9-10 N11-15 O15-16 N17-20 O20-21"
    );
    EXPECT_LINE(&fx, "d = 1979-05-27T07:32:00Z", "R0-1 O2-3 N4-24");
    EXPECT_LINE(&fx, "d = 1979-05-27 07:32:00.5-08:00 # c", "R0-1 O2-3 N4-31 C32-35");
    EXPECT_LINE(&fx, "t = 07:32:00", "R0-1 O2-3 N4-12");
    EXPECT_LINE(&fx, "bad = bare", "R0-3 O4-5");
    EXPECT_LINE(
        &fx, "i = { a = 1, 'b' = [1, 2], c = { d = false } }",
        "R0-1 O2-3 O4-5 R6-7 O8-9 N10-11 O11-12 R13-16 O17-18 O19-20 N20-21 O21-22 N23-24 O24-26 "
        "R27-28 O29-30 O31-32 R33-34 O35-36 X37-42 O43-44 O45-46"
    );
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

static void test_toml_multiline_strings_and_arrays(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_TOML);
    EXPECT_LINE(&fx, "s = \"\"\"first", "R0-1 O2-3 S4-12");
    TEST_ASSERT(state_is(&fx, "\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00", 11));
    EXPECT_LINE(&fx, "has \\\"\"\" escaped and # not comment", "S0-34");
    EXPECT_LINE(&fx, "x\"\"\"\" tail # c", "S0-5 C11-14");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "l = '''", "R0-1 O2-3 S4-7");
    TEST_ASSERT(state_is(&fx, "\x02\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00", 11));
    EXPECT_LINE(&fx, "raw \\ \"\"\" ' ''", "S0-14");
    EXPECT_LINE(&fx, "'''", "S0-3");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "e = \"\"\"\"\"\"", "R0-1 O2-3 S4-10");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "a = [", "R0-1 O2-3 O4-5");
    TEST_ASSERT(state_is(&fx, "\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00", 11));
    EXPECT_LINE(&fx, "  \"v\",  # c", "S2-5 O5-6 C8-11");
    EXPECT_LINE(&fx, "  key = 1,", "O6-7 N8-9 O9-10");
    EXPECT_LINE(&fx, "  { k = 1 },", "O2-3 R4-5 O6-7 N8-9 O10-12");
    EXPECT_LINE(&fx, "  {", "O2-3");
    TEST_ASSERT(state_is(&fx, "\x00\x00\x02\x02\x00\x00\x00\x00\x00\x00\x00", 11));
    EXPECT_LINE(&fx, "    k = 2", "R4-5 O6-7 N8-9");
    EXPECT_LINE(&fx, "  }", "O2-3");
    EXPECT_LINE(&fx, "]", "O0-1");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

static void check_spans_sane(LexerKind kind, const uint8_t* text, uint64_t len, bool utf8_clean) {
    StateTable table = { 0 };
    state_table_init(&table);
    TokenSpan spans[LEX_SPANS_MAX];
    LexOut out = { .spans = spans, .cap = LEX_SPANS_MAX };
    LineState state = LINE_STATE_DEFAULT;
    TEST_ASSERT(lex_line(kind, &table, state, slice_from_parts(text, len), &out) == STATUS_OK);
    state = out.state;
    uint32_t prev_end = 0;
    for (uint32_t i = 0; i < out.count; i += 1U) {
        TEST_ASSERT(spans[i].start < spans[i].end);
        TEST_ASSERT(spans[i].start >= prev_end);
        TEST_ASSERT(spans[i].end <= len);
        prev_end = spans[i].end;
        if (utf8_clean) {
            TEST_ASSERT((text[spans[i].start] & 0xC0U) != 0x80U);
            TEST_ASSERT(spans[i].end == len || (text[spans[i].end] & 0xC0U) != 0x80U);
        }
    }
    TokenSpan again[LEX_SPANS_MAX];
    LexOut out2 = { .spans = again, .cap = LEX_SPANS_MAX };
    ByteSlice whole = slice_from_parts(text, len);
    TEST_ASSERT(lex_line(kind, &table, LINE_STATE_DEFAULT, whole, &out2) == STATUS_OK);
    TEST_ASSERT(out2.count == out.count);
    TEST_ASSERT(out2.state.raw == out.state.raw);
    for (uint32_t i = 0; i < out.count; i += 1U) {
        TEST_ASSERT(again[i].start == spans[i].start && again[i].end == spans[i].end);
        TEST_ASSERT(again[i].kind == spans[i].kind);
    }
    state_table_destroy(&table);
}

static void test_all_lexers_never_split_multibyte_or_misorder(void) {
    const char* samples[] = {
        "\xC3\xA9 = \"\xC3\xBC\" # \xE5\xA4\x89\xE6\x95\xB0 ${\xC3\xA9} 'x\xF0\x9F\x98\x80'",
        "# \xC3\xA9 **\xC3\xBC** `\xE5\xA4\x89` [\xC3\xB1](\xC3\xA9) <\xC3\xA9@x.y> ```\xC3\xA9",
        "+\xC3\xA9 -\xC3\xBC @@ -1 +1 @@ \xE5\xA4\x89 diff \xC3\xA9",
        "{\"\xC3\xA9\": \"\xE5\xA4\x89\", \xC3\xBC: 1} // \xC3\xB1",
        "\xC3\xA9 = \"\xC3\xBC\" # \xE5\xA4\x89 [\xC3\xA9.\xC3\xBC] 1\xC3\xA9",
        "cat <<\xC3\xA9\xC3\xBC | x \\\xC3\xA9 \"a\\\xC3\xA9 z\" `\xC3\xA9`",
        "```\xC3\xA9 \xC3\xA9 ~~~ ***\xC3\xA9*** \\\xC3\xA9 [a\xC3\xA9]: \xC3\xA9",
        "\r",
        "",
    };
    for (uint32_t k = 0; k < ALL_KIND_COUNT; k += 1U) {
        for (uint32_t s = 0; s < sizeof(samples) / sizeof(samples[0]); s += 1U) {
            ByteSlice text = slice_from_cstr(samples[s]);
            check_spans_sane(ALL_KINDS[k], text.ptr, text.len, true);
        }
    }
}

static void test_all_lexers_survive_binary_and_invalid_bytes(void) {
    uint8_t junk[256];
    for (uint32_t round = 0; round < 8U; round += 1U) {
        for (uint32_t i = 0; i < sizeof(junk); i += 1U) {
            junk[i] = (uint8_t)((i * 37U + round * 11U + (i >> 3) * 5U) & 0xFFU);
        }
        for (uint32_t k = 0; k < ALL_KIND_COUNT; k += 1U) {
            check_spans_sane(ALL_KINDS[k], junk, sizeof(junk), false);
            check_spans_sane(ALL_KINDS[k], junk, 1U + round * 7U, false);
        }
    }
    const uint8_t nul_text[] = { 'a', 0, '"', 0, '`', 0, '<', '<', 0, '\'', 0xFF, 0xC3 };
    for (uint32_t k = 0; k < ALL_KIND_COUNT; k += 1U) {
        check_spans_sane(ALL_KINDS[k], nul_text, sizeof(nul_text), false);
    }
}

static void fill_pattern(HeapBuf* buf, const char* unit) {
    heap_buf_init(buf);
    uint64_t unit_len = strlen(unit);
    for (uint64_t i = 0; i + unit_len <= LEX_LINE_MAX; i += unit_len) {
        TEST_ASSERT(heap_buf_append(buf, unit, unit_len) == STATUS_OK);
    }
}

static void test_all_lexers_handle_long_lines_and_span_caps(void) {
    const char* units[] = { "1 \"a", "*a [b `c <d $(e ${f \"g 'h ", "@@ -1 +1 @@ +- \xC3\xA9" };
    for (uint32_t u = 0; u < sizeof(units) / sizeof(units[0]); u += 1U) {
        HeapBuf big = { 0 };
        fill_pattern(&big, units[u]);
        for (uint32_t k = 0; k < ALL_KIND_COUNT; k += 1U) {
            check_spans_sane(ALL_KINDS[k], big.data, big.len, u != 2U);
            StateTable table = { 0 };
            state_table_init(&table);
            TokenSpan spans[3];
            LexOut out = { .spans = spans, .cap = 3 };
            ByteSlice head = slice_from_parts(big.data, 2000);
            TEST_ASSERT(
                lex_line(ALL_KINDS[k], &table, LINE_STATE_DEFAULT, head, &out) == STATUS_OK
            );
            TEST_ASSERT(out.count <= 3);
            state_table_destroy(&table);
        }
        heap_buf_destroy(&big);
    }
}

static void test_garbled_state_records_decode_to_default(void) {
    StateTable table = { 0 };
    state_table_init(&table);
    const uint8_t garbage[][12] = {
        { 0xFF, 0xFF, 1, 2, 3 },
        { 3, 0 },
        { 1, 0, 'x', 99, 200, 1, 2, 3 },
        { 1, 0, '`', 3, 99, 1 },
        { 1, 0, '`', 3, 3, 1 },
        { 0, 0, 200, 1, 1, 1, 1, 1, 1, 1, 1 },
        { 1 },
    };
    const uint8_t lens[] = { 5, 2, 8, 6, 6, 11, 1 };
    for (uint32_t k = 0; k < ALL_KIND_COUNT; k += 1U) {
        for (uint32_t g = 0; g < sizeof(lens); g += 1U) {
            LineState st = LINE_STATE_DEFAULT;
            ByteSlice record = slice_from_parts(garbage[g], lens[g]);
            TEST_ASSERT(state_table_intern(&table, record, &st) == STATUS_OK);
            TokenSpan spans[64];
            LexOut out = { .spans = spans, .cap = 64 };
            ByteSlice line = slice_from_cstr("x = \"s\" 1 # c");
            TEST_ASSERT(lex_line(ALL_KINDS[k], &table, st, line, &out) == STATUS_OK);
        }
    }
    state_table_destroy(&table);
}

static void expect_detect(const char* path, const char* first_line, LexerKind want) {
    TEST_ASSERT(lexer_detect(slice_from_cstr(path), slice_from_cstr(first_line)) == want);
}

static void test_detection_by_extension_name_and_shebang(void) {
    ByteSlice none = slice_empty();
    TEST_ASSERT(lexer_detect(slice_from_cstr("a.sh"), none) == LEXER_SHELL);
    TEST_ASSERT(lexer_detect(slice_from_cstr("/x/a.bash"), none) == LEXER_SHELL);
    TEST_ASSERT(lexer_detect(slice_from_cstr("a.zsh"), none) == LEXER_SHELL);
    TEST_ASSERT(lexer_detect(slice_from_cstr("a.ksh"), none) == LEXER_SHELL);
    TEST_ASSERT(lexer_detect(slice_from_cstr("/h/.bashrc"), none) == LEXER_SHELL);
    TEST_ASSERT(lexer_detect(slice_from_cstr(".profile"), none) == LEXER_SHELL);
    TEST_ASSERT(lexer_detect(slice_from_cstr(".zshrc"), none) == LEXER_SHELL);
    TEST_ASSERT(lexer_detect(slice_from_cstr("PKGBUILD"), none) == LEXER_SHELL);
    TEST_ASSERT(lexer_detect(slice_from_cstr("a.md"), none) == LEXER_MARKDOWN);
    TEST_ASSERT(lexer_detect(slice_from_cstr("a.markdown"), none) == LEXER_MARKDOWN);
    TEST_ASSERT(lexer_detect(slice_from_cstr("a.diff"), none) == LEXER_DIFF);
    TEST_ASSERT(lexer_detect(slice_from_cstr("0001-x.patch"), none) == LEXER_DIFF);
    TEST_ASSERT(lexer_detect(slice_from_cstr("a.json"), none) == LEXER_JSON);
    TEST_ASSERT(lexer_detect(slice_from_cstr("a.jsonc"), none) == LEXER_JSON);
    TEST_ASSERT(lexer_detect(slice_from_cstr("Cargo.toml"), none) == LEXER_TOML);
    TEST_ASSERT(lexer_detect(slice_from_cstr("a.c"), slice_from_cstr("#!/bin/sh")) == LEXER_C);
    expect_detect("run", "#!/bin/sh", LEXER_SHELL);
    expect_detect("run", "#!/usr/bin/env bash", LEXER_SHELL);
    expect_detect("run", "#!/usr/bin/env -S zsh -f", LEXER_SHELL);
    expect_detect("run", "#! /bin/dash\r", LEXER_SHELL);
    expect_detect("run", "#!/usr/bin/python3", LEXER_PLAIN);
    expect_detect("run", "#!/usr/bin/env python", LEXER_PLAIN);
    expect_detect("run", "#!/bin/shell-not", LEXER_PLAIN);
    expect_detect("run", "echo hi", LEXER_PLAIN);
    expect_detect("", "#!/bin/sh", LEXER_SHELL);
    LexerKind kind = LEXER_PLAIN;
    TEST_ASSERT(lexer_from_name(slice_from_cstr("shell"), &kind) && kind == LEXER_SHELL);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("sh"), &kind) && kind == LEXER_SHELL);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("bash"), &kind) && kind == LEXER_SHELL);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("markdown"), &kind) && kind == LEXER_MARKDOWN);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("md"), &kind) && kind == LEXER_MARKDOWN);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("diff"), &kind) && kind == LEXER_DIFF);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("patch"), &kind) && kind == LEXER_DIFF);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("json"), &kind) && kind == LEXER_JSON);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("toml"), &kind) && kind == LEXER_TOML);
    TEST_ASSERT(!lexer_from_name(slice_from_cstr("data"), &kind));
    for (uint32_t i = 0; i < lexer_selectable_count(); i += 1U) {
        LexerKind selectable = lexer_selectable(i);
        TEST_ASSERT(lexer_from_name(lexer_name(selectable), &kind) && kind == selectable);
    }
    TEST_ASSERT(lexer_selectable_count() == ALL_KIND_COUNT);
}

static void write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fwrite(text, 1, strlen(text), f) == strlen(text));
    TEST_ASSERT(fclose(f) == 0);
}

static void test_open_and_set_syntax_use_the_shebang(void) {
    char sh_path[64];
    char py_path[64];
    (void)snprintf(sh_path, sizeof(sh_path), "/tmp/novus-lexers-%d-run", 4343);
    (void)snprintf(py_path, sizeof(py_path), "/tmp/novus-lexers-%d-py", 4343);
    write_file(sh_path, "#!/usr/bin/env bash\necho hi\n");
    write_file(py_path, "#!/usr/bin/env python3\nprint(1)\n");
    Fx fx = { 0 };
    fx_init(&fx, "");
    BufferId sh_id = BUFFER_NULL;
    BufferId py_id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(&fx.ws, &fx.frame, slice_from_cstr(sh_path), &sh_id) == STATUS_OK);
    TEST_ASSERT(ws_open_file(&fx.ws, &fx.frame, slice_from_cstr(py_path), &py_id) == STATUS_OK);
    TEST_ASSERT(ws_buffer(&fx.ws, sh_id)->syntax.kind == LEXER_SHELL);
    TEST_ASSERT(ws_buffer(&fx.ws, py_id)->syntax.kind == LEXER_PLAIN);
    ByteSlice md_path = slice_from_cstr("/tmp/novus-lexers-4343-x.md");
    TEST_ASSERT(ws_save_buffer(&fx.ws, py_id, &fx.frame, md_path, true) == STATUS_OK);
    TEST_ASSERT(ws_buffer(&fx.ws, py_id)->syntax.kind == LEXER_MARKDOWN);
    TEST_ASSERT(ws_reload_buffer(&fx.ws, sh_id, &fx.frame, true) == STATUS_OK);
    TEST_ASSERT(ws_buffer(&fx.ws, sh_id)->syntax.kind == LEXER_SHELL);
    fx_destroy(&fx);
    (void)remove(sh_path);
    (void)remove(py_path);
    (void)remove("/tmp/novus-lexers-4343-x.md");
}

static void append_text(HeapBuf* text, const char* s) {
    TEST_ASSERT(heap_buf_append(text, s, strlen(s)) == STATUS_OK);
}

static void append_numbered(HeapBuf* text, uint32_t count, const char* format) {
    for (uint32_t i = 0; i < count; i += 1U) {
        char line[160];
        int32_t len = snprintf(line, sizeof(line), format, i, i);
        TEST_ASSERT(len > 0);
        TEST_ASSERT(heap_buf_append(text, line, (uint64_t)len) == STATUS_OK);
    }
}

static void fx_from_heap(SynFx* fx, LexerKind kind, HeapBuf* text) {
    TEST_ASSERT(heap_buf_append(text, "", 1) == STATUS_OK);
    syn_fx_init(fx, kind, (const char*)text->data);
    heap_buf_destroy(text);
}

static uint64_t line_start_of(const SynFx* fx, uint64_t line) {
    uint64_t start = 0;
    TEST_ASSERT(buffer_line_start(&fx->buf, line, &start) == STATUS_OK);
    return start;
}

static uint64_t checkpoints_with_record(const SynFx* fx, const uint8_t* rec, uint64_t len) {
    const SyntaxCheckpoint* cps = (const SyntaxCheckpoint*)fx->cache.checkpoints.data;
    uint64_t count = fx->cache.checkpoints.len / (uint64_t)sizeof(SyntaxCheckpoint);
    uint64_t hits = 0;
    for (uint64_t i = 0; i < count; i += 1U) {
        ByteSlice have = state_table_get(&fx->cache.states, cps[i].state);
        if (slice_eq(have, slice_from_parts(rec, len))) {
            hits += 1U;
        }
    }
    return hits;
}

static uint64_t relex_count(SynFx* fx) {
    uint64_t before = fx->cache.lines_lexed;
    syn_finish(fx);
    return fx->cache.lines_lexed - before;
}

static void test_engine_all_lexers_match_reference(void) {
    const char* texts[] = {
        "",
        "\n",
        "x",
        "#!/bin/sh\ncat <<EOF\nbody\nEOF\n'a\nb' \"c\nd\" echo\r\n",
        "# T\n```c\n/* a\n*/\n```\n<!-- x\n-->\n~~~sh\ncat <<-E\n\tE\n~~~\n```toml\n\"\"\"\n",
        "diff --git a b\n--- a\n+++ b\n@@ -1,2 +1,2 @@\n--- x\n+++ y\n",
        "{ \"a\": [1, /* c\n */ true] }\n// x\n",
        "[t]\na = \"\"\"\nx\n\"\"\"\nb = [\n 1,\n { c = '''\n''' }\n]\n",
    };
    for (uint32_t k = 2; k < ALL_KIND_COUNT; k += 1U) {
        for (uint32_t t = 0; t < sizeof(texts) / sizeof(texts[0]); t += 1U) {
            SynFx fx = { 0 };
            syn_fx_init(&fx, ALL_KINDS[k], texts[t]);
            syn_check_clean(&fx, 1);
            syn_fx_destroy(&fx);
        }
    }
}

static void test_engine_shell_heredoc_across_checkpoints(void) {
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    append_text(&text, "cat <<EOF | tr a b\n");
    append_numbered(&text, 300, "body line %u $x%u 'q'\n");
    append_text(&text, "EOF\n");
    append_numbered(&text, 200, "echo after %u %u\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_SHELL, &text);
    syn_check_clean(&fx, 7);
    const uint8_t rec[] = { 3, 0, 'E', 'O', 'F' };
    TEST_ASSERT(checkpoints_with_record(&fx, rec, sizeof(rec)) >= 4);

    syn_apply(&fx, 0, 0, "#");
    uint64_t relexed = relex_count(&fx);
    TEST_ASSERT(relexed >= 300);
    TEST_ASSERT(checkpoints_with_record(&fx, rec, sizeof(rec)) == 0);
    syn_check_against_reference(&fx, 11);

    TEST_ASSERT(syn_history(&fx, false));
    syn_finish(&fx);
    TEST_ASSERT(checkpoints_with_record(&fx, rec, sizeof(rec)) >= 4);
    syn_check_against_reference(&fx, 11);

    syn_apply(&fx, line_start_of(&fx, 120), 0, "EOF\n");
    relexed = relex_count(&fx);
    TEST_ASSERT(relexed >= 1);
    TEST_ASSERT(relexed <= 2U * SYNTAX_CHECKPOINT_LINES + 300U);
    syn_check_against_reference(&fx, 13);

    uint64_t before = fx.cache.lines_lexed;
    syn_apply(&fx, line_start_of(&fx, 400), 0, "x");
    syn_finish(&fx);
    TEST_ASSERT(fx.cache.lines_lexed - before <= 2U * SYNTAX_CHECKPOINT_LINES);
    syn_check_against_reference(&fx, 13);
    syn_fx_destroy(&fx);
}

static void test_engine_shell_heredoc_terminator_edits(void) {
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    append_text(&text, "cat <<-'END'\n");
    append_numbered(&text, 150, "\tbody %u $x%u\n");
    append_text(&text, "\tEND\n");
    append_numbered(&text, 150, "echo \"s %u\" %u\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_SHELL, &text);
    syn_check_clean(&fx, 9);
    syn_apply(&fx, 9, 3, "STOP");
    syn_check_clean(&fx, 9);
    syn_apply(&fx, 9, 4, "END");
    syn_check_clean(&fx, 9);
    syn_apply(&fx, 6, 1, "");
    syn_check_clean(&fx, 9);
    syn_apply(&fx, 6, 0, "-");
    syn_check_clean(&fx, 9);
    TEST_ASSERT(syn_history(&fx, false));
    TEST_ASSERT(syn_history(&fx, false));
    syn_check_clean(&fx, 9);
    syn_fx_destroy(&fx);
}

static void test_engine_markdown_fence_with_embedded_c_across_checkpoints(void) {
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    append_text(&text, "# doc\n\n```c\n");
    append_numbered(&text, 200, "int v%u = %u; // note\n");
    append_text(&text, "```\n\ntail *text*\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_MARKDOWN, &text);
    syn_check_clean(&fx, 7);
    const uint8_t fence_c[] = { 1, 0, '`', 3, LEXER_C };
    TEST_ASSERT(checkpoints_with_record(&fx, fence_c, sizeof(fence_c)) >= 3);

    uint64_t before = fx.cache.lines_lexed;
    syn_apply(&fx, line_start_of(&fx, 20), 0, "x");
    syn_finish(&fx);
    TEST_ASSERT(fx.cache.lines_lexed - before <= 2U * SYNTAX_CHECKPOINT_LINES);
    syn_check_against_reference(&fx, 5);

    syn_apply(&fx, line_start_of(&fx, 30), 0, "/* open\n");
    uint64_t relexed = relex_count(&fx);
    TEST_ASSERT(relexed >= 150);
    syn_check_against_reference(&fx, 5);
    const uint8_t nested_comment[] = { 1, 0, '`', 3, LEXER_C, 1, 0 };
    TEST_ASSERT(checkpoints_with_record(&fx, nested_comment, sizeof(nested_comment)) >= 2);

    syn_apply(&fx, line_start_of(&fx, 100), 0, "*/\n");
    relexed = relex_count(&fx);
    TEST_ASSERT(relexed <= 2U * SYNTAX_CHECKPOINT_LINES + 70U);
    TEST_ASSERT(checkpoints_with_record(&fx, nested_comment, sizeof(nested_comment)) >= 1);
    syn_check_against_reference(&fx, 5);

    TEST_ASSERT(syn_history(&fx, false));
    TEST_ASSERT(syn_history(&fx, false));
    syn_check_clean(&fx, 5);

    syn_apply(&fx, line_start_of(&fx, 2), 3, "~~~");
    syn_check_clean(&fx, 5);
    syn_apply(&fx, line_start_of(&fx, 2), 3, "```");
    syn_check_clean(&fx, 5);
    syn_apply(&fx, line_start_of(&fx, 2) + 3, 1, "sh");
    syn_check_clean(&fx, 5);
    syn_apply(&fx, line_start_of(&fx, 2) + 3, 2, "");
    syn_check_clean(&fx, 5);
    syn_fx_destroy(&fx);
}

static void test_engine_markdown_nested_fence_state_converges(void) {
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    append_text(&text, "```sh\n");
    append_numbered(&text, 150, "echo \"line %u\" # %u\n");
    append_text(&text, "cat <<EOF\n");
    append_numbered(&text, 150, "hd %u $v%u\n");
    append_text(&text, "EOF\n```\n");
    append_numbered(&text, 100, "para %u *e* %u\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_MARKDOWN, &text);
    syn_check_clean(&fx, 7);
    uint64_t before = fx.cache.lines_lexed;
    syn_apply(&fx, line_start_of(&fx, 10), 0, "true; ");
    syn_finish(&fx);
    TEST_ASSERT(fx.cache.lines_lexed - before <= 2U * SYNTAX_CHECKPOINT_LINES);
    syn_check_against_reference(&fx, 7);

    syn_apply(&fx, line_start_of(&fx, 0), 5, "``");
    syn_check_clean(&fx, 7);
    syn_apply(&fx, line_start_of(&fx, 0), 2, "```sh");
    syn_check_clean(&fx, 7);
    syn_apply(&fx, line_start_of(&fx, 160), 0, "<!-- ");
    syn_check_clean(&fx, 7);
    syn_fx_destroy(&fx);
}

static void test_engine_toml_multiline_string_at_top(void) {
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    append_numbered(&text, 400, "key%u = \"value %u\" # c\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_TOML, &text);
    syn_check_clean(&fx, 17);
    syn_apply(&fx, 0, 0, "s = \"\"\"\n");
    uint64_t relexed = relex_count(&fx);
    TEST_ASSERT(relexed >= 400);
    syn_check_against_reference(&fx, 17);
    syn_apply(&fx, 0, 0, "x = [\n");
    syn_check_clean(&fx, 17);
    TEST_ASSERT(syn_history(&fx, false));
    TEST_ASSERT(syn_history(&fx, false));
    syn_check_clean(&fx, 17);
    uint64_t before = fx.cache.lines_lexed;
    syn_apply(&fx, line_start_of(&fx, 200) + 2, 0, "z");
    syn_finish(&fx);
    TEST_ASSERT(fx.cache.lines_lexed - before <= 2U * SYNTAX_CHECKPOINT_LINES);
    syn_fx_destroy(&fx);
}

static void test_engine_json_block_comment_at_top(void) {
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    append_numbered(&text, 300, "  \"k%u\": [%u, true],\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_JSON, &text);
    syn_check_clean(&fx, 13);
    syn_apply(&fx, 0, 0, "/*\n");
    TEST_ASSERT(relex_count(&fx) >= 300);
    syn_check_against_reference(&fx, 13);
    syn_apply(&fx, line_start_of(&fx, 50), 0, "*/\n");
    syn_check_clean(&fx, 13);
    syn_fx_destroy(&fx);
}

static void test_engine_diff_hunk_counts_across_checkpoints(void) {
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    append_text(&text, "diff --git a/f b/f\n--- a/f\n+++ b/f\n@@ -1,150 +1,150 @@\n");
    append_numbered(&text, 150, " ctx %u %u\n");
    append_text(&text, "--- a/g\n+++ b/g\n@@ -1 +1 @@\n-a\n+b\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_DIFF, &text);
    syn_check_clean(&fx, 5);
    syn_apply(&fx, line_start_of(&fx, 3), 0, "@@ -1,2 +1,2 @@\n-x\n+y\n");
    syn_check_clean(&fx, 5);
    syn_apply(&fx, line_start_of(&fx, 3), 15, "");
    syn_check_clean(&fx, 5);
    syn_fx_destroy(&fx);
}

static const char* const KIND_LINE_FORMATS[] = {
    "int v%u = %u; /* c */\n", "echo \"v%u\" $x%u # c\n",   "- item %u *e* %u `c`\n",
    "+added %u %u\n",          "{ \"k%u\": [%u, null] }\n", "k%u = [%u, 2] # c\n",
};

static const LexerKind KIND_LINE_KINDS[] = {
    LEXER_C, LEXER_SHELL, LEXER_MARKDOWN, LEXER_DIFF, LEXER_JSON, LEXER_TOML,
};

static void test_engine_stateless_edits_converge_for_every_lexer(void) {
    for (uint32_t k = 0; k < 6U; k += 1U) {
        HeapBuf text = { 0 };
        heap_buf_init(&text);
        append_numbered(&text, 1000, KIND_LINE_FORMATS[k]);
        SynFx fx = { 0 };
        fx_from_heap(&fx, KIND_LINE_KINDS[k], &text);
        syn_finish(&fx);
        uint64_t before = fx.cache.lines_lexed;
        syn_apply(&fx, line_start_of(&fx, 300) + 1, 0, "zz");
        syn_finish(&fx);
        uint64_t relexed = fx.cache.lines_lexed - before;
        TEST_ASSERT(relexed >= 1);
        TEST_ASSERT(relexed <= 2U * SYNTAX_CHECKPOINT_LINES);
        syn_check_against_reference(&fx, 37);
        syn_fx_destroy(&fx);
    }
}

static void test_engine_state_table_stays_small_for_repeated_states(void) {
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    for (uint32_t i = 0; i < 40U; i += 1U) {
        append_text(&text, "cat <<EOF\n");
        append_numbered(&text, 20, "line %u %u\n");
        append_text(&text, "EOF\n");
    }
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_SHELL, &text);
    syn_finish(&fx);
    TEST_ASSERT(state_table_count(&fx.cache.states) <= 4);
    syn_fx_destroy(&fx);
}

static const TestCase CASES[] = {
    { "shell_words_and_comments", test_shell_words_and_comments },
    { "shell_quotes", test_shell_quotes },
    { "shell_variables_assignments_functions", test_shell_variables_assignments_functions },
    { "shell_numbers_and_redirections", test_shell_numbers_and_redirections },
    { "shell_heredoc_bare_and_carried_state", test_shell_heredoc_bare_and_carried_state },
    { "shell_heredoc_quoting_forms", test_shell_heredoc_quoting_forms },
    { "shell_heredoc_limits", test_shell_heredoc_limits },
    { "shell_shebang_interpreters", test_shell_shebang_interpreters },
    { "markdown_blocks", test_markdown_blocks },
    { "markdown_inline", test_markdown_inline },
    { "markdown_html_comment_spans_lines", test_markdown_html_comment_spans_lines },
    { "markdown_fences_and_embedded_state", test_markdown_fences_and_embedded_state },
    { "markdown_nested_state_is_bounded", test_markdown_nested_state_is_bounded },
    { "diff_line_classes", test_diff_line_classes },
    { "diff_hunk_counts_decide_file_headers", test_diff_hunk_counts_decide_file_headers },
    { "json_tokens", test_json_tokens },
    { "toml_keys_tables_and_values", test_toml_keys_tables_and_values },
    { "toml_multiline_strings_and_arrays", test_toml_multiline_strings_and_arrays },
    { "all_lexers_never_split_multibyte_or_misorder",
      test_all_lexers_never_split_multibyte_or_misorder },
    { "all_lexers_survive_binary_and_invalid_bytes",
      test_all_lexers_survive_binary_and_invalid_bytes },
    { "all_lexers_handle_long_lines_and_span_caps",
      test_all_lexers_handle_long_lines_and_span_caps },
    { "garbled_state_records_decode_to_default", test_garbled_state_records_decode_to_default },
    { "detection_by_extension_name_and_shebang", test_detection_by_extension_name_and_shebang },
    { "open_and_set_syntax_use_the_shebang", test_open_and_set_syntax_use_the_shebang },
    { "engine_all_lexers_match_reference", test_engine_all_lexers_match_reference },
    { "engine_shell_heredoc_across_checkpoints", test_engine_shell_heredoc_across_checkpoints },
    { "engine_shell_heredoc_terminator_edits", test_engine_shell_heredoc_terminator_edits },
    { "engine_markdown_fence_with_embedded_c_across_checkpoints",
      test_engine_markdown_fence_with_embedded_c_across_checkpoints },
    { "engine_markdown_nested_fence_state_converges",
      test_engine_markdown_nested_fence_state_converges },
    { "engine_toml_multiline_string_at_top", test_engine_toml_multiline_string_at_top },
    { "engine_json_block_comment_at_top", test_engine_json_block_comment_at_top },
    { "engine_diff_hunk_counts_across_checkpoints",
      test_engine_diff_hunk_counts_across_checkpoints },
    { "engine_stateless_edits_converge_for_every_lexer",
      test_engine_stateless_edits_converge_for_every_lexer },
    { "engine_state_table_stays_small_for_repeated_states",
      test_engine_state_table_stays_small_for_repeated_states },
};

int main(void) {
    test_run_all(CASES, (uint32_t)(sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
