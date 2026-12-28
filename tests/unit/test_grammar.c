/*
 * author: Walter Linhares
 * created: 2026-11-23
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "buffer_test_internal.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/ex.h"
#include "editor/relex.h"
#include "workspace_internal.h"
#include "grammar/grammar.h"
#include "grammar/highlight.h"
#include "grammar/parse.h"
#include "grammar_internal.h"
#include "contract_test_util.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "editor_test_util.h"
#include "grammar_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef void (*GrammarTestFn)(const GrammarArgs*);

typedef struct {
    const char* name;
    GrammarTestFn fn;
} GrammarCase;

static ExecStatus run_line(Fx* fx, const char* line) {
    arena_reset(fx->frame);
    return ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line));
}

static ExecStatus run_linef(Fx* fx, const char* fmt, const char* a, const char* b) {
    char line[512];
    int32_t n = snprintf(line, sizeof(line), fmt, a, b);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(line));
    return run_line(fx, line);
}

static bool message_has(const Fx* fx, const char* needle) {
    ByteSlice msg = slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len);
    ByteSlice want = slice_from_cstr(needle);
    for (uint64_t i = 0; i + want.len <= msg.len; i += 1U) {
        if (slice_eq(slice_sub(msg, i, i + want.len), want)) {
            return true;
        }
    }
    return false;
}

static TokenKind kind_at(const SyntaxSpan* spans, uint64_t count, uint64_t byte, bool* styled) {
    for (uint64_t i = 0; i < count; i += 1U) {
        if (byte >= spans[i].start && byte < spans[i].end) {
            *styled = true;
            return spans[i].kind;
        }
    }
    *styled = false;
    return TOKEN_PLAIN;
}

static void collect_all(GFx* fx, const SyntaxSpan** spans, uint64_t* count) {
    gfx_finish(fx);
    uint64_t total = buffer_total_bytes(fx->buf);
    GrammarSpanList list = { 0 };
    TEST_ASSERT(
        grammar_parse_collect(
            fx->parse, fx->reg, fx->buf, range_new(byte_offset(0), byte_offset(total)), &list
        )
        == STATUS_OK
    );
    *spans = list.spans;
    *count = list.count;
}

static void expect_kind_at(uint32_t line, GFx* fx, uint64_t byte, TokenKind kind) {
    const SyntaxSpan* spans = nullptr;
    uint64_t count = 0;
    collect_all(fx, &spans, &count);
    bool styled = false;
    TokenKind got = kind_at(spans, count, byte, &styled);
    if (!(styled && got == kind)) {
        fprintf(
            stderr, "line %u byte %lu want %d got %d styled %d\n", line, (unsigned long)byte, kind,
            got, styled
        );
    }
    TEST_ASSERT(styled && got == kind);
}

#define expect_kind(fx, byte, kind) expect_kind_at((uint32_t)__LINE__, fx, byte, kind)

static void expect_unstyled(GFx* fx, uint64_t byte) {
    const SyntaxSpan* spans = nullptr;
    uint64_t count = 0;
    collect_all(fx, &spans, &count);
    bool styled = true;
    (void)kind_at(spans, count, byte, &styled);
    TEST_ASSERT(!styled);
}

static void test_capture_name_mapping(const GrammarArgs* args) {
    (void)args;
    struct {
        const char* name;
        TokenKind kind;
        bool active;
    } cases[] = {
        { "function", TOKEN_FUNCTION, true },
        { "function.method", TOKEN_FUNCTION, true },
        { "function.method.call", TOKEN_FUNCTION, true },
        { "keyword.control.return", TOKEN_KEYWORD, true },
        { "string.special", TOKEN_STRING, true },
        { "constant.numeric.integer", TOKEN_NUMBER, true },
        { "constant.builtin", TOKEN_CONSTANT, true },
        { "boolean", TOKEN_CONSTANT, true },
        { "markup.heading.1", TOKEN_HEADING, true },
        { "markup.bold", TOKEN_STRONG, true },
        { "comment.documentation", TOKEN_COMMENT, true },
        { "none", TOKEN_PLAIN, true },
        { "punctuation.delimiter", TOKEN_PLAIN, false },
        { "spell", TOKEN_PLAIN, false },
        { "_private", TOKEN_PLAIN, false },
        { "totally.unknown", TOKEN_PLAIN, false },
        { "markup", TOKEN_PLAIN, false },
    };
    for (uint32_t i = 0; i < (uint32_t)(sizeof(cases) / sizeof(cases[0])); i += 1U) {
        CaptureMap map = ghl_capture_map(slice_from_cstr(cases[i].name));
        TEST_ASSERT(map.active == cases[i].active);
        if (map.active) {
            TEST_ASSERT(map.kind == cases[i].kind);
        }
    }
}

static void test_highlight_spans_and_precedence(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(
        &fx, args,
        "{\"a\": 12, \"Abc\": [true, null], \"yes\": \"fn\", \"x\": \"special\", \"p\": \"plain\"}"
    );
    expect_unstyled(&fx, 0);
    expect_kind(&fx, 1, TOKEN_PROPERTY);
    expect_kind(&fx, 3, TOKEN_PROPERTY);
    expect_unstyled(&fx, 4);
    expect_kind(&fx, 6, TOKEN_NUMBER);
    expect_kind(&fx, 10, TOKEN_TYPE);
    expect_kind(&fx, 19, TOKEN_CONSTANT);
    expect_kind(&fx, 25, TOKEN_CONSTANT);
    expect_kind(&fx, 38, TOKEN_FUNCTION);
    expect_kind(&fx, 45, TOKEN_PROPERTY);
    expect_kind(&fx, 49, TOKEN_KEYWORD);
    expect_kind(&fx, 65, TOKEN_STRING);
    gfx_destroy(&fx);
}

static void test_highlight_dotted_fallback_and_escapes(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(&fx, args, "[\"a\\nb\", /* note */ 1]");
    expect_kind(&fx, 1, TOKEN_STRING);
    expect_kind(&fx, 3, TOKEN_STRING);
    expect_kind(&fx, 4, TOKEN_STRING);
    expect_kind(&fx, 10, TOKEN_COMMENT);
    expect_kind(&fx, 20, TOKEN_NUMBER);
    gfx_destroy(&fx);
}

static void test_highlight_spans_are_flat_and_utf8_safe(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(&fx, args, "[\"\xC3\xA9\xE2\x82\xAC\", {\"k\xC3\xA9\": 1}]\n[\"A\xF0\x9F\x98\x80\"]");
    const SyntaxSpan* spans = nullptr;
    uint64_t count = 0;
    collect_all(&fx, &spans, &count);
    TEST_ASSERT(count >= 4);
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    gfx_flat(&fx, text);
    const u8* text_data = byte_buffer_data(text);
    uint64_t text_len = byte_buffer_length(text);
    for (uint64_t i = 0; i < count; i += 1U) {
        TEST_ASSERT(spans[i].start < spans[i].end);
        TEST_ASSERT(i == 0 || spans[i - 1U].end <= spans[i].start);
        TEST_ASSERT(spans[i].start == 0 || (text_data[spans[i].start] & 0xC0U) != 0x80U);
        TEST_ASSERT(spans[i].end >= text_len || (text_data[spans[i].end] & 0xC0U) != 0x80U);
    }
    byte_buffer_destroy(text);
    gfx_destroy(&fx);
}

static void test_highlight_viewport_range(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(&fx, args, "[1,\n2,\n3,\n4]");
    gfx_finish(&fx);
    GrammarSpanList list = { 0 };
    TEST_ASSERT(
        grammar_parse_collect(
            fx.parse, fx.reg, fx.buf, range_new(byte_offset(4), byte_offset(6)), &list
        )
        == STATUS_OK
    );
    const SyntaxSpan* spans = list.spans;
    uint64_t count = list.count;
    TEST_ASSERT(count == 1);
    TEST_ASSERT(spans[0].start == 4 && spans[0].end == 5 && spans[0].kind == TOKEN_NUMBER);
    gfx_destroy(&fx);
}

static void test_tsinput_over_fragmented_buffer(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(&fx, args, "");
    uint64_t seed = 12345;
    const char* pieces[] = { "{\"k\": ", "[1, 2, ", "\"v\"", "]", "}", ",\n", " ", "null" };
    for (uint32_t i = 0; i < 400U; i += 1U) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        uint64_t total = buffer_total_bytes(fx.buf);
        uint64_t pos = total == 0 ? 0 : (seed >> 33) % (total + 1U);
        TEST_ASSERT(
            buffer_apply_edit(
                fx.buf,
                (BufferApplySpec){
                    .offset = pos,
                    .text = slice_from_cstr(pieces[(seed >> 20) % 8U]),
                },
                nullptr
            )
            == STATUS_OK
        );
    }
    TEST_ASSERT(buffer_tree_stats(fx.buf).live_nodes > 100U);
    grammar_parse_reset(fx.parse);
    gfx_finish(&fx);
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
    gfx_flat(&fx, text);
    TSTree* flat = gfx_parse_flat(&fx, text);
    char* a = ts_node_string(ts_tree_root_node(fx.parse->tree));
    char* b = ts_node_string(ts_tree_root_node(flat));
    TEST_ASSERT(strcmp(a, b) == 0);
    TEST_ASSERT(gfx_same_nodes(fx.parse->tree, flat));
    core_free(a);
    core_free(b);
    ts_tree_delete(flat);
    byte_buffer_destroy(text);
    gfx_destroy(&fx);
}

static void test_budgeted_parse_resumes(const GrammarArgs* args) {
    ByteBuffer* doc = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &doc) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(doc, SLICE_LIT("[")) == STATUS_OK);
    for (uint32_t i = 0; i < 20000U; i += 1U) {
        TEST_ASSERT(byte_buffer_append(doc, SLICE_LIT("{\"k\": [1, true]},\n")) == STATUS_OK);
    }
    TEST_ASSERT(byte_buffer_append(doc, slice_from_parts((const u8*)"null]\0", 6)) == STATUS_OK);
    GFx fx = { 0 };
    gfx_init(&fx, args, (const char*)byte_buffer_data(doc));
    uint32_t steps = 0;
    bool saw_halt = false;
    while (grammar_parse_has_work(fx.parse)) {
        TEST_ASSERT(grammar_parse_advance(fx.parse, fx.buf, 1) == STATUS_OK);
        saw_halt = saw_halt || grammar_parse_in_progress(fx.parse);
        steps += 1U;
        TEST_ASSERT(steps < 1000000U);
    }
    TEST_ASSERT(saw_halt && steps > 2);
    gfx_check_equals_fresh(&fx);

    gfx_edit_one(&fx, 5, 0, "[\n");
    TEST_ASSERT(grammar_parse_advance(fx.parse, fx.buf, 1) == STATUS_OK);
    TEST_ASSERT(grammar_parse_has_tree(fx.parse));
    gfx_edit_one(&fx, 3, 2, "");
    TEST_ASSERT(!grammar_parse_in_progress(fx.parse));
    gfx_check_equals_fresh(&fx);
    gfx_destroy(&fx);
    byte_buffer_destroy(doc);
}

static void test_incremental_edit_cases(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(&fx, args, "{\n  \"a\": [1, 2],\n  \"b\": \"text\"\n}\n");
    gfx_check_equals_fresh(&fx);
    gfx_edit_one(&fx, 13, 0, "30, ");
    gfx_check_equals_fresh(&fx);
    gfx_edit_one(&fx, 2, 18, "");
    gfx_check_equals_fresh(&fx);
    gfx_edit_one(&fx, 0, 0, "[\n\n\n");
    gfx_check_equals_fresh(&fx);
    GEdit multi[4] = {
        { .pos = 0, .del = 1, .ins = slice_from_cstr("[[\n") },
        { .pos = 6, .del = 3, .ins = slice_from_cstr("\"x\n\ny\"") },
        { .pos = 20, .del = 0, .ins = slice_from_cstr(" /* c\n */ ") },
        { .pos = 40, .del = 5, .ins = slice_from_cstr("") },
    };
    gfx_edit(&fx, multi, 4);
    gfx_check_edited_points(&fx);
    gfx_check_equals_fresh(&fx);
    while (gfx_history(&fx, false)) {
        gfx_check_equals_fresh(&fx);
    }
    while (gfx_history(&fx, true)) {
        gfx_check_equals_fresh(&fx);
    }
    gfx_edit_one(&fx, 1, 0, "1");
    gfx_edit_one(&fx, 1, 1, "");
    TEST_ASSERT(gfx_history(&fx, false));
    TEST_ASSERT(gfx_history(&fx, false));
    gfx_check_equals_fresh(&fx);
    gfx_destroy(&fx);
}

static void test_undo_chain_in_one_step_list(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(&fx, args, "[1]");
    gfx_finish(&fx);
    gfx_edit_one(&fx, 1, 0, "\n\n2,");
    gfx_edit_one(&fx, 0, 0, "{\"a\":\n");
    gfx_edit_one(&fx, 4, 4, "\xC3\xA9\n");
    gfx_finish(&fx);
    TEST_ASSERT(buffer_undo(fx.buf, fx.steps) == STATUS_OK);
    TEST_ASSERT(
        buffer_checkout_undo(fx.buf, undo_tree_root(buffer_undo_tree(fx.buf)), fx.steps)
        == STATUS_OK
    );
    TEST_ASSERT(byte_buffer_length(fx.steps) / sizeof(UndoStep) >= 1U);
    TEST_ASSERT(
        grammar_parse_on_undo(
            fx.parse, fx.buf, (const UndoStep*)byte_buffer_data(fx.steps),
            byte_buffer_length(fx.steps) / (uint64_t)sizeof(UndoStep)
        )
        == STATUS_OK
    );
    gfx_check_equals_fresh(&fx);
    gfx_destroy(&fx);
}

static void test_desync_drops_tree_and_recovers(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(&fx, args, "[1, 2, 3]");
    gfx_finish(&fx);
    TEST_ASSERT(
        buffer_apply_edit(
            fx.buf, (BufferApplySpec){ .offset = 1, .text = slice_from_cstr("0") }, nullptr
        )
        == STATUS_OK
    );
    gfx_edit_one(&fx, 0, 0, " ");
    TEST_ASSERT(!grammar_parse_has_tree(fx.parse));
    gfx_check_equals_fresh(&fx);
    gfx_destroy(&fx);
}

static void test_registry_detection_precedence(const GrammarArgs* args) {
    Fx fx = { 0 };
    fx_init(&fx, "");
    char path_c[96];
    char path_sh[96];
    char path_named[96];
    (void)snprintf(path_c, sizeof(path_c), "/tmp/novus-grammar-%d.c", (int)getpid());
    (void)snprintf(path_sh, sizeof(path_sh), "/tmp/novus-grammar-%d.sh", (int)getpid());
    (void)snprintf(path_named, sizeof(path_named), "/tmp/novus-grammar-%d/Jsonfile", (int)getpid());
    char dir[96];
    (void)snprintf(dir, sizeof(dir), "/tmp/novus-grammar-%d", (int)getpid());
    TEST_ASSERT(mkdir(dir, 0700) == 0);
    FILE* f = fopen(path_c, "wb");
    TEST_ASSERT(f != nullptr && fputs("[1]\n", f) >= 0 && fclose(f) == 0);
    f = fopen(path_sh, "wb");
    TEST_ASSERT(f != nullptr && fputs("#!/usr/bin/env jsonint\n[1]\n", f) >= 0 && fclose(f) == 0);
    f = fopen(path_named, "wb");
    TEST_ASSERT(f != nullptr && fputs("[1]\n", f) >= 0 && fclose(f) == 0);

    BufferId before = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(path_c), &before) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, before)->syntax) == LEXER_C);

    TEST_ASSERT(
        run_line(&fx, "language json ext c json name Jsonfile shebang jsonint") == STATUS_OK
    );
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, before)->syntax) == LEXER_C);
    TEST_ASSERT(!grammar_parse_is_active(ws_buffer(fx.ws, before)->gparse));
    TEST_ASSERT(
        grammar_id_is_null(grammar_detect(fx.ws->grammars, slice_from_cstr(path_c), slice_empty()))
    );

    TEST_ASSERT(run_linef(&fx, "grammar json %s%s", args->module_path, "") == STATUS_OK);
    BufferSlot* slot = ws_buffer(fx.ws, before);
    TEST_ASSERT(grammar_parse_is_active(slot->gparse));
    TEST_ASSERT(syntax_cache_kind(slot->syntax) == LEXER_PLAIN);

    BufferId sh = BUFFER_NULL;
    BufferId named = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(path_sh), &sh) == STATUS_OK);
    TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, sh)->gparse));
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(path_named), &named) == STATUS_OK);
    TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, named)->gparse));

    TEST_ASSERT(run_line(&fx, "language json ext json") == STATUS_OK);
    TEST_ASSERT(!grammar_parse_is_active(ws_buffer(fx.ws, before)->gparse));
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, before)->syntax) == LEXER_C);
    TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, sh)->gparse));
    TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, named)->gparse));

    TEST_ASSERT(run_line(&fx, "language json ext c") == STATUS_OK);
    TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, before)->gparse));
    TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, sh)->gparse));

    TEST_ASSERT(run_line(&fx, "set syntax c") == STATUS_OK);
    TEST_ASSERT(ws_bind_buffer(fx.ws, session_focus(fx.ws->session), before) == STATUS_OK);
    TEST_ASSERT(run_line(&fx, "set syntax c") == STATUS_OK);
    TEST_ASSERT(!grammar_parse_is_active(ws_buffer(fx.ws, before)->gparse));
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, before)->syntax) == LEXER_C);
    TEST_ASSERT(run_line(&fx, "set syntax json") == STATUS_OK);
    TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, before)->gparse));
    TEST_ASSERT(run_line(&fx, "set syntax") == STATUS_OK);
    TEST_ASSERT(fx_message_is(&fx, "syntax: json"));
    TEST_ASSERT(run_line(&fx, "set syntax off") == STATUS_OK);
    TEST_ASSERT(!grammar_parse_is_active(ws_buffer(fx.ws, before)->gparse));
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, before)->syntax) == LEXER_PLAIN);
    TEST_ASSERT(run_line(&fx, "set syntax auto") == STATUS_OK);
    TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, before)->gparse));

    fx_destroy(&fx);
    (void)remove(path_c);
    (void)remove(path_sh);
    (void)remove(path_named);
    (void)rmdir(dir);
}

/*
 * a language that only the generic lexer covers keeps its lexer until a grammar for it is
 * loaded. the grammar then wins, and the lexer returns once the grammar no longer claims the
 * file. the same holds for a forced syntax name, so the generic lexer never outranks a grammar.
 */
static void test_generic_lexer_yields_to_grammar(const GrammarArgs* args) {
    Fx fx = { 0 };
    fx_init(&fx, "");
    char path[96];
    (void)snprintf(path, sizeof(path), "/tmp/novus-grammar-generic-%d.py", (int)getpid());
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr && fputs("[1]\n", f) >= 0 && fclose(f) == 0);

    BufferId id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(path), &id) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, id)->syntax) == LEXER_PYTHON);
    TEST_ASSERT(!grammar_parse_is_active(ws_buffer(fx.ws, id)->gparse));

    TEST_ASSERT(run_line(&fx, "language json ext py") == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, id)->syntax) == LEXER_PYTHON);
    TEST_ASSERT(run_linef(&fx, "grammar json %s%s", args->module_path, "") == STATUS_OK);
    TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, id)->gparse));
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, id)->syntax) == LEXER_PLAIN);

    TEST_ASSERT(run_line(&fx, "language json ext json") == STATUS_OK);
    TEST_ASSERT(!grammar_parse_is_active(ws_buffer(fx.ws, id)->gparse));
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, id)->syntax) == LEXER_PYTHON);

    TEST_ASSERT(ws_bind_buffer(fx.ws, session_focus(fx.ws->session), id) == STATUS_OK);
    TEST_ASSERT(run_line(&fx, "set syntax json") == STATUS_OK);
    TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, id)->gparse));
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, id)->syntax) == LEXER_PLAIN);
    TEST_ASSERT(run_line(&fx, "set syntax python") == STATUS_OK);
    TEST_ASSERT(!grammar_parse_is_active(ws_buffer(fx.ws, id)->gparse));
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, id)->syntax) == LEXER_PYTHON);

    fx_destroy(&fx);
    (void)remove(path);
}

static void test_directive_errors(const GrammarArgs* args) {
    Fx fx = { 0 };
    fx_init(&fx, "");
    TEST_ASSERT(run_line(&fx, "language") == STATUS_ERR_INVALID);
    TEST_ASSERT(run_line(&fx, "language bad/name ext x") == STATUS_ERR_INVALID);
    TEST_ASSERT(run_line(&fx, "language json ext") == STATUS_ERR_INVALID);
    TEST_ASSERT(run_line(&fx, "language json bogus x") == STATUS_ERR_INVALID);
    TEST_ASSERT(run_line(&fx, "grammar json") == STATUS_ERR_INVALID);
    TEST_ASSERT(run_line(&fx, "grammar nope /x.so") == STATUS_ERR_INVALID);
    TEST_ASSERT(message_has(&fx, "unknown language"));
    TEST_ASSERT(run_line(&fx, "highlights nope /x.scm") == STATUS_ERR_INVALID);

    TEST_ASSERT(run_line(&fx, "language json ext json") == STATUS_OK);
    TEST_ASSERT(run_line(&fx, "grammar json /nonexistent/dir/x.so") == STATUS_ERR_INVALID);
    TEST_ASSERT(message_has(&fx, "no such file /nonexistent/dir/x.so"));
    TEST_ASSERT(run_line(&fx, "grammar json /etc/hostname") == STATUS_ERR_INVALID);
    TEST_ASSERT(message_has(&fx, "grammar json: "));
    GrammarId json = grammar_find(fx.ws->grammars, slice_from_cstr("json"));
    TEST_ASSERT(!grammar_lang_is_loaded(fx.ws->grammars, json));

    TEST_ASSERT(run_line(&fx, "language other ext o") == STATUS_OK);
    TEST_ASSERT(run_linef(&fx, "grammar other %s%s", args->module_path, "") == STATUS_ERR_INVALID);
    TEST_ASSERT(message_has(&fx, "missing symbol tree_sitter_other"));

    const char* fixture_dir = args->abi_path;
    TEST_ASSERT(run_line(&fx, "language too-new ext n") == STATUS_OK);
    TEST_ASSERT(run_linef(&fx, "grammar too-new %s%s", fixture_dir, "") == STATUS_ERR_INVALID);
    TEST_ASSERT(message_has(&fx, "missing symbol tree_sitter_too_new"));
    TEST_ASSERT(run_line(&fx, "language toonew ext n") == STATUS_OK);
    TEST_ASSERT(run_linef(&fx, "grammar toonew %s%s", fixture_dir, "") == STATUS_ERR_INVALID);
    TEST_ASSERT(message_has(&fx, "ABI version 99 outside supported 13..15"));
    TEST_ASSERT(run_line(&fx, "language tooold ext n") == STATUS_OK);
    TEST_ASSERT(run_linef(&fx, "grammar tooold %s%s", fixture_dir, "") == STATUS_ERR_INVALID);
    TEST_ASSERT(message_has(&fx, "ABI version 12 outside supported 13..15"));

    TEST_ASSERT(run_line(&fx, "highlights json /nonexistent.scm") == STATUS_OK);
    TEST_ASSERT(run_linef(&fx, "grammar json %s%s", args->module_path, "") == STATUS_ERR_INVALID);
    TEST_ASSERT(message_has(&fx, "no such file /nonexistent.scm"));
    TEST_ASSERT(run_linef(&fx, "grammar json %s%s", args->module_path, "") == STATUS_ERR_INVALID);
    TEST_ASSERT(message_has(&fx, "already loaded"));
    fx_destroy(&fx);
}

static void write_text(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fputs(text, f) >= 0);
    TEST_ASSERT(fclose(f) == 0);
}

static void test_query_errors_and_ignored_predicates(const GrammarArgs* args) {
    char path[96];
    (void)snprintf(path, sizeof(path), "/tmp/novus-grammar-q-%d.scm", (int)getpid());
    Fx fx = { 0 };
    fx_init(&fx, "");
    TEST_ASSERT(run_line(&fx, "language json ext json") == STATUS_OK);
    TEST_ASSERT(run_linef(&fx, "grammar json %s%s", args->module_path, "") == STATUS_OK);

    write_text(path, "(string) @string\n(bogus_node) @x\n");
    TEST_ASSERT(run_linef(&fx, "highlights json %s%s", path, "") == STATUS_ERR_INVALID);
    TEST_ASSERT(message_has(&fx, "highlights json: unknown node type at offset 18"));
    TEST_ASSERT(message_has(&fx, "line 2"));

    write_text(path, "(string @string\n");
    TEST_ASSERT(run_linef(&fx, "highlights json %s%s", path, "") == STATUS_ERR_INVALID);
    TEST_ASSERT(message_has(&fx, "syntax error at offset"));

    write_text(path, "(pair key: (string) @bad.field.nope extra) @y\n");
    TEST_ASSERT(run_linef(&fx, "highlights json %s%s", path, "") == STATUS_ERR_INVALID);

    write_text(
        path, "(number) @number\n"
              "((string) @comment (#lua-match? @comment \"^a\"))\n"
              "((string) @type (#match? @type \"(\"))\n"
              "((null) @keyword (#set! priority 105) (#is-not? local))\n"
    );
    TEST_ASSERT(run_linef(&fx, "highlights json %s%s", path, "") == STATUS_OK);
    TEST_ASSERT(message_has(&fx, "2 pattern(s) ignored"));

    keys(&fx, "i[1, \"abc\", null]<Esc>");
    TEST_ASSERT(run_line(&fx, "set syntax json") == STATUS_OK);
    fx.ws->timing.syntax_render_ns = UINT64_MAX;
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 0, 1)->fg, theme_role_color(theme, THEME_ROLE_SYN_NUMBER))
    );
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 0, 5)->fg, theme_role_color(theme, THEME_ROLE_FG)));
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 0, 12)->fg, theme_role_color(theme, THEME_ROLE_SYN_KEYWORD))
    );
    fx_destroy(&fx);
    (void)remove(path);
}

static void test_rendering_colors_and_stale_tree(const GrammarArgs* args) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "", 8, 60);
    TEST_ASSERT(run_line(&fx, "language json ext json") == STATUS_OK);
    TEST_ASSERT(run_linef(&fx, "grammar json %s%s", args->module_path, "") == STATUS_OK);
    TEST_ASSERT(run_linef(&fx, "highlights json %s%s", args->highlights_path, "") == STATUS_OK);
    keys(&fx, "i{\"a\": 12, \"b\": true}<Esc>");
    TEST_ASSERT(run_line(&fx, "set syntax json") == STATUS_OK);
    fx.ws->timing.syntax_render_ns = UINT64_MAX;
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 0, 1)->fg, theme_role_color(theme, THEME_ROLE_SYN_PROPERTY))
    );
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 0, 6)->fg, theme_role_color(theme, THEME_ROLE_SYN_NUMBER))
    );
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 0, 16)->fg, theme_role_color(theme, THEME_ROLE_SYN_CONSTANT))
    );
    TEST_ASSERT(color_eq(cell_grid_at(fx.grid, 0, 0)->fg, theme_role_color(theme, THEME_ROLE_FG)));

    keys(&fx, "ggi\"x\", <Esc>");
    fx.ws->timing.syntax_render_ns = 0;
    fx_render(&fx);
    BufferSlot* slot = fx_slot(&fx);
    TEST_ASSERT(grammar_parse_has_work(slot->gparse) || grammar_parse_has_tree(slot->gparse));
    while (editor_has_syntax_work(fx.ws)) {
        TEST_ASSERT(editor_run_syntax(fx.ws, fs_monotonic_ns(), UINT64_MAX) == STATUS_OK);
    }
    fx_render(&fx);
    keys(&fx, "u");
    fx.ws->timing.syntax_render_ns = UINT64_MAX;
    fx_render(&fx);
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 0, 6)->fg, theme_role_color(theme, THEME_ROLE_SYN_NUMBER))
    );
    keys(&fx, "U");
    fx_render(&fx);
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 0, 11)->fg, theme_role_color(theme, THEME_ROLE_SYN_NUMBER))
    );
    fx_destroy(&fx);
}

static void test_home_expansion_and_default_highlights(const GrammarArgs* args) {
    char root[96];
    (void)snprintf(root, sizeof(root), "/tmp/novus-grammar-cfg-%d", (int)getpid());
    char qdir[160];
    (void)snprintf(qdir, sizeof(qdir), "%s/novus", root);
    TEST_ASSERT(mkdir(root, 0700) == 0);
    TEST_ASSERT(mkdir(qdir, 0700) == 0);
    (void)snprintf(qdir, sizeof(qdir), "%s/novus/queries", root);
    TEST_ASSERT(mkdir(qdir, 0700) == 0);
    (void)snprintf(qdir, sizeof(qdir), "%s/novus/queries/json", root);
    TEST_ASSERT(mkdir(qdir, 0700) == 0);
    char scm[200];
    (void)snprintf(scm, sizeof(scm), "%s/highlights.scm", qdir);
    write_text(scm, "(number) @number\n");
    TEST_ASSERT(setenv("XDG_CONFIG_HOME", root, 1) == 0);

    char module_dir[256];
    (void)snprintf(module_dir, sizeof(module_dir), "%s", args->module_path);
    char* slash = strrchr(module_dir, '/');
    TEST_ASSERT(slash != nullptr);
    char module_name[128];
    (void)snprintf(module_name, sizeof(module_name), "%s", slash + 1);
    *slash = 0;
    TEST_ASSERT(setenv("HOME", module_dir, 1) == 0);

    Fx fx = { 0 };
    fx_init(&fx, "");
    TEST_ASSERT(run_line(&fx, "language json ext json") == STATUS_OK);
    char line[400];
    (void)snprintf(line, sizeof(line), "grammar json ~/%s", module_name);
    TEST_ASSERT(run_line(&fx, line) == STATUS_OK);
    GrammarId json = grammar_find(fx.ws->grammars, slice_from_cstr("json"));
    TEST_ASSERT(
        grammar_lang_is_loaded(fx.ws->grammars, json)
        && grammar_lang_has_highlights(fx.ws->grammars, json)
    );
    fx_destroy(&fx);
    TEST_ASSERT(unsetenv("XDG_CONFIG_HOME") == 0);
    (void)remove(scm);
    (void)snprintf(qdir, sizeof(qdir), "%s/novus/queries/json", root);
    (void)rmdir(qdir);
    (void)snprintf(qdir, sizeof(qdir), "%s/novus/queries", root);
    (void)rmdir(qdir);
    (void)snprintf(qdir, sizeof(qdir), "%s/novus", root);
    (void)rmdir(qdir);
    (void)rmdir(root);
}

static bool prompt_is(const Fx* fx, const char* expect) {
    return slice_eq(byte_buffer_slice(fx->ws->prompt.text), slice_from_cstr(expect));
}

static void test_completion_lists_user_languages(const GrammarArgs* args) {
    Fx fx = { 0 };
    fx_init(&fx, "");
    TEST_ASSERT(run_line(&fx, "language json ext json") == STATUS_OK);
    TEST_ASSERT(run_line(&fx, "language zeta ext z") == STATUS_OK);
    keys(&fx, ":gram<Tab>");
    TEST_ASSERT(prompt_is(&fx, "grammar"));
    keys(&fx, "<Esc>:high<Tab>");
    TEST_ASSERT(prompt_is(&fx, "highlights"));
    keys(&fx, "<Esc>:lang<Tab>");
    TEST_ASSERT(prompt_is(&fx, "language"));
    keys(&fx, "<Esc>:grammar z<Tab>");
    TEST_ASSERT(prompt_is(&fx, "grammar zeta"));
    keys(&fx, "<Esc>:set syntax z<Tab>");
    TEST_ASSERT(prompt_is(&fx, "set syntax z"));
    keys(&fx, "<Esc>");
    TEST_ASSERT(run_line(&fx, "language jsonalt ext ja") == STATUS_OK);
    keys(&fx, ":set syntax jsona<Tab>");
    TEST_ASSERT(prompt_is(&fx, "set syntax jsona"));
    keys(&fx, "<Esc>");
    TEST_ASSERT(run_linef(&fx, "grammar jsonalt %s%s", args->alias_path, "") == STATUS_OK);
    keys(&fx, ":set syntax jsona<Tab>");
    TEST_ASSERT(prompt_is(&fx, "set syntax jsonalt"));
    keys(&fx, "<Esc>");
    TEST_ASSERT(run_linef(&fx, "grammar json %s%s", args->module_path, "") == STATUS_OK);
    keys(&fx, ":set syntax js<Tab>");
    bool first_is_json = prompt_is(&fx, "set syntax json");
    TEST_ASSERT(first_is_json || prompt_is(&fx, "set syntax jsonalt"));
    keys(&fx, "<Tab>");
    TEST_ASSERT(prompt_is(&fx, first_is_json ? "set syntax jsonalt" : "set syntax json"));
    keys(&fx, "<Tab>");
    TEST_ASSERT(prompt_is(&fx, first_is_json ? "set syntax json" : "set syntax jsonalt"));
    keys(&fx, "<Esc>:set syntax z<Tab>");
    TEST_ASSERT(prompt_is(&fx, "set syntax z"));
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_reload_resets_tree(const GrammarArgs* args) {
    char path[96];
    (void)snprintf(path, sizeof(path), "/tmp/novus-grammar-reload-%d.json", (int)getpid());
    write_text(path, "[1, 2]\n");
    Fx fx = { 0 };
    fx_init(&fx, "");
    TEST_ASSERT(run_line(&fx, "language json ext json") == STATUS_OK);
    TEST_ASSERT(run_linef(&fx, "grammar json %s%s", args->module_path, "") == STATUS_OK);
    BufferId id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(path), &id) == STATUS_OK);
    BufferSlot* slot = ws_buffer(fx.ws, id);
    TEST_ASSERT(grammar_parse_is_active(slot->gparse));
    while (editor_has_syntax_work(fx.ws)) {
        TEST_ASSERT(editor_run_syntax(fx.ws, fs_monotonic_ns(), UINT64_MAX) == STATUS_OK);
    }
    TEST_ASSERT(grammar_parse_has_tree(slot->gparse));
    write_text(path, "[1, 2, 3, 4]\n");
    TEST_ASSERT(ws_reload_buffer(fx.ws, id, fx.frame, true) == STATUS_OK);
    slot = ws_buffer(fx.ws, id);
    TEST_ASSERT(!grammar_parse_has_tree(slot->gparse) && grammar_parse_has_work(slot->gparse));
    while (editor_has_syntax_work(fx.ws)) {
        TEST_ASSERT(editor_run_syntax(fx.ws, fs_monotonic_ns(), UINT64_MAX) == STATUS_OK);
    }
    char* shape = ts_node_string(ts_tree_root_node(slot->gparse->tree));
    TEST_ASSERT(strstr(shape, "(number) (number) (number) (number)") != nullptr);
    core_free(shape);
    fx_destroy(&fx);
    (void)remove(path);
}

static void test_highlight_provider_contract(const GrammarArgs* args) {
    GFx fx = { 0 };
    gfx_init(&fx, args, "{\"a\": 1, \"b\": [true, null, \"hi\"]}\n");
    grammar_parse_bind(fx.parse, fx.reg, fx.buf);
    verify_highlight_provider_contract(grammar_parse_as_provider(fx.parse), fx.buf);
    BufferObserver observer = grammar_parse_as_observer(fx.parse);
    TEST_ASSERT(buffer_attach_observer(fx.buf, observer) == STATUS_OK);
    TEST_ASSERT(
        buffer_apply_edit(
            fx.buf, (BufferApplySpec){ .offset = 1, .text = SLICE_LIT("\"z\": 2, ") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(grammar_parse_has_work(fx.parse));
    gfx_check_equals_fresh(&fx);
    buffer_detach_observer(fx.buf, observer);
    gfx_destroy(&fx);
}

static const GrammarCase CASES[] = {
    { "capture_name_mapping", test_capture_name_mapping },
    { "highlight_spans_and_precedence", test_highlight_spans_and_precedence },
    { "highlight_dotted_fallback_and_escapes", test_highlight_dotted_fallback_and_escapes },
    { "highlight_spans_are_flat_and_utf8_safe", test_highlight_spans_are_flat_and_utf8_safe },
    { "highlight_viewport_range", test_highlight_viewport_range },
    { "tsinput_over_fragmented_buffer", test_tsinput_over_fragmented_buffer },
    { "budgeted_parse_resumes", test_budgeted_parse_resumes },
    { "incremental_edit_cases", test_incremental_edit_cases },
    { "undo_chain_in_one_step_list", test_undo_chain_in_one_step_list },
    { "desync_drops_tree_and_recovers", test_desync_drops_tree_and_recovers },
    { "registry_detection_precedence", test_registry_detection_precedence },
    { "generic_lexer_yields_to_grammar", test_generic_lexer_yields_to_grammar },
    { "directive_errors", test_directive_errors },
    { "query_errors_and_ignored_predicates", test_query_errors_and_ignored_predicates },
    { "rendering_colors_and_stale_tree", test_rendering_colors_and_stale_tree },
    { "home_expansion_and_default_highlights", test_home_expansion_and_default_highlights },
    { "completion_lists_user_languages", test_completion_lists_user_languages },
    { "reload_resets_tree", test_reload_resets_tree },
    { "highlight_provider_contract", test_highlight_provider_contract },
};

int main(int argc, char** argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: test_grammar <module> <highlights.scm> <abi> <alias>\n");
        return 2;
    }
    grammar_runtime_init();
    GrammarArgs args = { .module_path = argv[1],
                         .highlights_path = argv[2],
                         .abi_path = argv[3],
                         .alias_path = argv[4] };
    uint32_t count = (uint32_t)(sizeof(CASES) / sizeof(CASES[0]));
    for (uint32_t i = 0; i < count; i += 1U) {
        CASES[i].fn(&args);
        fprintf(stdout, "PASS %s\n", CASES[i].name);
    }
    fprintf(stdout, "Ran %u tests successfully.\n", count);
    return 0;
}
