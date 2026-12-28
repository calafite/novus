/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/comp_paths.h"
#include "editor/comp_types.h"
#include "editor/complete.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/words.h"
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

static void comp_fx(Fx* fx, const char* text) {
    fx_init(fx, text);
    fx->ws->options.auto_completion = true;
    fx->ws->options.auto_pairs = false;
}

static bool has_label(const Fx* fx, const char* label) {
    const CompMatch* matches = comp_matches(&fx->ws->comp);
    const CompItem* items = comp_items(&fx->ws->comp);
    for (uint64_t i = 0; i < comp_match_count(&fx->ws->comp); i += 1U) {
        const CompItem* it = &items[matches[i].item];
        if (slice_eq(
                comp_string(&fx->ws->comp, it->label_off, it->label_len), slice_from_cstr(label)
            )) {
            return true;
        }
    }
    return false;
}

static ByteSlice top_label(const Fx* fx) {
    const CompMatch* matches = comp_matches(&fx->ws->comp);
    const CompItem* items = comp_items(&fx->ws->comp);
    const CompItem* it = &items[matches[fx->ws->comp.selected].item];
    return comp_string(&fx->ws->comp, it->label_off, it->label_len);
}

static void end_cursor(Fx* fx) {
    FX_SET(fx, 0, sel_point(buffer_total_bytes(fx_buf_c(fx))));
}

typedef struct {
    char dir[256];
    char home[300];
} Tmp;

static void write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}

static void tmp_init(Tmp* t) {
    char tmpl[] = "/tmp/novus_comp_XXXXXX";
    TEST_ASSERT(mkdtemp(tmpl) != nullptr);
    strcpy(t->dir, tmpl);
    char cmd[600];
    test_fmt(
        cmd, sizeof(cmd),
        "mkdir -p '%s/sub' '%s/home/proj' && touch '%s/apple.txt' "
        "'%s/avocado.c' '%s/.hid' '%s/sub/inner.rs' '%s/home/proj/main.c'",
        t->dir, t->dir, t->dir, t->dir, t->dir, t->dir, t->dir
    );
    TEST_ASSERT(system(cmd) == 0);
    test_fmt(t->home, sizeof(t->home), "%s/home", t->dir);
}

static void tmp_destroy(Tmp* t) {
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", t->dir);
    TEST_ASSERT(system(cmd) == 0);
}

static void open_file(Fx* fx, const Tmp* t, const char* name) {
    char path[400];
    test_fmt(path, sizeof(path), "%s/%s", t->dir, name);
    write_file(path, "");
    char line[500];
    test_fmt(line, sizeof(line), "e %s", path);
    arena_reset(fx->frame);
    TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line)) == STATUS_OK);
    fx_view(fx)->cfg.show_line_numbers = false;
    fx_view(fx)->cfg.wordwrap = false;
}

/* The word index kept by change sets must equal a rebuild after any edit. */
static uint32_t rng_next(uint32_t* state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void expect_index_matches_rebuild(Fx* fx) {
    BufferSlot* slot = fx_slot(fx);
    if (!slot->words.valid || slot->words.total != buffer_total_bytes(slot->buf)) {
        return;
    }
    WordIndex fresh = { 0 };
    words_init(&fresh, allocator_heap());
    TEST_ASSERT(words_rebuild(&fresh, slot->buf) == STATUS_OK);
    TEST_ASSERT(words_count(&fresh) == words_count(&slot->words));
    for (uint64_t i = 0; i < words_count(&fresh); i += 1U) {
        TEST_ASSERT(words_items(&fresh)[i].start == words_items(&slot->words)[i].start);
        TEST_ASSERT(words_items(&fresh)[i].len == words_items(&slot->words)[i].len);
        TEST_ASSERT(words_items(&fresh)[i].hash == words_items(&slot->words)[i].hash);
    }
    words_destroy(&fresh);
}

static void test_word_index_equals_rebuild_under_random_edits(void) {
    static const char* const OPS[] = {
        "ihello wor<Esc>",
        "x",
        "d",
        "u",
        "U",
        "wd",
        "oxyz_abc de<Esc>",
        "ggx",
        "Gd",
        "u",
        "ifoo<BS><BS><Esc>",
        "A bar_baz<Esc>",
        "Oabc<Esc>",
        "wwc12<Esc>",
        "u",
        "u",
        "U",
        "i<CR><Esc>",
        "A-x<Esc>",
        "xx",
        "ddd",
        "%d",
        "u",
    };
    uint32_t state = 0x9e3779b9U;
    Fx fx = { 0 };
    fx_init(&fx, "alpha beta\ngamma_delta eps\n\nzeta");
    for (uint32_t round = 0; round < 400U; round += 1U) {
        TEST_ASSERT(words_ensure(&fx_slot(&fx)->words, fx_buf(&fx)) == STATUS_OK);
        const char* op = OPS[rng_next(&state) % (sizeof(OPS) / sizeof(OPS[0]))];
        keys(&fx, op);
        if (fx.ws->modal.mode != MODE_NORMAL) {
            keys(&fx, "<Esc>");
        }
        expect_index_matches_rebuild(&fx);
    }
    fx_destroy(&fx);
}

static void test_word_source_all_buffers_and_prefix_exclusion(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "alphabet alpine\n");
    Tmp t = { 0 };
    tmp_init(&t);
    open_file(&fx, &t, "other.txt");
    keys(&fx, "ialphanumeric alph");
    keys(&fx, "<C-x>");
    TEST_ASSERT(fx.ws->comp.open);
    TEST_ASSERT(has_label(&fx, "alphanumeric"));
    TEST_ASSERT(has_label(&fx, "alphabet"));
    TEST_ASSERT(!has_label(&fx, "alph"));
    keys(&fx, "<Esc><Esc>");
    fx_destroy(&fx);
    tmp_destroy(&t);
}

static void test_current_buffer_wins_between_equal_words(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "zebra_one\n");
    Tmp t = { 0 };
    tmp_init(&t);
    open_file(&fx, &t, "other.txt");
    keys(&fx, "izebra_two zeb");
    keys(&fx, "<C-x>");
    TEST_ASSERT(fx.ws->comp.open);
    TEST_ASSERT(slice_eq(top_label(&fx), slice_from_cstr("zebra_two")));
    keys(&fx, "<Esc><Esc>");
    fx_destroy(&fx);
    tmp_destroy(&t);
}

static void test_path_token_recognition(void) {
    uint32_t len = 0;
    uint32_t back = 0;
    TEST_ASSERT(comp_path_token(slice_from_cstr("cat ./sub/in"), &len, &back));
    TEST_ASSERT(len == 8U && back == 2U);
    TEST_ASSERT(comp_path_token(slice_from_cstr("x ~/"), &len, &back));
    TEST_ASSERT(len == 2U && back == 0U);
    TEST_ASSERT(comp_path_token(slice_from_cstr("../a"), &len, &back));
    TEST_ASSERT(!comp_path_token(slice_from_cstr("plain word"), &len, &back));
    TEST_ASSERT(!comp_path_token(slice_from_cstr("// comment"), &len, &back));
    TEST_ASSERT(!comp_path_token(slice_from_cstr(""), &len, &back));
}

static void test_path_completion_relative_dirs_and_hidden(void) {
    Tmp t = { 0 };
    tmp_init(&t);
    Fx fx = { 0 };
    comp_fx(&fx, "");
    open_file(&fx, &t, "main.c");
    keys(&fx, "i./a<C-x>");
    TEST_ASSERT(fx.ws->comp.open);
    TEST_ASSERT(has_label(&fx, "apple.txt"));
    TEST_ASSERT(has_label(&fx, "avocado.c"));
    TEST_ASSERT(!has_label(&fx, "sub/"));
    TEST_ASSERT(!has_label(&fx, ".hid"));
    keys(&fx, "p");
    TEST_ASSERT(has_label(&fx, "apple.txt") && !has_label(&fx, "avocado.c"));
    keys(&fx, "<Tab>");
    FX_TEXT(&fx, "./apple.txt");
    keys(&fx, "<Esc>");
    keys(&fx, "u");
    FX_TEXT(&fx, "");
    keys(&fx, "i./s<C-x>");
    TEST_ASSERT(has_label(&fx, "sub/"));
    keys(&fx, "<Tab>");
    FX_TEXT(&fx, "./sub/");
    TEST_ASSERT(fx.ws->comp.open);
    TEST_ASSERT(has_label(&fx, "inner.rs"));
    keys(&fx, "<Tab>");
    FX_TEXT(&fx, "./sub/inner.rs");
    TEST_ASSERT(!fx.ws->comp.open);
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
    tmp_destroy(&t);
}

static void test_path_completion_home_and_hidden_on_dot(void) {
    Tmp t = { 0 };
    tmp_init(&t);
    char* old_home = getenv("HOME");
    char saved[512] = { 0 };
    if (old_home != nullptr) {
        TEST_ASSERT(strlen(old_home) < sizeof(saved));
        strcpy(saved, old_home);
    }
    TEST_ASSERT(setenv("HOME", t.home, 1) == 0);
    Fx fx = { 0 };
    comp_fx(&fx, "");
    open_file(&fx, &t, "main.c");
    keys(&fx, "i~/<C-x>");
    TEST_ASSERT(fx.ws->comp.open);
    TEST_ASSERT(has_label(&fx, "proj/"));
    keys(&fx, "<Tab>");
    FX_TEXT(&fx, "~/proj/");
    TEST_ASSERT(has_label(&fx, "main.c"));
    keys(&fx, "<Esc><Esc>");
    keys(&fx, "u");
    keys(&fx, "i./.<C-x>");
    TEST_ASSERT(has_label(&fx, ".hid"));
    keys(&fx, "<Esc><Esc>");
    fx_destroy(&fx);
    if (old_home != nullptr) {
        TEST_ASSERT(setenv("HOME", saved, 1) == 0);
    }
    tmp_destroy(&t);
}

static void push_lsp_item(Fx* fx, const char* label, uint32_t back) {
    CompState* comp = &fx->ws->comp;
    CompItem it = { .source = COMP_SRC_LSP, .back = back, .seq = comp->seq };
    comp->seq += 1U;
    TEST_ASSERT(
        comp_store(comp, slice_from_cstr(label), &it.label_off, &it.label_len) == STATUS_OK
    );
    it.filter_off = it.label_off;
    it.filter_len = it.label_len;
    it.text_off = it.label_off;
    it.text_len = it.label_len;
    if (comp->items == nullptr) {
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &comp->items) == STATUS_OK);
    }
    TEST_ASSERT(
        byte_buffer_append(comp->items, slice_from_parts((const uint8_t*)&it, sizeof(it)))
        == STATUS_OK
    );
}

static void test_ranking_and_merging_across_sources(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "fooWord\nfoo_helper\n");
    fx.ws->options.completion_min_chars = 2;
    end_cursor(&fx);
    keys(&fx, "ofoo");
    CompCursor cur = { 0 };
    EditCtx ed = editor_focus(fx.ws);
    TEST_ASSERT(comp_cursor(&ed, &cur) == STATUS_OK);
    TEST_ASSERT(comp_lsp_begin(fx.ws, &cur) == STATUS_OK);
    push_lsp_item(&fx, "fooWord", cur.word_back);
    push_lsp_item(&fx, "foo_server", cur.word_back);
    fx.ws->comp.want_local = true;
    TEST_ASSERT(comp_lsp_finish(fx.ws, false) == STATUS_OK);
    TEST_ASSERT(fx.ws->comp.open);
    const CompMatch* matches = comp_matches(&fx.ws->comp);
    const CompItem* items = comp_items(&fx.ws->comp);
    uint32_t word_word = 0;
    uint32_t lsp_word = 0;
    for (uint64_t i = 0; i < comp_match_count(&fx.ws->comp); i += 1U) {
        const CompItem* it = &items[matches[i].item];
        ByteSlice label = comp_string(&fx.ws->comp, it->label_off, it->label_len);
        if (slice_eq(label, slice_from_cstr("fooWord"))) {
            word_word += it->source == COMP_SRC_WORD ? 1U : 0U;
            lsp_word += it->source == COMP_SRC_LSP ? 1U : 0U;
        }
    }
    TEST_ASSERT(lsp_word == 1U && word_word <= 1U);
    TEST_ASSERT(has_label(&fx, "foo_server") && has_label(&fx, "foo_helper"));
    for (uint64_t i = 1; i < comp_match_count(&fx.ws->comp); i += 1U) {
        TEST_ASSERT(matches[i - 1U].score >= matches[i].score);
        if (matches[i - 1U].score == matches[i].score) {
            TEST_ASSERT(items[matches[i - 1U].item].source <= items[matches[i].item].source);
        }
    }
    const CompItem* best = &items[matches[0].item];
    TEST_ASSERT(best->source == COMP_SRC_LSP || best->source == COMP_SRC_WORD);
    keys(&fx, "<Esc><Esc>");
    fx_destroy(&fx);
}

static void test_auto_open_after_idle_delay_and_min_chars(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "foobar\nfoobaz\n");
    end_cursor(&fx);
    keys(&fx, "o");
    TEST_ASSERT(fx.ws->options.completion_delay_ms == 150U);
    TEST_ASSERT(fx.ws->options.completion_min_chars == 2U);
    fx.now = 10U * FX_SECOND_NS;
    keys(&fx, "f");
    TEST_ASSERT(comp_timeout_ms(fx.ws, fx.now) < 0);
    TEST_ASSERT(comp_tick(fx.ws, fx.now + FX_SECOND_NS) == STATUS_OK);
    TEST_ASSERT(!fx.ws->comp.open);
    keys(&fx, "o");
    int32_t wait = comp_timeout_ms(fx.ws, fx.now);
    TEST_ASSERT(wait > 0 && wait <= 150);
    TEST_ASSERT(comp_tick(fx.ws, fx.now + 149U * 1000000ULL) == STATUS_OK);
    TEST_ASSERT(!fx.ws->comp.open);
    TEST_ASSERT(comp_tick(fx.ws, fx.now + 150U * 1000000ULL) == STATUS_OK);
    TEST_ASSERT(fx.ws->comp.open);
    TEST_ASSERT(comp_timeout_ms(fx.ws, fx.now + FX_SECOND_NS) < 0);
    keys(&fx, "<Esc><Esc>");

    arena_reset(fx.frame);
    TEST_ASSERT(run_ex(&fx, "set completion_min_chars 1") == STATUS_OK);
    TEST_ASSERT(run_ex(&fx, "set completion_delay 0") == STATUS_OK);
    keys(&fx, "o");
    keys(&fx, "f");
    TEST_ASSERT(comp_tick(fx.ws, fx.now) == STATUS_OK);
    TEST_ASSERT(fx.ws->comp.open);
    keys(&fx, "<Esc><Esc>");

    TEST_ASSERT(run_ex(&fx, "set noauto_completion") == STATUS_OK);
    keys(&fx, "ofo");
    TEST_ASSERT(comp_timeout_ms(fx.ws, fx.now) < 0);
    TEST_ASSERT(comp_tick(fx.ws, fx.now + FX_SECOND_NS) == STATUS_OK);
    TEST_ASSERT(!fx.ws->comp.open);
    keys(&fx, "<C-x>");
    TEST_ASSERT(fx.ws->comp.open);
    keys(&fx, "<Esc><Esc>");
    TEST_ASSERT(run_ex(&fx, "set completion_delay 99999") != STATUS_OK);
    TEST_ASSERT(run_ex(&fx, "set completion_min_chars x") != STATUS_OK);
    fx_destroy(&fx);
}

static void test_typing_moves_the_deadline_and_narrows(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "foobar\nfooqux\n");
    end_cursor(&fx);
    keys(&fx, "ofoo");
    TEST_ASSERT(comp_tick(fx.ws, fx.now + FX_SECOND_NS) == STATUS_OK);
    TEST_ASSERT(fx.ws->comp.open);
    TEST_ASSERT(has_label(&fx, "foobar") && has_label(&fx, "fooqux"));
    keys(&fx, "q");
    TEST_ASSERT(fx.ws->comp.open);
    TEST_ASSERT(has_label(&fx, "fooqux") && !has_label(&fx, "foobar"));
    keys(&fx, "z");
    TEST_ASSERT(!fx.ws->comp.open);
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_escape_closes_the_popup_before_leaving_insert(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "foobar\n");
    end_cursor(&fx);
    keys(&fx, "ofoo<C-x>");
    TEST_ASSERT(fx.ws->comp.open);
    keys(&fx, "<Esc>");
    TEST_ASSERT(!fx.ws->comp.open);
    TEST_ASSERT(fx.ws->modal.mode == MODE_INSERT);
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    fx_destroy(&fx);
}

static void test_navigation_and_enter_accept(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "foobar\nfoobaz\n");
    end_cursor(&fx);
    keys(&fx, "ofoob<C-x>");
    TEST_ASSERT(comp_match_count(&fx.ws->comp) == 2U);
    ByteSlice first = top_label(&fx);
    keys(&fx, "<C-n>");
    TEST_ASSERT(fx.ws->comp.selected == 1U);
    TEST_ASSERT(!slice_eq(first, top_label(&fx)));
    keys(&fx, "<C-p>");
    TEST_ASSERT(fx.ws->comp.selected == 0U);
    keys(&fx, "<Down>");
    TEST_ASSERT(fx.ws->comp.selected == 1U);
    keys(&fx, "<CR>");
    TEST_ASSERT(!fx.ws->comp.open);
    const Buffer* buf = fx_buf_c(&fx);
    uint64_t total = buffer_total_bytes(buf);
    TEST_ASSERT(total == strlen("foobar\nfoobaz\n\nfoobaz"));
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_acceptance_at_every_cursor_is_one_undo(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "conftest\n\n\n");
    FX_SET(&fx, 0, sel_point(9), sel_point(10));
    keys(&fx, "iconf");
    FX_TEXT(&fx, "conftest\nconf\nconf\n");
    keys(&fx, "<C-x>");
    TEST_ASSERT(fx.ws->comp.open);
    keys(&fx, "<Tab>");
    FX_TEXT(&fx, "conftest\nconftest\nconftest\n");
    keys(&fx, "<Esc>");
    keys(&fx, "u");
    FX_TEXT(&fx, "conftest\n\n\n");
    fx_destroy(&fx);
}

static void test_cmdline_popup_filters_accepts_and_executes(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "hello\n");
    keys(&fx, ":");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(!ex_popup_visible(fx.ws));
    keys(&fx, "wri");
    TEST_ASSERT(ex_popup_visible(fx.ws));
    uint32_t wide = fx.ws->prompt.cand_count;
    TEST_ASSERT(wide >= 1U);
    keys(&fx, "t");
    TEST_ASSERT(ex_popup_visible(fx.ws));
    TEST_ASSERT(fx.ws->prompt.cand_count <= wide);
    keys(&fx, "<BS><BS><BS><BS>");
    TEST_ASSERT(!ex_popup_visible(fx.ws));
    keys(&fx, "w");
    TEST_ASSERT(ex_popup_visible(fx.ws));
    TEST_ASSERT(fx.ws->prompt.cand_count > 1U);
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(!ex_popup_visible(fx.ws));
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);

    keys(&fx, ":se<C-n>");
    TEST_ASSERT(fx.ws->prompt.completing);
    uint64_t typed = byte_buffer_length(fx.ws->prompt.text);
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(byte_buffer_length(fx.ws->prompt.text) >= typed);
    TEST_ASSERT(!ex_popup_visible(fx.ws));
    keys(&fx, "<Esc>");

    keys(&fx, ":set auto_pairs t<Tab>");
    TEST_ASSERT(byte_buffer_length(fx.ws->prompt.text) > 0);
    keys(&fx, "<Esc><Esc>");
    keys(&fx, ":set noauto_completion<CR>");
    TEST_ASSERT(!fx.ws->options.auto_completion);
    keys(&fx, ":se");
    TEST_ASSERT(!ex_popup_visible(fx.ws));
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

static void test_cmdline_popup_second_enter_executes(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "hello\n");
    keys(&fx, ":noauto_pa");
    keys(&fx, "<Esc>");
    keys(&fx, ":set noauto_p<C-n><CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(fx.ws->options.auto_pairs == false);
    keys(&fx, "<Esc>");
    keys(&fx, ":set auto_pairs<CR>");
    TEST_ASSERT(fx.ws->options.auto_pairs);
    keys(&fx, ":set noauto_p<C-n><CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(fx.ws->options.auto_pairs);
    keys(&fx, "<CR>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!fx.ws->options.auto_pairs);
    fx_destroy(&fx);
}

static void test_search_prompt_has_no_popup(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "hello\n");
    keys(&fx, "/he");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(!ex_popup_visible(fx.ws));
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

int main(void) {
    static const TestCase cases[] = {
        { "word_index_property", test_word_index_equals_rebuild_under_random_edits },
        { "word_source_buffers", test_word_source_all_buffers_and_prefix_exclusion },
        { "current_buffer_wins", test_current_buffer_wins_between_equal_words },
        { "path_token", test_path_token_recognition },
        { "path_completion", test_path_completion_relative_dirs_and_hidden },
        { "path_home", test_path_completion_home_and_hidden_on_dot },
        { "ranking_across_sources", test_ranking_and_merging_across_sources },
        { "auto_open_timing", test_auto_open_after_idle_delay_and_min_chars },
        { "typing_narrows", test_typing_moves_the_deadline_and_narrows },
        { "escape_semantics", test_escape_closes_the_popup_before_leaving_insert },
        { "navigation_accept", test_navigation_and_enter_accept },
        { "multi_cursor_accept", test_acceptance_at_every_cursor_is_one_undo },
        { "cmdline_popup", test_cmdline_popup_filters_accepts_and_executes },
        { "cmdline_second_enter", test_cmdline_popup_second_enter_executes },
        { "search_prompt_no_popup", test_search_prompt_has_no_popup },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
