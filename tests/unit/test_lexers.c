/*
 * author: Walter Linhares
 * created: 2026-11-17
 * modified: 2026-12-30
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor_test_util.h"
#include "ex.h"
#include "lex_shell.h"
#include "lex_test_util.h"
#include "state_table.h"
#include "syntax/lex.h"
#include "syntax/language_defaults.h"
#include "syntax/syntax.h"
#include "syntax_internal.h"
#include "syntax_test_util.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

constexpr u32 ALL_KIND_COUNT = 26;

static const LexerKind ALL_KINDS[ALL_KIND_COUNT] = {
    LEXER_PLAIN,  LEXER_C,      LEXER_SHELL,    LEXER_MARKDOWN, LEXER_DIFF,       LEXER_JSON,
    LEXER_TOML,   LEXER_PYTHON, LEXER_RUST,     LEXER_GO,       LEXER_JAVASCRIPT, LEXER_TYPESCRIPT,
    LEXER_YAML,   LEXER_LUA,    LEXER_MAKEFILE, LEXER_SQL,      LEXER_ODIN,       LEXER_CMAKE,
    LEXER_GLEAM,  LEXER_JULIA,  LEXER_PASCAL,   LEXER_AGDA,     LEXER_ADA,        LEXER_FORTRAN,
    LEXER_SCHEME, LEXER_ZIG,
};

/**
 * check whether the fixture's interned state bytes match the expected slice.
 *
 * @param fx lexer fixture
 * @param bytes expected state record bytes
 * @param length expected byte length
 * @return true when the recorded state equals bytes
 */
static bool state_is(const LexFx* fx, const char* bytes, u64 length) {
    ByteSlice rec = state_table_get(fx->table, fx->state);
    return slice_eq(rec, slice_from_parts(reinterpret_cast(const u8*, bytes), length));
}

/**
 * check whether the fixture state equals the default line state.
 *
 * @param fx lexer fixture
 * @return true when state is LINE_STATE_DEFAULT
 */
static bool state_is_default(const LexFx* fx) {
    return line_state_eq(fx->state, LINE_STATE_DEFAULT);
}

/**
 * verify shell keywords, builtins, operators, variables, and comments.
 */
static void test_shell_words(void) {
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

/**
 * verify shell single and double quote lexing across multiple lines.
 */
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

/**
 * verify shell variable assignments, functions, control clauses, and arithmetic.
 */
static void test_shell_vars_funcs(void) {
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

/**
 * verify shell numeric tokens and redirection operators.
 */
static void test_shell_nums_redirs(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_SHELL);
    EXPECT_LINE(&fx, "cmd 2>&1 >out 12 0x1F 1a", "O4-7 N7-8 O9-10 N14-16 N17-21");
    EXPECT_LINE(&fx, "diff <(a) >(b) <<< word", "O5-7 O8-9 O10-12 O13-14 O15-18");
    lexfx_destroy(&fx);
}

/**
 * verify bare shell heredoc state tracking and terminator matching rules.
 */
static void test_shell_heredoc_state(void) {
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

/**
 * verify shell heredoc tab-strip, quoted, escaped, and spaced delimiter forms.
 */
static void test_shell_heredoc_quote(void) {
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

/**
 * verify shell heredoc delimiter length limits and non-heredoc operators.
 */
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
    TEST_ASSERT(state_table_get(fx.table, fx.state).len == 2U + 32U);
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

/**
 * assert that lex_shell_interpreter extracts want from first_line.
 *
 * @param first_line candidate shebang line
 * @param want expected interpreter name
 */
static void expect_interpreter(const char* first_line, const char* want) {
    ByteSlice got = lex_shell_interpreter(slice_from_cstr(first_line));
    TEST_ASSERT(slice_eq(got, slice_from_cstr(want)));
}

/**
 * verify shell shebang parsing and interpreter classification.
 */
static void test_shell_shebang(void) {
    expect_interpreter("#!/bin/sh", "sh");
    expect_interpreter("#!/bin/bash -e", "bash");
    expect_interpreter("#! /usr/bin/env bash", "bash");
    expect_interpreter("#!/usr/bin/env -S FOO=1 zsh -f", "zsh");
    expect_interpreter("#!/usr/bin/env", "");
    expect_interpreter("# comment", "");
    expect_interpreter("", "");
    const BuiltinLanguage* shell =
        language_defaults_detect(SLICE_LIT("unknown"), SLICE_LIT("#!/bin/dash"));
    TEST_ASSERT(shell != nullptr && slice_eq(slice_from_cstr(shell->name), SLICE_LIT("shell")));
    const BuiltinLanguage* python =
        language_defaults_detect(SLICE_LIT("unknown"), SLICE_LIT("#!/usr/bin/env python3"));
    TEST_ASSERT(python != nullptr && slice_eq(slice_from_cstr(python->name), SLICE_LIT("python")));
}

/**
 * verify markdown block-level headings, blockquotes, lists, and rules.
 */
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

/**
 * verify markdown inline emphasis, strong, code, links, and comments.
 */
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

/**
 * verify markdown html comments carry state across lines.
 */
static void test_md_html_comment(void) {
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

/**
 * verify markdown fenced code blocks embed child lexer state properly.
 */
static void test_md_fences_state(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_MARKDOWN);
    EXPECT_LINE(&fx, "```c", "O0-3 X3-4");
    TEST_ASSERT(state_is(&fx, "\x01\x00`\x03\x01", 5));
    EXPECT_LINE(&fx, "int x; /* open", "T0-3 C7-14");
    TEST_ASSERT(state_table_get(fx.table, fx.state).len == 5U + 2U);
    TEST_ASSERT(state_table_get(fx.table, fx.state).ptr[5] == 1);
    EXPECT_LINE(&fx, "``` still comment", "C0-17");
    EXPECT_LINE(&fx, "*/ int y;", "C0-2 T3-6");
    EXPECT_LINE(&fx, "```", "O0-3");
    TEST_ASSERT(state_is_default(&fx));

    EXPECT_LINE(&fx, "~~~~ Bash {x}", "O0-4 X5-13");
    TEST_ASSERT(state_is(&fx, "\x01\x00~\x04\x02", 5));
    EXPECT_LINE(&fx, "~~~", "");
    EXPECT_LINE(&fx, "cat <<EOF", "O4-6 X6-9");
    TEST_ASSERT(state_table_get(fx.table, fx.state).len == 5U + 5U);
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

/**
 * verify markdown nested fence and heredoc state stays within STATE_RECORD_MAX.
 */
static void test_md_nested_bound(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_MARKDOWN);
    lexfx_line(&fx, "```sh");
    lexfx_line(&fx, "cat <<12345678901234567890123456789012");
    TEST_ASSERT(state_table_get(fx.table, fx.state).len == 5U + 2U + 32U);
    TEST_ASSERT(state_table_get(fx.table, fx.state).len <= STATE_RECORD_MAX);
    EXPECT_LINE(&fx, "12345678901234567890123456789012", "X0-32");
    EXPECT_LINE(&fx, "```", "O0-3");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify diff lexer classifies headers, hunks, additions, deletions, and notes.
 */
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

/**
 * verify diff hunk line counts distinguish content lines from file headers.
 */
static void test_diff_hunk_counts(void) {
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

/**
 * verify json lexer tokens including keys, escapes, numbers, and jsonc comments.
 */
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

/**
 * verify toml tables, keys, numbers, dates, booleans, and inline tables.
 */
static void test_toml_keys_values(void) {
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

/**
 * verify toml multiline strings and nested multiline arrays and tables.
 */
static void test_toml_multiline(void) {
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

/**
 * assert spans produced by kind are ordered, bounded, deterministic, and optionally utf-8 safe.
 *
 * @param kind lexer kind to invoke
 * @param text input line bytes
 * @param length input line length in bytes
 * @param utf8_clean true to assert span edges never land on continuation bytes
 */
static void check_spans_sane(LexerKind kind, const u8* text, u64 length, bool utf8_clean) {
    StateTable* table = nullptr;
    TEST_ASSERT(syntax_state_table_create(test_allocator(), &table) == STATUS_OK);
    TokenSpan spans[LEX_SPANS_MAX];
    LexOut out = { .spans = spans, .cap = LEX_SPANS_MAX };
    LineState state = LINE_STATE_DEFAULT;
    TEST_ASSERT(lex_line(kind, table, state, slice_from_parts(text, length), &out) == STATUS_OK);
    state = out.state;
    u32 prev_end = 0;
    for (u32 i = 0; i < out.count; i += 1U) {
        TEST_ASSERT(spans[i].start < spans[i].end);
        TEST_ASSERT(spans[i].start >= prev_end);
        TEST_ASSERT(spans[i].end <= length);
        prev_end = spans[i].end;
        if (utf8_clean) {
            TEST_ASSERT((text[spans[i].start] & 0xC0U) != 0x80U);
            TEST_ASSERT(spans[i].end == length || (text[spans[i].end] & 0xC0U) != 0x80U);
        }
    }
    TokenSpan again[LEX_SPANS_MAX];
    LexOut out2 = { .spans = again, .cap = LEX_SPANS_MAX };
    ByteSlice whole = slice_from_parts(text, length);
    TEST_ASSERT(lex_line(kind, table, LINE_STATE_DEFAULT, whole, &out2) == STATUS_OK);
    TEST_ASSERT(out2.count == out.count);
    TEST_ASSERT(out2.state.raw == out.state.raw);
    for (u32 i = 0; i < out.count; i += 1U) {
        TEST_ASSERT(again[i].start == spans[i].start && again[i].end == spans[i].end);
        TEST_ASSERT(again[i].kind == spans[i].kind);
    }
    syntax_state_table_destroy(table);
}

/**
 * verify all built-in lexers preserve span order and utf-8 codepoint boundaries.
 */
static void test_all_utf8_order(void) {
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
    for (u32 k = 0; k < ALL_KIND_COUNT; k += 1U) {
        for (u32 s = 0; s < static_cast(u32, sizeof(samples) / sizeof(samples[0])); s += 1U) {
            ByteSlice text = slice_from_cstr(samples[s]);
            check_spans_sane(ALL_KINDS[k], text.ptr, text.len, true);
        }
    }
}

/**
 * verify all built-in lexers handle arbitrary binary and nul-containing inputs safely.
 */
static void test_all_binary_bytes(void) {
    u8 junk[256];
    for (u32 round = 0; round < 8U; round += 1U) {
        for (u32 i = 0; i < sizeof(junk); i += 1U) {
            junk[i] = static_cast(u8, (i * 37U + round * 11U + (i >> 3) * 5U) & 0xFFU);
        }
        for (u32 k = 0; k < ALL_KIND_COUNT; k += 1U) {
            check_spans_sane(ALL_KINDS[k], junk, sizeof(junk), false);
            check_spans_sane(ALL_KINDS[k], junk, 1U + round * 7U, false);
        }
    }
    const u8 nul_text[] = { 'a', 0, '"', 0, '`', 0, '<', '<', 0, '\'', 0xFF, 0xC3 };
    for (u32 k = 0; k < ALL_KIND_COUNT; k += 1U) {
        check_spans_sane(ALL_KINDS[k], nul_text, sizeof(nul_text), false);
    }
}

/**
 * repeat unit inside buffer until approaching LEX_LINE_MAX.
 *
 * @param buffer destination byte buffer
 * @param unit null-terminated repeating fragment
 */
static void fill_pattern(ByteBuffer* buffer, const char* unit) {
    byte_buffer_clear(buffer);
    u64 unit_len = strlen(unit);
    ByteSlice slice = slice_from_parts(reinterpret_cast(const u8*, unit), unit_len);
    for (u64 i = 0; i + unit_len <= LEX_LINE_MAX; i += unit_len) {
        TEST_ASSERT(byte_buffer_append(buffer, slice) == STATUS_OK);
    }
}

/**
 * verify all built-in lexers handle long lines and tight output span caps.
 */
static void test_long_span_caps(void) {
    const char* units[] = { "1 \"a", "*a [b `c <d $(e ${f \"g 'h ", "@@ -1 +1 @@ +- \xC3\xA9" };
    for (u32 u = 0; u < static_cast(u32, sizeof(units) / sizeof(units[0])); u += 1U) {
        ByteBuffer* big = nullptr;
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &big) == STATUS_OK);
        fill_pattern(big, units[u]);
        for (u32 k = 0; k < ALL_KIND_COUNT; k += 1U) {
            check_spans_sane(ALL_KINDS[k], byte_buffer_data(big), byte_buffer_length(big), u != 2U);
            StateTable* table = nullptr;
            TEST_ASSERT(syntax_state_table_create(test_allocator(), &table) == STATUS_OK);
            TokenSpan spans[3];
            LexOut out = { .spans = spans, .cap = 3 };
            ByteSlice head = slice_from_parts(byte_buffer_data(big), 2000);
            TEST_ASSERT(lex_line(ALL_KINDS[k], table, LINE_STATE_DEFAULT, head, &out) == STATUS_OK);
            TEST_ASSERT(out.count <= 3);
            syntax_state_table_destroy(table);
        }
        byte_buffer_destroy(big);
    }
}

/**
 * verify malformed interned state records decode safely across every lexer.
 */
static void test_garbled_states(void) {
    StateTable* table = nullptr;
    TEST_ASSERT(syntax_state_table_create(test_allocator(), &table) == STATUS_OK);
    const u8 garbage[][12] = {
        { 0xFF, 0xFF, 1, 2, 3 },
        { 3, 0 },
        { 1, 0, 'x', 99, 200, 1, 2, 3 },
        { 1, 0, '`', 3, 99, 1 },
        { 1, 0, '`', 3, 3, 1 },
        { 0, 0, 200, 1, 1, 1, 1, 1, 1, 1, 1 },
        { 1 },
    };
    const u8 lens[] = { 5, 2, 8, 6, 6, 11, 1 };
    for (u32 k = 0; k < ALL_KIND_COUNT; k += 1U) {
        for (u32 g = 0; g < sizeof(lens); g += 1U) {
            LineState st = LINE_STATE_DEFAULT;
            ByteSlice record = slice_from_parts(garbage[g], lens[g]);
            TEST_ASSERT(state_table_intern(table, record, &st) == STATUS_OK);
            TokenSpan spans[64];
            LexOut out = { .spans = spans, .cap = 64 };
            ByteSlice line = slice_from_cstr("x = \"s\" 1 # c");
            TEST_ASSERT(lex_line(ALL_KINDS[k], table, st, line, &out) == STATUS_OK);
        }
    }
    syntax_state_table_destroy(table);
}

/**
 * assert lexer_detect selects want for the given path and first line.
 *
 * @param path file path or basename
 * @param first_line first line of file content
 * @param want expected lexer kind
 */
static void expect_detect(const char* path, const char* first_line, LexerKind want) {
    TEST_ASSERT(lexer_detect(slice_from_cstr(path), slice_from_cstr(first_line)) == want);
}

/**
 * verify lexer detection by extension, basename, shebang, and name lookup.
 */
static void test_detect_ext_shebang(void) {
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
    expect_detect("run", "#!/usr/bin/python3", LEXER_PYTHON);
    expect_detect("run", "#!/usr/bin/env python", LEXER_PYTHON);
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
    for (u32 i = 0; i < lexer_selectable_count(); i += 1U) {
        LexerKind selectable = lexer_selectable(i);
        TEST_ASSERT(lexer_from_name(lexer_name(selectable), &kind) && kind == selectable);
    }
    TEST_ASSERT(lexer_selectable_count() == ALL_KIND_COUNT);
}

/**
 * write exact text bytes to path in binary mode.
 *
 * @param path destination file path
 * @param text null-terminated content to write
 */
static void write_file(const char* path, const char* text) {
    FILE* file = fopen(path, "wb");
    TEST_ASSERT(file != nullptr);
    TEST_ASSERT(fwrite(text, 1, strlen(text), file) == strlen(text));
    TEST_ASSERT(fclose(file) == 0);
}

/**
 * verify opening, saving, and reloading use shebang and extension detection.
 */
static void test_open_shebang_syntax(void) {
    char sh_path[64];
    char py_path[64];
    char md_buf[64];
    i32 pid = static_cast(i32, getpid());
    static_cast(void, snprintf(sh_path, sizeof(sh_path), "/tmp/novus-lexers-%d-run", pid));
    static_cast(void, snprintf(py_path, sizeof(py_path), "/tmp/novus-lexers-%d-py", pid));
    static_cast(void, snprintf(md_buf, sizeof(md_buf), "/tmp/novus-lexers-%d-x.md", pid));
    write_file(sh_path, "#!/usr/bin/env bash\necho hi\n");
    write_file(py_path, "#!/usr/bin/env python3\nprint(1)\n");
    Fx fx = { 0 };
    fx_init(&fx, "");
    BufferId sh_id = BUFFER_NULL;
    BufferId py_id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(sh_path), &sh_id) == STATUS_OK);
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(py_path), &py_id) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, sh_id)->syntax) == LEXER_SHELL);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, py_id)->syntax) == LEXER_PYTHON);
    ByteSlice md_path = slice_from_cstr(md_buf);
    TEST_ASSERT(ws_save_buffer(fx.ws, py_id, fx.frame, md_path, true) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, py_id)->syntax) == LEXER_MARKDOWN);
    TEST_ASSERT(ws_reload_buffer(fx.ws, sh_id, fx.frame, true) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, sh_id)->syntax) == LEXER_SHELL);
    fx_destroy(&fx);
    static_cast(void, remove(sh_path));
    static_cast(void, remove(py_path));
    static_cast(void, remove(md_buf));
}

/**
 * append null-terminated text to a byte buffer.
 *
 * @param text destination byte buffer
 * @param value null-terminated string to append
 */
static void append_text(ByteBuffer* text, const char* value) {
    TEST_ASSERT(byte_buffer_append(text, slice_from_cstr(value)) == STATUS_OK);
}

/**
 * append count copies of format with each %u replaced by the line index.
 *
 * @param text destination byte buffer
 * @param count number of lines to append
 * @param format template containing optional %u placeholders
 */
static void append_numbered(ByteBuffer* text, u32 count, const char* format) {
    for (u32 i = 0; i < count; i += 1U) {
        char num[16];
        i32 num_len = snprintf(num, sizeof(num), "%u", i);
        TEST_ASSERT(num_len > 0);
        ByteSlice num_slice =
            slice_from_parts(reinterpret_cast(const u8*, num), static_cast(u64, num_len));
        const char* cur = format;
        for (;;) {
            const char* ph = strstr(cur, "%u");
            if (ph == nullptr) {
                TEST_ASSERT(byte_buffer_append(text, slice_from_cstr(cur)) == STATUS_OK);
                break;
            }
            ByteSlice prefix =
                slice_from_parts(reinterpret_cast(const u8*, cur), static_cast(u64, ph - cur));
            TEST_ASSERT(byte_buffer_append(text, prefix) == STATUS_OK);
            TEST_ASSERT(byte_buffer_append(text, num_slice) == STATUS_OK);
            cur = ph + 2;
        }
    }
}

/**
 * initialize a syntax fixture from text and destroy the temporary buffer.
 *
 * @param fx syntax fixture to initialize
 * @param kind lexer kind to attach
 * @param text source buffer consumed and destroyed by this helper
 */
static void fx_from_heap(SynFx* fx, LexerKind kind, ByteBuffer* text) {
    TEST_ASSERT(
        byte_buffer_append(text, slice_from_parts(reinterpret_cast(const u8*, ""), 1)) == STATUS_OK
    );
    syn_fx_init(fx, kind, reinterpret_cast(const char*, byte_buffer_data(text)));
    byte_buffer_destroy(text);
}

/**
 * return the byte offset of the given zero-based line.
 *
 * @param fx syntax fixture
 * @param line zero-based line number
 * @return starting byte offset
 */
static u64 line_start_of(const SynFx* fx, u64 line) {
    u64 start = 0;
    TEST_ASSERT(buffer_line_start(fx->buf, line, &start) == STATUS_OK);
    return start;
}

/**
 * count checkpoints whose interned state bytes match rec.
 *
 * @param fx syntax fixture
 * @param rec expected state record bytes
 * @param length expected record length in bytes
 * @return number of matching checkpoints
 */
static u64 checkpoints_with_record(const SynFx* fx, const u8* rec, u64 length) {
    u64 count = syntax_cache_checkpoints(fx->cache);
    u64 hits = 0;
    for (u64 i = 0; i < count; i += 1U) {
        SyntaxCheckpoint cp = syntax_cache_checkpoint_at(fx->cache, i);
        ByteSlice have = state_table_get(syntax_cache_state_table(fx->cache), cp.state);
        if (slice_eq(have, slice_from_parts(rec, length))) {
            hits += 1U;
        }
    }
    return hits;
}

/**
 * finish lexing and return how many lines were newly lexed.
 *
 * @param fx syntax fixture
 * @return delta in lines lexed
 */
static u64 relex_count(SynFx* fx) {
    u64 before = syntax_cache_lines_lexed(fx->cache);
    syn_finish(fx);
    return syntax_cache_lines_lexed(fx->cache) - before;
}

/**
 * verify the incremental syntax engine matches the reference lexer across all lexers.
 */
static void test_eng_match_ref(void) {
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
    for (u32 k = 2; k < ALL_KIND_COUNT; k += 1U) {
        for (u32 t = 0; t < static_cast(u32, sizeof(texts) / sizeof(texts[0])); t += 1U) {
            SynFx fx = { 0 };
            syn_fx_init(&fx, ALL_KINDS[k], texts[t]);
            syn_check_clean(&fx, 1);
            syn_fx_destroy(&fx);
        }
    }
}

/**
 * verify shell heredoc state propagates across checkpoints and recovers on edits.
 */
static void test_eng_shell_heredoc(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    append_text(text, "cat <<EOF | tr a b\n");
    append_numbered(text, 300, "body line %u $x%u 'q'\n");
    append_text(text, "EOF\n");
    append_numbered(text, 200, "echo after %u %u\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_SHELL, text);
    syn_check_clean(&fx, 7);
    const u8 rec[] = { 3, 0, 'E', 'O', 'F' };
    TEST_ASSERT(checkpoints_with_record(&fx, rec, sizeof(rec)) >= 4);

    syn_apply(&fx, 0, 0, "#");
    u64 relexed = relex_count(&fx);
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

    u64 before = syntax_cache_lines_lexed(fx.cache);
    syn_apply(&fx, line_start_of(&fx, 400), 0, "x");
    syn_finish(&fx);
    TEST_ASSERT(syntax_cache_lines_lexed(fx.cache) - before <= 2U * SYNTAX_CHECKPOINT_LINES);
    syn_check_against_reference(&fx, 13);
    syn_fx_destroy(&fx);
}

/**
 * verify edits to shell heredoc terminators and strip flags update cleanly.
 */
static void test_eng_heredoc_edits(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    append_text(text, "cat <<-'END'\n");
    append_numbered(text, 150, "\tbody %u $x%u\n");
    append_text(text, "\tEND\n");
    append_numbered(text, 150, "echo \"s %u\" %u\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_SHELL, text);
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

/**
 * verify markdown fenced c blocks propagate nested comment state across checkpoints.
 */
static void test_eng_c_fence(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    append_text(text, "# doc\n\n```c\n");
    append_numbered(text, 200, "int v%u = %u; // note\n");
    append_text(text, "```\n\ntail *text*\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_MARKDOWN, text);
    syn_check_clean(&fx, 7);
    const u8 fence_c[] = { 1, 0, '`', 3, LEXER_C };
    TEST_ASSERT(checkpoints_with_record(&fx, fence_c, sizeof(fence_c)) >= 3);

    u64 before = syntax_cache_lines_lexed(fx.cache);
    syn_apply(&fx, line_start_of(&fx, 20), 0, "x");
    syn_finish(&fx);
    TEST_ASSERT(syntax_cache_lines_lexed(fx.cache) - before <= 2U * SYNTAX_CHECKPOINT_LINES);
    syn_check_against_reference(&fx, 5);

    syn_apply(&fx, line_start_of(&fx, 30), 0, "/* open\n");
    u64 relexed = relex_count(&fx);
    TEST_ASSERT(relexed >= 150);
    syn_check_against_reference(&fx, 5);
    const u8 nested_comment[] = { 1, 0, '`', 3, LEXER_C, 1, 0 };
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

/**
 * verify markdown nested shell heredoc fence edits converge cleanly.
 */
static void test_eng_md_nested(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    append_text(text, "```sh\n");
    append_numbered(text, 150, "echo \"line %u\" # %u\n");
    append_text(text, "cat <<EOF\n");
    append_numbered(text, 150, "hd %u $v%u\n");
    append_text(text, "EOF\n```\n");
    append_numbered(text, 100, "para %u *e* %u\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_MARKDOWN, text);
    syn_check_clean(&fx, 7);
    u64 before = syntax_cache_lines_lexed(fx.cache);
    syn_apply(&fx, line_start_of(&fx, 10), 0, "true; ");
    syn_finish(&fx);
    TEST_ASSERT(syntax_cache_lines_lexed(fx.cache) - before <= 2U * SYNTAX_CHECKPOINT_LINES);
    syn_check_against_reference(&fx, 7);

    syn_apply(&fx, line_start_of(&fx, 0), 5, "``");
    syn_check_clean(&fx, 7);
    syn_apply(&fx, line_start_of(&fx, 0), 2, "```sh");
    syn_check_clean(&fx, 7);
    syn_apply(&fx, line_start_of(&fx, 160), 0, "<!-- ");
    syn_check_clean(&fx, 7);
    syn_fx_destroy(&fx);
}

/**
 * verify toml multiline string and array openers at line 0 propagate across checkpoints.
 */
static void test_eng_toml_top(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    append_numbered(text, 400, "key%u = \"value %u\" # c\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_TOML, text);
    syn_check_clean(&fx, 17);
    syn_apply(&fx, 0, 0, "s = \"\"\"\n");
    u64 relexed = relex_count(&fx);
    TEST_ASSERT(relexed >= 400);
    syn_check_against_reference(&fx, 17);
    syn_apply(&fx, 0, 0, "x = [\n");
    syn_check_clean(&fx, 17);
    TEST_ASSERT(syn_history(&fx, false));
    TEST_ASSERT(syn_history(&fx, false));
    syn_check_clean(&fx, 17);
    u64 before = syntax_cache_lines_lexed(fx.cache);
    syn_apply(&fx, line_start_of(&fx, 200) + 2, 0, "z");
    syn_finish(&fx);
    TEST_ASSERT(syntax_cache_lines_lexed(fx.cache) - before <= 2U * SYNTAX_CHECKPOINT_LINES);
    syn_fx_destroy(&fx);
}

/**
 * verify jsonc block comment opener and closer propagate across checkpoints.
 */
static void test_eng_json_top(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    append_numbered(text, 300, "  \"k%u\": [%u, true],\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_JSON, text);
    syn_check_clean(&fx, 13);
    syn_apply(&fx, 0, 0, "/*\n");
    TEST_ASSERT(relex_count(&fx) >= 300);
    syn_check_against_reference(&fx, 13);
    syn_apply(&fx, line_start_of(&fx, 50), 0, "*/\n");
    syn_check_clean(&fx, 13);
    syn_fx_destroy(&fx);
}

/**
 * verify diff hunk count state stays accurate across checkpoints and edits.
 */
static void test_eng_diff_hunks(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    append_text(text, "diff --git a/f b/f\n--- a/f\n+++ b/f\n@@ -1,150 +1,150 @@\n");
    append_numbered(text, 150, " ctx %u %u\n");
    append_text(text, "--- a/g\n+++ b/g\n@@ -1 +1 @@\n-a\n+b\n");
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_DIFF, text);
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

/**
 * verify localized edits converge quickly for every dedicated lexer.
 */
static void test_eng_stateless_edits(void) {
    for (u32 k = 0; k < 6U; k += 1U) {
        ByteBuffer* text = nullptr;
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
        append_numbered(text, 1000, KIND_LINE_FORMATS[k]);
        SynFx fx = { 0 };
        fx_from_heap(&fx, KIND_LINE_KINDS[k], text);
        syn_finish(&fx);
        u64 before = syntax_cache_lines_lexed(fx.cache);
        syn_apply(&fx, line_start_of(&fx, 300) + 1, 0, "zz");
        syn_finish(&fx);
        u64 relexed = syntax_cache_lines_lexed(fx.cache) - before;
        TEST_ASSERT(relexed >= 1);
        TEST_ASSERT(relexed <= 2U * SYNTAX_CHECKPOINT_LINES);
        syn_check_against_reference(&fx, 37);
        syn_fx_destroy(&fx);
    }
}

/**
 * verify repeated identical heredoc states share a small intern table.
 */
static void test_eng_small_states(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    for (u32 i = 0; i < 40U; i += 1U) {
        append_text(text, "cat <<EOF\n");
        append_numbered(text, 20, "line %u %u\n");
        append_text(text, "EOF\n");
    }
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_SHELL, text);
    syn_finish(&fx);
    TEST_ASSERT(state_table_count(syntax_cache_state_table(fx.cache)) <= 4);
    syn_fx_destroy(&fx);
}

/**
 * verify generic python lexer tokens, decorators, prefixes, and strings.
 */
static void test_generic_python(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_PYTHON);
    EXPECT_LINE(&fx, "def foo(x): return x + 1  # hi", "K0-3 F4-7 K12-18 N23-24 C26-30");
    EXPECT_LINE(
        &fx, "x = None if isinstance(y, int) else True", "X4-8 K9-11 F12-22 T26-29 K31-35 X36-40"
    );
    EXPECT_LINE(&fx, "class Foo(Base): MAX_N = 3", "K0-5 T6-9 T10-14 X17-22 N25-26");
    EXPECT_LINE(&fx, "0xFF 1_000 3.14e-2 .5 1j", "N0-4 N5-10 N11-18 N19-21 N22-24");
    EXPECT_LINE(&fx, "a @ b", "");
    EXPECT_LINE(&fx, "@app.route(\"/x\")", "R0-10 S11-15");
    EXPECT_LINE(&fx, "    @dec", "R4-8");
    EXPECT_LINE(&fx, "s = f\"a\\\"b\" + 'c'", "S4-11 S14-17");
    EXPECT_LINE(&fx, "r\"\\d\" b'x' rb\"y\"", "S0-5 S6-10 S11-16");
    EXPECT_LINE(&fx, "x = 'abc", "S4-8");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify generic python triple-quoted and continued string state.
 */
static void test_gen_py_multiline(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_PYTHON);
    EXPECT_LINE(&fx, "x = \"\"\"abc", "S4-10");
    TEST_ASSERT(state_is(&fx, "\x03\"\x00", 3));
    EXPECT_LINE(&fx, "middle def 1", "S0-12");
    TEST_ASSERT(state_is(&fx, "\x03\"\x00", 3));
    EXPECT_LINE(&fx, "", "");
    EXPECT_LINE(&fx, "end\"\"\" + 1", "S0-6 N9-10");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "y = '''a \\''' b", "S4-15");
    TEST_ASSERT(state_is(&fx, "\x03'\x00", 3));
    EXPECT_LINE(&fx, "'''", "S0-3");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "s = 'abc\\", "S4-9");
    TEST_ASSERT(state_is(&fx, "\x02'\x00", 3));
    EXPECT_LINE(&fx, "def'", "S0-4");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify generic rust lexer tokens, macros, attributes, lifetimes, and literals.
 */
static void test_generic_rust(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_RUST);
    EXPECT_LINE(
        &fx, "fn main() { let x: u32 = 0x1F; // c", "K0-2 F3-7 K12-15 T19-22 N25-29 C31-35"
    );
    EXPECT_LINE(&fx, "println!(\"hi {}\", x);", "F0-7 S9-16");
    EXPECT_LINE(&fx, "a != b", "");
    EXPECT_LINE(&fx, "#[derive(Debug, Clone)]", "R0-23");
    EXPECT_LINE(&fx, "#![allow(dead_code)]", "R0-20");
    EXPECT_LINE(&fx, "let c = 'a'; fn f<'a>(x: &'a str) {}", "K0-3 S8-11 K13-15 T29-32");
    EXPECT_LINE(&fx, "let q = '\\''; let n = '\\n';", "K0-3 S8-12 K14-17 S22-26");
    EXPECT_LINE(&fx, "b\"x\" b'y'", "S0-4 S5-9");
    EXPECT_LINE(&fx, "Some(Vec::new())", "X0-4 T5-8 F10-13");
    lexfx_destroy(&fx);
}

/**
 * verify generic rust nested block comments, raw strings, and multiline strings.
 */
static void test_gen_rust_multiline(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_RUST);
    EXPECT_LINE(&fx, "/* a /* b */ c", "C0-14");
    TEST_ASSERT(state_is(&fx, "\x01\x01\x00", 3));
    EXPECT_LINE(&fx, "end */ let", "C0-6 K7-10");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "/* /*", "C0-5");
    TEST_ASSERT(state_is(&fx, "\x01\x02\x00", 3));
    EXPECT_LINE(&fx, "*/ still */ fn", "C0-11 K12-14");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "let s = r#\"a \"b\" c\"#;", "K0-3 S8-20");
    EXPECT_LINE(&fx, "let s = r##\"abc", "K0-3 S8-15");
    TEST_ASSERT(state_is(&fx, "\x06\x02\x00", 3));
    EXPECT_LINE(&fx, "\"# still \"##;", "S0-12");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "let s = \"abc", "K0-3 S8-12");
    TEST_ASSERT(state_is(&fx, "\x02\"\x00", 3));
    EXPECT_LINE(&fx, "def\";", "S0-4");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify generic go lexer keywords, types, builtins, runes, and strings.
 */
static void test_generic_go(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_GO);
    EXPECT_LINE(&fx, "package main // c", "K0-7 C13-17");
    EXPECT_LINE(
        &fx, "func (s *T) Run(n int) error { return nil }",
        "K0-4 F12-15 T18-21 T23-28 K31-37 X38-41"
    );
    EXPECT_LINE(&fx, "n := len(xs) + cap(xs)", "F5-8 F15-18");
    EXPECT_LINE(&fx, "r := '\\x41' + 'b'", "S5-11 S14-17");
    EXPECT_LINE(&fx, "s := \"a\\\"b\"", "S5-11");
    lexfx_destroy(&fx);
}

/**
 * verify generic go raw backtick strings and non-nesting block comments.
 */
static void test_gen_go_multiline(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_GO);
    EXPECT_LINE(&fx, "x := `ab", "S5-8");
    TEST_ASSERT(state_is(&fx, "\x02`\x00", 3));
    EXPECT_LINE(&fx, "cd\\e`;", "S0-5");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "/* a /* b", "C0-9");
    TEST_ASSERT(state_is(&fx, "\x01\x01\x00", 3));
    EXPECT_LINE(&fx, " c */ x := 1", "C0-5 N11-12");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify generic javascript lexer tokens, decorators, template literals, and comments.
 */
static void test_generic_javascript(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_JAVASCRIPT);
    EXPECT_LINE(&fx, "console.log(\"hi\", 42);", "V0-7 F8-11 S12-16 N18-20");
    EXPECT_LINE(
        &fx, "@Component({a: 1}) class Foo extends Bar {}",
        "R0-10 N15-16 K19-24 T25-28 K29-36 T37-40"
    );
    EXPECT_LINE(&fx, "const $a = null", "K0-5 X11-15");
    EXPECT_LINE(&fx, "x = `tpl`; y = 'it\\'s' // c", "S4-9 S15-22 C23-27");
    EXPECT_LINE(&fx, "interface Foo", "T10-13");
    EXPECT_LINE(&fx, "let n: number", "K0-3");
    EXPECT_LINE(&fx, "x = `abc", "S4-8");
    TEST_ASSERT(state_is(&fx, "\x02`\x00", 3));
    EXPECT_LINE(&fx, "${a} `;", "S0-6");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "/* open", "C0-7");
    EXPECT_LINE(&fx, "* mid", "C0-5");
    EXPECT_LINE(&fx, "*/ return", "C0-2 K3-9");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify generic typescript lexer keywords and built-in type names.
 */
static void test_generic_typescript(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_TYPESCRIPT);
    EXPECT_LINE(
        &fx, "interface Foo { x: number; readonly y?: string }", "K0-9 T10-13 T19-25 K27-35 T40-46"
    );
    EXPECT_LINE(&fx, "export type A = unknown // c", "K0-6 K7-11 T12-13 T16-23 C24-28");
    lexfx_destroy(&fx);
}

/**
 * verify generic yaml lexer keys, anchors, aliases, tags, scalars, and comments.
 */
static void test_generic_yaml(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_YAML);
    EXPECT_LINE(&fx, "---", "O0-3");
    EXPECT_LINE(&fx, "name: value # c", "R0-4 O4-5 C12-15");
    EXPECT_LINE(&fx, "- item: true", "O0-1 R2-6 O6-7 X8-12");
    EXPECT_LINE(&fx, "url: http://x.com/#frag", "R0-3 O3-4");
    EXPECT_LINE(&fx, "key: \"a b\"", "R0-3 O3-4 S5-10");
    EXPECT_LINE(&fx, "key: 'it''s'", "R0-3 O3-4 S5-12");
    EXPECT_LINE(&fx, "msg: don't stop", "R0-3 O3-4");
    EXPECT_LINE(&fx, "port: 8080", "R0-4 O4-5 N6-10");
    EXPECT_LINE(&fx, "\"a b\": 1", "R0-5 O5-6 N7-8");
    EXPECT_LINE(&fx, "a: &anc 1", "R0-1 O1-2 V3-7 N8-9");
    EXPECT_LINE(&fx, "b: *anc", "R0-1 O1-2 V3-7");
    EXPECT_LINE(&fx, "c: !!str 5", "R0-1 O1-2 T3-8 N9-10");
    EXPECT_LINE(&fx, "list: [a, \"b\", 3]", "R0-4 O4-5 S10-13 N15-16");
    EXPECT_LINE(&fx, "# hi", "C0-4");
    EXPECT_LINE(&fx, "  # hi", "C2-6");
    EXPECT_LINE(&fx, "no-op: false", "R0-5 O5-6 X7-12");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify generic yaml indented block scalars and multiline quoted strings.
 */
static void test_gen_yaml_blocks(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_YAML);
    EXPECT_LINE(&fx, "desc: |", "R0-4 O4-5 O6-7");
    TEST_ASSERT(state_is(&fx, "\x07\x00\x00", 3));
    EXPECT_LINE(&fx, "  hello: world", "S2-14");
    EXPECT_LINE(&fx, "", "");
    EXPECT_LINE(&fx, "    more # not a comment", "S4-24");
    TEST_ASSERT(state_is(&fx, "\x07\x00\x00", 3));
    EXPECT_LINE(&fx, "other: 1", "R0-5 O5-6 N7-8");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "- k: >-", "O0-1 R2-3 O3-4 O5-7");
    TEST_ASSERT(state_is(&fx, "\x07\x02\x00", 3));
    EXPECT_LINE(&fx, "    text", "S4-8");
    EXPECT_LINE(&fx, "  next: 2", "R2-6 O6-7 N8-9");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "- |", "O0-1 O2-3");
    EXPECT_LINE(&fx, "  text", "S2-6");
    EXPECT_LINE(&fx, "- b", "O0-1");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "q: \"open", "R0-1 O1-2 S3-8");
    TEST_ASSERT(state_is(&fx, "\x02\"\x00", 3));
    EXPECT_LINE(&fx, "close\" # c", "S0-6 C7-10");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify generic lua lexer keywords, calls, numbers, strings, and comments.
 */
static void test_generic_lua(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_LUA);
    EXPECT_LINE(
        &fx, "local function f(a) return a end -- c", "K0-5 K6-14 F15-16 K20-26 K29-32 C33-37"
    );
    EXPECT_LINE(&fx, "print(\"a\\\"b\", 0x10, nil)", "F0-5 S6-12 N14-18 X20-23");
    EXPECT_LINE(&fx, "a[1] = t[i]", "N2-3");
    EXPECT_LINE(&fx, "--[ not long", "C0-12");
    lexfx_destroy(&fx);
}

/**
 * verify generic lua long bracket comments and multiline strings.
 */
static void test_gen_lua_brackets(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_LUA);
    EXPECT_LINE(&fx, "--[[ a", "C0-6");
    TEST_ASSERT(state_is(&fx, "\x04\x00\x00", 3));
    EXPECT_LINE(&fx, "b ]] x = 1", "C0-4 N9-10");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "--[==[ x", "C0-8");
    TEST_ASSERT(state_is(&fx, "\x04\x02\x00", 3));
    EXPECT_LINE(&fx, "]] still", "C0-8");
    TEST_ASSERT(state_is(&fx, "\x04\x02\x00", 3));
    EXPECT_LINE(&fx, "]==] done", "C0-4");
    TEST_ASSERT(state_is_default(&fx));
    EXPECT_LINE(&fx, "local s = [[a", "K0-5 S10-13");
    TEST_ASSERT(state_is(&fx, "\x05\x00\x00", 3));
    EXPECT_LINE(&fx, "b]] .. \"x\"", "S0-3 S7-10");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify generic makefile lexer assignments, targets, recipes, and directives.
 */
static void test_generic_makefile(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_MAKEFILE);
    EXPECT_LINE(&fx, "CC := gcc", "V0-2 O3-5");
    EXPECT_LINE(&fx, "CFLAGS += -O2 -Wall", "V0-6 O7-9");
    EXPECT_LINE(&fx, "A = $(B) x", "V0-1 O2-3 V4-8");
    EXPECT_LINE(&fx, "all: build test # c", "F0-3 O3-4 C16-19");
    EXPECT_LINE(&fx, "$(OBJ): %.o: %.c", "V0-6 O6-7");
    EXPECT_LINE(&fx, ".PHONY: all clean", "F0-6 O6-7");
    EXPECT_LINE(&fx, "\t$(CC) -o $@ $<", "V1-6 V10-12 V13-15");
    EXPECT_LINE(&fx, "\t# x", "C1-4");
    EXPECT_LINE(&fx, "\tinclude x", "");
    EXPECT_LINE(&fx, "ifeq ($(X),y)", "K0-4 V6-10");
    EXPECT_LINE(&fx, "include foo.mk", "K0-7");
    EXPECT_LINE(&fx, "-include foo.mk", "K1-8");
    EXPECT_LINE(&fx, "define VAR", "K0-6");
    EXPECT_LINE(&fx, "# comment", "C0-9");
    EXPECT_LINE(&fx, "echo hi", "");
    EXPECT_LINE(&fx, "x = 1 # include", "V0-1 O2-3 C6-15");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify generic sql lexer keywords, types, comments, and multiline strings.
 */
static void test_generic_sql(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_SQL);
    EXPECT_LINE(
        &fx, "SELECT name, COUNT(*) FROM t WHERE id = 10 -- c",
        "K0-6 F13-18 K22-26 K29-34 N40-42 C43-47"
    );
    EXPECT_LINE(&fx, "select 'a''b' from x", "K0-6 S7-13 K14-18");
    EXPECT_LINE(&fx, "Select NULL, varchar", "K0-6 X7-11 T13-20");
    EXPECT_LINE(&fx, "/* c */ select \"my col\"", "C0-7 K8-14 S15-23");
    EXPECT_LINE(&fx, "insert into t values ('abc", "K0-6 K7-11 K14-20 S22-26");
    TEST_ASSERT(state_is(&fx, "\x02'\x00", 3));
    EXPECT_LINE(&fx, "tail', 1)", "S0-5 N7-8");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify markdown code fences dispatch to generic lexers such as python.
 */
static void test_gen_md_fences(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_MARKDOWN);
    EXPECT_LINE(&fx, "```python", "O0-3 X3-9");
    EXPECT_LINE(&fx, "def f(): pass", "K0-3 F4-5 K9-13");
    EXPECT_LINE(&fx, "x = \"\"\"doc", "S4-10");
    EXPECT_LINE(&fx, "still doc", "S0-9");
    EXPECT_LINE(&fx, "\"\"\"", "S0-3");
    EXPECT_LINE(&fx, "```", "O0-3");
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify a foreign or malformed 3-byte state record decodes to default state.
 *
 * @param kind lexer kind to invoke
 * @param rec 3-byte foreign or invalid state record
 * @param text sample line to lex
 * @param want expected formatted spans
 */
static void expect_foreign_record(
    LexerKind kind,
    const u8* rec,
    const char* text,
    const char* want
) {
    LexFx fx = { 0 };
    lexfx_init(&fx, kind);
    TEST_ASSERT(state_table_intern(fx.table, slice_from_parts(rec, 3), &fx.state) == STATUS_OK);
    EXPECT_LINE(&fx, text, want);
    TEST_ASSERT(state_is_default(&fx));
    lexfx_destroy(&fx);
}

/**
 * verify generic lexers treat foreign or malformed state records as plain state.
 */
static void test_gen_foreign_states(void) {
    const u8 triple[3] = { 3, '"', 0 };
    const u8 quote_x[3] = { 2, 'x', 0 };
    const u8 block_zero[3] = { 1, 0, 0 };
    const u8 block_deep[3] = { 1, 2, 0 };
    const u8 long_comment[3] = { 4, 0, 0 };
    const u8 raw[3] = { 6, 1, 0 };
    const u8 scalar[3] = { 7, 0, 0 };
    const u8 beyond[3] = { 8, 0, 0 };
    const u8 level_big[3] = { 5, 251, 0 };
    const u8 spare_set[3] = { 1, 1, 7 };
    expect_foreign_record(LEXER_RUST, triple, "fn x() {}", "K0-2 F3-4");
    expect_foreign_record(LEXER_RUST, quote_x, "fn x() {}", "K0-2 F3-4");
    expect_foreign_record(LEXER_RUST, block_zero, "fn x() {}", "K0-2 F3-4");
    expect_foreign_record(LEXER_RUST, long_comment, "fn x() {}", "K0-2 F3-4");
    expect_foreign_record(LEXER_RUST, scalar, "fn x() {}", "K0-2 F3-4");
    expect_foreign_record(LEXER_RUST, beyond, "fn x() {}", "K0-2 F3-4");
    expect_foreign_record(LEXER_RUST, level_big, "fn x() {}", "K0-2 F3-4");
    expect_foreign_record(LEXER_RUST, spare_set, "fn x() {}", "K0-2 F3-4");
    expect_foreign_record(LEXER_GO, block_deep, "var x = 1", "K0-3 N8-9");
    expect_foreign_record(LEXER_GO, raw, "var x = 1", "K0-3 N8-9");
    expect_foreign_record(LEXER_MAKEFILE, block_zero, "A = 1", "V0-1 O2-3");
    expect_foreign_record(LEXER_SQL, scalar, "select 1", "K0-6 N7-8");
    expect_foreign_record(LEXER_JAVASCRIPT, raw, "let x = 1", "K0-3 N8-9");
    expect_foreign_record(LEXER_PYTHON, long_comment, "pass", "K0-4");
    expect_foreign_record(LEXER_YAML, triple, "a: 1", "R0-1 O1-2 N3-4");
}

/**
 * verify generic lexer detection, dedicated precedence, and name lookup.
 */
static void test_gen_precedence(void) {
    ByteSlice none = slice_empty();
    expect_detect("a.py", "", LEXER_PYTHON);
    expect_detect("a.pyi", "", LEXER_PYTHON);
    expect_detect("SConstruct", "", LEXER_PYTHON);
    expect_detect("a.rs", "", LEXER_RUST);
    expect_detect("a.go", "", LEXER_GO);
    expect_detect("a.js", "", LEXER_JAVASCRIPT);
    expect_detect("a.mjs", "", LEXER_JAVASCRIPT);
    expect_detect("a.jsx", "", LEXER_JAVASCRIPT);
    expect_detect("a.ts", "", LEXER_TYPESCRIPT);
    expect_detect("a.tsx", "", LEXER_TYPESCRIPT);
    expect_detect("a.yaml", "", LEXER_YAML);
    expect_detect("/x/a.yml", "", LEXER_YAML);
    expect_detect("a.lua", "", LEXER_LUA);
    expect_detect("Makefile", "", LEXER_MAKEFILE);
    expect_detect("/p/GNUmakefile", "", LEXER_MAKEFILE);
    expect_detect("makefile", "", LEXER_MAKEFILE);
    expect_detect("rules.mk", "", LEXER_MAKEFILE);
    expect_detect("a.sql", "", LEXER_SQL);
    expect_detect("run", "#!/usr/bin/python3.12", LEXER_PYTHON);
    expect_detect("run", "#!/usr/bin/env python3", LEXER_PYTHON);
    expect_detect("run", "#!/usr/bin/env -S node --flag", LEXER_JAVASCRIPT);
    expect_detect("run", "#!/usr/bin/env deno", LEXER_JAVASCRIPT);
    expect_detect("run", "#!/usr/bin/env tsx", LEXER_TYPESCRIPT);
    expect_detect("run", "#!/usr/bin/lua5.4", LEXER_LUA);
    expect_detect("run", "#!/usr/bin/env luajit", LEXER_LUA);
    expect_detect("run", "#!/usr/bin/pythonista", LEXER_PLAIN);
    expect_detect("run", "#!/usr/bin/nodemon", LEXER_PLAIN);
    expect_detect("a.txt", "#!/usr/bin/env python3", LEXER_PYTHON);
    TEST_ASSERT(lexer_detect(slice_from_cstr("noext"), none) == LEXER_PLAIN);

    expect_detect("a.c", "#!/usr/bin/env python3", LEXER_C);
    expect_detect("a.sh", "#!/usr/bin/env python3", LEXER_SHELL);
    expect_detect("a.json", "#!/usr/bin/env node", LEXER_JSON);
    expect_detect("a.toml", "#!/usr/bin/env python3", LEXER_TOML);
    expect_detect("a.md", "#!/usr/bin/env python3", LEXER_MARKDOWN);
    expect_detect("run", "#!/bin/bash", LEXER_SHELL);
    expect_detect("a.py", "#!/bin/sh", LEXER_PYTHON);

    LexerKind kind = LEXER_PLAIN;
    TEST_ASSERT(lexer_from_name(slice_from_cstr("python"), &kind) && kind == LEXER_PYTHON);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("py"), &kind) && kind == LEXER_PYTHON);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("rust"), &kind) && kind == LEXER_RUST);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("rs"), &kind) && kind == LEXER_RUST);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("go"), &kind) && kind == LEXER_GO);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("javascript"), &kind) && kind == LEXER_JAVASCRIPT);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("js"), &kind) && kind == LEXER_JAVASCRIPT);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("typescript"), &kind) && kind == LEXER_TYPESCRIPT);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("ts"), &kind) && kind == LEXER_TYPESCRIPT);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("yaml"), &kind) && kind == LEXER_YAML);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("yml"), &kind) && kind == LEXER_YAML);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("lua"), &kind) && kind == LEXER_LUA);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("makefile"), &kind) && kind == LEXER_MAKEFILE);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("make"), &kind) && kind == LEXER_MAKEFILE);
    TEST_ASSERT(lexer_from_name(slice_from_cstr("sql"), &kind) && kind == LEXER_SQL);
}

/**
 * verify opened python and makefile buffers select their generic lexers.
 */
static void test_gen_open_files(void) {
    char py_path[64];
    char make_path[64];
    i32 pid = static_cast(i32, getpid());
    static_cast(void, snprintf(py_path, sizeof(py_path), "/tmp/novus-lexers-%d-gen.py", pid));
    static_cast(void, snprintf(make_path, sizeof(make_path), "/tmp/novus-lexers-%d-gen.mk", pid));
    write_file(py_path, "x = 1\n");
    write_file(make_path, "all:\n");
    Fx fx = { 0 };
    fx_init(&fx, "");
    BufferId py_id = BUFFER_NULL;
    BufferId make_id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(py_path), &py_id) == STATUS_OK);
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(make_path), &make_id) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, py_id)->syntax) == LEXER_PYTHON);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, make_id)->syntax) == LEXER_MAKEFILE);
    TEST_ASSERT(!grammar_parse_is_active(ws_buffer(fx.ws, py_id)->gparse));
    fx_destroy(&fx);
    static_cast(void, remove(py_path));
    static_cast(void, remove(make_path));
}

static const char* const GENERIC_LINE_FORMATS[] = {
    "def f%u(): return %u  # c\n",
    "let v%u = %u; /* c */\n",
    "x%u := %u // c\n",
    "const v%u = %u; // c\n",
    "const v%u: number = %u; // c\n",
    "k%u: %u # c\n",
    "local v%u = %u -- c\n",
    "T%u: d%u # c\n",
    "select %u, %u -- c\n",
};

static const LexerKind GENERIC_LINE_KINDS[] = {
    LEXER_PYTHON, LEXER_RUST, LEXER_GO,       LEXER_JAVASCRIPT, LEXER_TYPESCRIPT,
    LEXER_YAML,   LEXER_LUA,  LEXER_MAKEFILE, LEXER_SQL,
};

/**
 * verify localized edits converge quickly for every generic lexer.
 */
static void test_eng_gen_edits(void) {
    for (u32 k = 0; k < 9U; k += 1U) {
        ByteBuffer* text = nullptr;
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
        append_numbered(text, 1000, GENERIC_LINE_FORMATS[k]);
        SynFx fx = { 0 };
        fx_from_heap(&fx, GENERIC_LINE_KINDS[k], text);
        syn_finish(&fx);
        u64 before = syntax_cache_lines_lexed(fx.cache);
        syn_apply(&fx, line_start_of(&fx, 300) + 1, 0, "zz");
        syn_finish(&fx);
        u64 relexed = syntax_cache_lines_lexed(fx.cache) - before;
        TEST_ASSERT(relexed >= 1);
        TEST_ASSERT(relexed <= 2U * SYNTAX_CHECKPOINT_LINES);
        syn_check_against_reference(&fx, 37);
        syn_fx_destroy(&fx);
    }
}

/**
 * verify generic python and rust multiline states remain small and consistent.
 */
static void test_eng_gen_multiline(void) {
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    for (u32 i = 0; i < 30U; i += 1U) {
        append_text(text, "x = \"\"\"\n");
        append_numbered(text, 40, "line %u %u\n");
        append_text(text, "\"\"\"\n");
    }
    SynFx fx = { 0 };
    fx_from_heap(&fx, LEXER_PYTHON, text);
    syn_finish(&fx);
    TEST_ASSERT(state_table_count(syntax_cache_state_table(fx.cache)) <= 4);
    syn_apply(&fx, line_start_of(&fx, 100), 0, "\"\"\"\n");
    syn_finish(&fx);
    syn_check_against_reference(&fx, 29);
    syn_fx_destroy(&fx);

    ByteBuffer* nested = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &nested) == STATUS_OK);
    for (u32 i = 0; i < 20U; i += 1U) {
        append_text(nested, "/* a /* b\n");
        append_numbered(nested, 50, "inner %u %u\n");
        append_text(nested, "*/ */\n");
    }
    SynFx rust = { 0 };
    fx_from_heap(&rust, LEXER_RUST, nested);
    syn_finish(&rust);
    TEST_ASSERT(state_table_count(syntax_cache_state_table(rust.cache)) <= 4);
    syn_apply(&rust, line_start_of(&rust, 70), 0, "*/\n");
    syn_finish(&rust);
    syn_check_against_reference(&rust, 31);
    syn_fx_destroy(&rust);
}

/**
 * format detection names as the language table displays them.
 */
static void doc_language_names(char* output, usize capacity, LanguageNames names) {
    output[0] = '\0';
    if (names.count == 0U) {
        test_fmt(output, capacity, "none");
        return;
    }
    usize used = 0;
    for (u32 index = 0; index < names.count; index += 1U) {
        const char* separator = "";
        if (index > 0U) {
            separator = ", ";
        }
        int count =
            snprintf(output + used, capacity - used, "%s`%s`", separator, names.values[index]);
        TEST_ASSERT(count > 0);
        TEST_ASSERT(static_cast(usize, count) < capacity - used);
        used += static_cast(usize, count);
    }
}

/**
 * format line and block comment forms as the language table displays them.
 */
static void doc_language_comment(char* output, usize capacity, const BuiltinLanguage* language) {
    if (language->line_comment != nullptr && language->block_open != nullptr) {
        if (slice_eq(slice_from_cstr(language->name), SLICE_LIT("scheme"))) {
            test_fmt(output, capacity, "`%s`; block #&#124; ... &#124;#", language->line_comment);
        } else {
            test_fmt(
                output, capacity, "`%s`; block `%s ... %s`", language->line_comment,
                language->block_open, language->block_close
            );
        }
    } else if (language->line_comment != nullptr) {
        test_fmt(output, capacity, "`%s`", language->line_comment);
    } else if (language->block_open != nullptr) {
        test_fmt(
            output, capacity, "block `%s ... %s`", language->block_open, language->block_close
        );
    } else {
        test_fmt(output, capacity, "none");
    }
}

/**
 * format a lexer category as the language table displays it.
 */
static void doc_language_lexer(char* output, usize capacity, LexerKind kind) {
    switch (kind) {
    case LEXER_PLAIN:
        test_fmt(output, capacity, "plain");
        break;
    case LEXER_C:
        test_fmt(output, capacity, "C");
        break;
    case LEXER_SHELL:
    case LEXER_MARKDOWN:
    case LEXER_DIFF:
    case LEXER_JSON:
    case LEXER_TOML:
        test_fmt(output, capacity, "dedicated");
        break;
    case LEXER_PYTHON:
    case LEXER_RUST:
    case LEXER_GO:
    case LEXER_JAVASCRIPT:
    case LEXER_TYPESCRIPT:
    case LEXER_YAML:
    case LEXER_LUA:
    case LEXER_MAKEFILE:
    case LEXER_SQL:
    case LEXER_ODIN:
    case LEXER_CMAKE:
    case LEXER_GLEAM:
    case LEXER_JULIA:
    case LEXER_PASCAL:
    case LEXER_AGDA:
    case LEXER_ADA:
    case LEXER_FORTRAN:
    case LEXER_SCHEME:
    case LEXER_ZIG:
        test_fmt(output, capacity, "generic");
        break;
    }
}

/**
 * verifies detection, editing, and grammar values appear in the language guide.
 */
static void check_language_doc(const BuiltinLanguage* language, const char* document) {
    char doc_row[96];
    int row_size = snprintf(doc_row, sizeof(doc_row), "| `%s` |", language->name);
    TEST_ASSERT(row_size > 0);
    TEST_ASSERT(static_cast(u64, row_size) < sizeof(doc_row));
    TEST_ASSERT(strstr(document, doc_row) != nullptr);
    char extensions[512];
    char filenames[512];
    char interpreters[512];
    char comment[128];
    char indent_text[48];
    char lexer[24];
    char grammar[48];
    doc_language_names(extensions, sizeof(extensions), language->extensions);
    doc_language_names(filenames, sizeof(filenames), language->filenames);
    doc_language_names(interpreters, sizeof(interpreters), language->interpreters);
    doc_language_comment(comment, sizeof(comment), language);
    if (language->indent_unit[0] == '\t') {
        test_fmt(indent_text, sizeof(indent_text), "tabs, width %u", language->tab_width);
    } else {
        test_fmt(
            indent_text, sizeof(indent_text), "%u spaces, tab width %u",
            static_cast(u32, strlen(language->indent_unit)), language->tab_width
        );
    }
    doc_language_lexer(lexer, sizeof(lexer), language->lexer);
    if (language->grammar == nullptr) {
        test_fmt(grammar, sizeof(grammar), "none");
    } else {
        test_fmt(grammar, sizeof(grammar), "`%s`", language->grammar);
    }
    char expected_row[1800];
    int expected_size = snprintf(
        expected_row, sizeof(expected_row), "| `%s` | %s | %s | %s | %s | %s | %s | %s |",
        language->name, extensions, filenames, interpreters, comment, indent_text, lexer, grammar
    );
    TEST_ASSERT(expected_size > 0);
    TEST_ASSERT(static_cast(u64, expected_size) < sizeof(expected_row));
    TEST_ASSERT(strstr(document, expected_row) != nullptr);
}

/** verifies additional exact-name and versioned interpreter rules. */
static void test_extra_detection(void) {
    const BuiltinLanguage* ruby_file =
        language_defaults_detect(SLICE_LIT("Gemfile"), SLICE_LIT("#!/usr/bin/env perl"));
    TEST_ASSERT(
        ruby_file != nullptr && slice_eq(slice_from_cstr(ruby_file->name), SLICE_LIT("ruby"))
    );
    ruby_file = language_defaults_detect(SLICE_LIT("Rakefile"), slice_empty());
    TEST_ASSERT(
        ruby_file != nullptr && slice_eq(slice_from_cstr(ruby_file->name), SLICE_LIT("ruby"))
    );
    const BuiltinLanguage* perl =
        language_defaults_detect(SLICE_LIT("script"), SLICE_LIT("#!/usr/bin/env perl"));
    TEST_ASSERT(perl != nullptr && slice_eq(slice_from_cstr(perl->name), SLICE_LIT("perl")));
    perl = language_defaults_detect(SLICE_LIT("script"), SLICE_LIT("#!/usr/bin/env perl5.38"));
    TEST_ASSERT(perl != nullptr && slice_eq(slice_from_cstr(perl->name), SLICE_LIT("perl")));
}

/** checks each table row has metadata and appears once in the language guide. */
static void test_language_default_rows(void) {
    TEST_ASSERT(language_defaults_count() >= 40U);
    test_extra_detection();
    FILE* docs = fopen(TEST_SOURCE_DIR "/docs/languages.md", "rb");
    TEST_ASSERT(docs != nullptr);
    char document[32768] = { 0 };
    usize doc_size = fread(document, 1U, sizeof(document) - 1U, docs);
    TEST_ASSERT(fclose(docs) == 0);
    TEST_ASSERT(doc_size > 0U);
    u32 documented = 0;
    for (u32 index = 0; index < language_defaults_count(); index += 1U) {
        const BuiltinLanguage* language = language_defaults_at(index);
        TEST_ASSERT(language != nullptr);
        TEST_ASSERT(language_defaults_find(slice_from_cstr(language->name)) == language);
        TEST_ASSERT(language->tab_width > 0U);
        TEST_ASSERT(language->indent_unit != nullptr);
        ByteSlice comment = language_comment(slice_from_cstr(language->name));
        ByteSlice expected_comment = slice_empty();
        if (language->line_comment != nullptr) {
            expected_comment = slice_from_cstr(language->line_comment);
        }
        TEST_ASSERT(slice_eq(comment, expected_comment));
        TEST_ASSERT(slice_eq(
            language_indent(slice_from_cstr(language->name)), slice_from_cstr(language->indent_unit)
        ));
        check_language_doc(language, document);
        documented += 1U;
        if (language->extensions.count > 0U) {
            char path[96];
            int count = snprintf(path, sizeof(path), "defaults.%s", language->extensions.values[0]);
            TEST_ASSERT(count > 0);
            TEST_ASSERT(static_cast(u64, count) < sizeof(path));
            TEST_ASSERT(language_defaults_detect(slice_from_cstr(path), slice_empty()) == language);
        }
        for (u32 file_index = 0; file_index < language->filenames.count; file_index += 1U) {
            ByteSlice path = slice_from_cstr(language->filenames.values[file_index]);
            TEST_ASSERT(
                language_defaults_detect(path, SLICE_LIT("#!/usr/bin/env python3.12")) == language
            );
        }
    }
    char* table_start = strstr(document, "## Built-in languages");
    char* table_end = strstr(document, "## Schema");
    TEST_ASSERT(table_start != nullptr && table_end != nullptr);
    u32 actual_rows = 0;
    char* line = strtok(table_start, "\n");
    while (line != nullptr && line < table_end) {
        if (strncmp(line, "| `", 3U) == 0) {
            actual_rows += 1U;
        }
        line = strtok(nullptr, "\n");
    }
    TEST_ASSERT(documented == language_defaults_count());
    TEST_ASSERT(actual_rows == documented);
}

/**
 * checks table metadata and basename, extension, and shebang detection.
 */
static void test_language_defaults_table(void) {
    test_language_default_rows();
    TEST_ASSERT(lexer_detect(SLICE_LIT("unit.cpp"), slice_empty()) == LEXER_C);
    TEST_ASSERT(lexer_detect(SLICE_LIT("unit.jsx"), slice_empty()) == LEXER_JAVASCRIPT);
    TEST_ASSERT(lexer_detect(SLICE_LIT("unit.tsx"), slice_empty()) == LEXER_TYPESCRIPT);
    TEST_ASSERT(
        lexer_detect(SLICE_LIT("unit.py"), SLICE_LIT("#!/usr/bin/env node")) == LEXER_PYTHON
    );
    TEST_ASSERT(
        lexer_detect(SLICE_LIT("unit.unknown"), SLICE_LIT("#!/usr/bin/env python3.12"))
        == LEXER_PYTHON
    );
    TEST_ASSERT(
        lexer_detect(SLICE_LIT("unit.unknown"), SLICE_LIT("#!/usr/bin/env tsx")) == LEXER_TYPESCRIPT
    );
}

/** checks representative tokens and apostrophe forms for the added generic lexers. */
static void test_added_generic_languages(void) {
    struct Sample {
        LexerKind kind;
        const char* text;
        const char* spans;
    };
    static const struct Sample samples[] = {
        { LEXER_ZIG, "const n = 42; // ok", "K0-5 N10-12 C14-19" },
        { LEXER_ODIN, "proc main() {}", "K0-4 F5-9" },
        { LEXER_CMAKE, "PROJECT(demo)", "K0-7" },
        { LEXER_GLEAM, "pub fn main() { 7 }", "K0-3 K4-6 F7-11 N16-17" },
        { LEXER_JULIA, "function f() = 12 # ok", "K0-8 F9-10 N15-17 C18-22" },
        { LEXER_PASCAL, "BEGIN writeln('x'); END", "K0-5 F6-13 S14-17 K20-23" },
        { LEXER_AGDA, "module M where -- ok", "K0-6 K9-14 C15-20" },
        { LEXER_ADA, "PROCEDURE Main IS X : INTEGER := 3; -- ok", "K0-9 K15-17 N33-34 C36-41" },
        { LEXER_FORTRAN, "PROGRAM demo\n! ok", "K0-7 C13-17" },
        { LEXER_SCHEME, "(define x 9) ; ok", "K1-7 N10-11 C13-17" },
    };
    for (u32 index = 0; index < sizeof(samples) / sizeof(samples[0]); index += 1U) {
        LexFx fx = { 0 };
        lexfx_init(&fx, samples[index].kind);
        EXPECT_LINE(&fx, samples[index].text, samples[index].spans);
        lexfx_destroy(&fx);
    }
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_ADA);
    EXPECT_LINE(&fx, "X'First", "");
    lexfx_destroy(&fx);
    lexfx_init(&fx, LEXER_JULIA);
    EXPECT_LINE(&fx, "A'", "");
    lexfx_destroy(&fx);
    lexfx_init(&fx, LEXER_SCHEME);
    EXPECT_LINE(&fx, "'x", "");
    lexfx_destroy(&fx);
    lexfx_init(&fx, LEXER_ZIG);
    EXPECT_LINE(&fx, "\\\\ multiline text", "S0-17");
    EXPECT_LINE(&fx, "  \\\\ multiline text", "S2-19");
    EXPECT_LINE(&fx, "const s = \\\\hello", "K0-5 S10-17");
    EXPECT_LINE(&fx, "/// docs", "C0-8");
    EXPECT_LINE(&fx, "@import(\"std\")", "R0-7 S8-13");
    EXPECT_LINE(&fx, "@\"quoted name\"", "");
    EXPECT_LINE(&fx, "'x'", "S0-3");
    EXPECT_LINE(&fx, "bitpack const", "K0-7 K8-13");
    lexfx_destroy(&fx);
    lexfx_init(&fx, LEXER_JULIA);
    EXPECT_LINE(&fx, "#= outer #= inner =# tail =#", "C0-28");
    EXPECT_LINE(&fx, "#= outer", "C0-8");
    EXPECT_LINE(&fx, "function hidden()", "C0-17");
    EXPECT_LINE(&fx, "=# function visible()", "C0-2 K3-11 F12-19");
    lexfx_destroy(&fx);
    lexfx_init(&fx, LEXER_CMAKE);
    EXPECT_LINE(&fx, "#[=[ outer", "C0-10");
    EXPECT_LINE(&fx, "PROJECT(hidden)", "C0-15");
    EXPECT_LINE(&fx, "]=] PROJECT(visible)", "C0-3 K4-11");
    lexfx_destroy(&fx);
    lexfx_init(&fx, LEXER_FORTRAN);
    EXPECT_LINE(&fx, "PRINT *, 'Hello!'", "K0-5 S9-17");
    lexfx_destroy(&fx);
    const BuiltinLanguage* scheme =
        language_defaults_detect(SLICE_LIT("run"), SLICE_LIT("#!/usr/bin/env chibi-scheme"));
    TEST_ASSERT(scheme != nullptr && slice_eq(slice_from_cstr(scheme->name), SLICE_LIT("scheme")));
}

/** checks Agda operators and Pascal alternate block comments. */
static void test_added_comment_edges(void) {
    LexFx fx = { 0 };
    lexfx_init(&fx, LEXER_AGDA);
    EXPECT_LINE(&fx, "{- outer {- inner -} tail -}", "C0-28");
    EXPECT_LINE(&fx, "-->", "");
    EXPECT_LINE(&fx, "--+", "");
    EXPECT_LINE(&fx, "------", "C0-6");
    EXPECT_LINE(&fx, "---- note", "C0-9");
    EXPECT_LINE(&fx, "--(note)", "C0-8");
    EXPECT_LINE(&fx, "--⊕ x", "");
    lexfx_destroy(&fx);
    lexfx_init(&fx, LEXER_PASCAL);
    EXPECT_LINE(&fx, "(* BEGIN *)", "C0-11");
    EXPECT_LINE(&fx, "(*) BEGIN", "C0-9");
    EXPECT_LINE(&fx, "", "");
    EXPECT_LINE(&fx, "BEGIN", "C0-5");
    EXPECT_LINE(&fx, "*) BEGIN", "C0-2 K3-8");
    lexfx_destroy(&fx);
}

static const TestCase CASES[] = {
    { "shell_words_and_comments", test_shell_words },
    { "shell_quotes", test_shell_quotes },
    { "shell_variables_assignments_functions", test_shell_vars_funcs },
    { "shell_numbers_and_redirections", test_shell_nums_redirs },
    { "shell_heredoc_bare_and_carried_state", test_shell_heredoc_state },
    { "shell_heredoc_quoting_forms", test_shell_heredoc_quote },
    { "shell_heredoc_limits", test_shell_heredoc_limits },
    { "shell_shebang_interpreters", test_shell_shebang },
    { "markdown_blocks", test_markdown_blocks },
    { "markdown_inline", test_markdown_inline },
    { "markdown_html_comment_spans_lines", test_md_html_comment },
    { "markdown_fences_and_embedded_state", test_md_fences_state },
    { "markdown_nested_state_is_bounded", test_md_nested_bound },
    { "diff_line_classes", test_diff_line_classes },
    { "diff_hunk_counts_decide_file_headers", test_diff_hunk_counts },
    { "json_tokens", test_json_tokens },
    { "toml_keys_tables_and_values", test_toml_keys_values },
    { "toml_multiline_strings_and_arrays", test_toml_multiline },
    { "all_lexers_never_split_multibyte_or_misorder", test_all_utf8_order },
    { "all_lexers_survive_binary_and_invalid_bytes", test_all_binary_bytes },
    { "all_lexers_handle_long_lines_and_span_caps", test_long_span_caps },
    { "garbled_state_records_decode_to_default", test_garbled_states },
    { "detection_by_extension_name_and_shebang", test_detect_ext_shebang },
    { "open_and_set_syntax_use_the_shebang", test_open_shebang_syntax },
    { "engine_all_lexers_match_reference", test_eng_match_ref },
    { "engine_shell_heredoc_across_checkpoints", test_eng_shell_heredoc },
    { "engine_shell_heredoc_terminator_edits", test_eng_heredoc_edits },
    { "engine_markdown_fence_with_embedded_c_across_checkpoints", test_eng_c_fence },
    { "engine_markdown_nested_fence_state_converges", test_eng_md_nested },
    { "engine_toml_multiline_string_at_top", test_eng_toml_top },
    { "engine_json_block_comment_at_top", test_eng_json_top },
    { "engine_diff_hunk_counts_across_checkpoints", test_eng_diff_hunks },
    { "engine_stateless_edits_converge_for_every_lexer", test_eng_stateless_edits },
    { "engine_state_table_stays_small_for_repeated_states", test_eng_small_states },
    { "generic_python", test_generic_python },
    { "generic_python_multiline_state", test_gen_py_multiline },
    { "generic_rust", test_generic_rust },
    { "generic_rust_multiline_state", test_gen_rust_multiline },
    { "generic_go", test_generic_go },
    { "generic_go_multiline_state", test_gen_go_multiline },
    { "generic_javascript", test_generic_javascript },
    { "generic_typescript", test_generic_typescript },
    { "generic_yaml", test_generic_yaml },
    { "generic_yaml_block_scalars_and_strings", test_gen_yaml_blocks },
    { "generic_lua", test_generic_lua },
    { "generic_lua_long_brackets", test_gen_lua_brackets },
    { "generic_makefile", test_generic_makefile },
    { "generic_sql", test_generic_sql },
    { "generic_markdown_fence_uses_generic_lexers", test_gen_md_fences },
    { "generic_foreign_state_records_decode_to_plain", test_gen_foreign_states },
    { "generic_precedence_and_detection", test_gen_precedence },
    { "generic_opened_files_pick_the_generic_lexer", test_gen_open_files },
    { "engine_generic_edits_converge", test_eng_gen_edits },
    { "engine_generic_multiline_state_across_checkpoints", test_eng_gen_multiline },
    { "language_defaults_table", test_language_defaults_table },
    { "added_generic_languages", test_added_generic_languages },
    { "added_comment_edges", test_added_comment_edges },
};

/**
 * run all lexer and incremental engine unit tests.
 *
 * @return zero when all test cases succeed
 */
int main(void) {
    test_run_all(CASES, static_cast(u32, sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
