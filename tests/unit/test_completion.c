/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-29
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "comp_paths.h"
#include "comp_types.h"
#include "complete.h"
#include "editor.h"
#include "ex.h"
#include "words.h"
#include "workspace_internal.h"
#include "selection/selection.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/**
 * execute one ex command after clearing transient command storage.
 *
 * @param fx initialized editor fixture receiving the command.
 * @param line nul-terminated command text used only at this test boundary.
 * @return command execution status.
 */
static ExecStatus run_ex(Fx* fx, const char* line) {
    arena_reset(fx->frame);
    return ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line));
}

/**
 * initialize an editor fixture with completion enabled and pairing disabled.
 *
 * @param fx destination fixture.
 * @param text initial buffer contents.
 */
static void comp_fx(Fx* fx, const char* text) {
    fx_init(fx, text);
    fx->ws->options.auto_completion = true;
    fx->ws->options.auto_pairs = false;
}

/**
 * report whether the current popup contains a matching label.
 *
 * @param fx fixture whose completion popup is inspected.
 * @param label nul-terminated label to find.
 * @return true when a popup item has the requested label.
 */
[[nodiscard]] static bool has_label(const Fx* fx, const char* label) {
    const CompMatch* matches = comp_matches(&fx->ws->comp);
    const CompItem* items = comp_items(&fx->ws->comp);
    for (u64 index = 0; index < comp_match_count(&fx->ws->comp); index += 1U) {
        const CompItem* item = &items[matches[index].item];
        if (slice_eq(
                comp_string(&fx->ws->comp, item->label_off, item->label_len), slice_from_cstr(label)
            )) {
            return true;
        }
    }
    return false;
}

/**
 * return the selected completion item's label.
 *
 * @param fx fixture with a non-empty completion popup.
 * @return borrowed label slice owned by the completion state.
 */
[[nodiscard]] static ByteSlice top_label(const Fx* fx) {
    const CompMatch* matches = comp_matches(&fx->ws->comp);
    const CompItem* items = comp_items(&fx->ws->comp);
    const CompItem* it = &items[matches[fx->ws->comp.selected].item];
    return comp_string(&fx->ws->comp, it->label_off, it->label_len);
}

/**
 * move the fixture's primary cursor to the end of its buffer.
 *
 * @param fx initialized fixture to update.
 */
static void end_cursor(Fx* fx) {
    FX_SET(fx, 0, sel_point(buffer_total_bytes(fx_buf_c(fx))));
}

typedef struct {
    char dir[256];
    char home[300];
} Tmp;

/**
 * write all supplied text to a fixture file.
 *
 * @param path nul-terminated destination path.
 * @param text nul-terminated file contents.
 */
static void write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    const usize length = strlen(text);
    const usize written = fwrite(text, 1U, length, f);
    const i32 close_status = static_cast(i32, fclose(f));
    TEST_ASSERT(written == length);
    TEST_ASSERT(close_status == 0);
}

/**
 * create an isolated directory tree for path completion tests.
 *
 * @param temp destination paths, valid until tmp_destroy.
 */
static void tmp_init(Tmp* temp) {
    char tmpl[] = "/tmp/novus_comp_XXXXXX";
    TEST_ASSERT(mkdtemp(tmpl) != nullptr);
    test_fmt(temp->dir, sizeof(temp->dir), "%s", tmpl);
    char cmd[600];
    test_fmt(
        cmd, sizeof(cmd),
        "mkdir -p '%s/sub' '%s/home/proj' && touch '%s/apple.txt' "
        "'%s/avocado.c' '%s/.hid' '%s/sub/inner.rs' '%s/home/proj/main.c'",
        temp->dir, temp->dir, temp->dir, temp->dir, temp->dir, temp->dir, temp->dir
    );
    TEST_ASSERT(system(cmd) == 0);
    test_fmt(temp->home, sizeof(temp->home), "%s/home", temp->dir);
}

/**
 * remove the isolated directory tree created for a fixture.
 *
 * @param temp initialized fixture paths.
 */
static void tmp_destroy(const Tmp* temp) {
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", temp->dir);
    TEST_ASSERT(system(cmd) == 0);
}

/**
 * open a named fixture file and disable unrelated view options.
 *
 * @param fx initialized editor fixture to update.
 * @param temp fixture directory containing the file.
 * @param name relative file name beneath the fixture directory.
 */
static void open_file(Fx* fx, const Tmp* temp, const char* name) {
    char path[400];
    test_fmt(path, sizeof(path), "%s/%s", temp->dir, name);
    write_file(path, "");
    char line[500];
    test_fmt(line, sizeof(line), "e %s", path);
    arena_reset(fx->frame);
    TEST_ASSERT(ex_exec_line(fx->ws, fx->frame, slice_from_cstr(line)) == STATUS_OK);
    fx_view(fx)->cfg.show_line_numbers = false;
    fx_view(fx)->cfg.wordwrap = false;
}

/**
 * advance the deterministic edit sequence generator.
 *
 * @param state generator state updated in place.
 * @return next pseudo-random value.
 */
[[nodiscard]] static u32 rng_next(u32* state) {
    u32 value = *state;
    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    *state = value;
    return value;
}

/**
 * compare the maintained word index with a freshly rebuilt index.
 *
 * @param fx fixture whose current buffer and word index are inspected.
 */
static void expect_index_matches_rebuild(Fx* fx) {
    BufferSlot* slot = fx_slot(fx);
    if (!slot->words.valid || slot->words.total != buffer_total_bytes(slot->buf)) {
        return;
    }
    WordIndex fresh = { 0 };
    words_init(&fresh, test_allocator());
    TEST_ASSERT(words_rebuild(&fresh, slot->buf) == STATUS_OK);
    TEST_ASSERT(words_count(&fresh) == words_count(&slot->words));
    for (u64 index = 0; index < words_count(&fresh); index += 1U) {
        TEST_ASSERT(words_items(&fresh)[index].start == words_items(&slot->words)[index].start);
        TEST_ASSERT(words_items(&fresh)[index].len == words_items(&slot->words)[index].len);
        TEST_ASSERT(words_items(&fresh)[index].hash == words_items(&slot->words)[index].hash);
    }
    words_destroy(&fresh);
}

/**
 * verify the word index matches a full rebuild across deterministic edits.
 */
static void test_word_index_matches(void) {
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
    u32 state = 0x9e3779b9U;
    Fx fx = { 0 };
    fx_init(&fx, "alpha beta\ngamma_delta eps\n\nzeta");
    for (u32 round = 0; round < 400U; round += 1U) {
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

/**
 * verify word completion searches buffers without suggesting the prefix.
 */
static void test_word_sources(void) {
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

/**
 * verify current-buffer words rank ahead of equal words in other buffers.
 */
static void test_current_wins(void) {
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

/**
 * verify path-token recognition and exclusion for ordinary text.
 */
static void test_path_token(void) {
    u32 len = 0;
    u32 back = 0;
    TEST_ASSERT(comp_path_token(slice_from_cstr("cat ./sub/in"), &len, &back));
    TEST_ASSERT(len == 8U && back == 2U);
    TEST_ASSERT(comp_path_token(slice_from_cstr("x ~/"), &len, &back));
    TEST_ASSERT(len == 2U && back == 0U);
    TEST_ASSERT(comp_path_token(slice_from_cstr("../a"), &len, &back));
    TEST_ASSERT(!comp_path_token(slice_from_cstr("plain word"), &len, &back));
    TEST_ASSERT(!comp_path_token(slice_from_cstr("// comment"), &len, &back));
    TEST_ASSERT(!comp_path_token(slice_from_cstr(""), &len, &back));
}

/**
 * verify relative path completion, directory traversal, and hidden filtering.
 */
static void test_path_completion(void) {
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

/**
 * verify home expansion and hidden entries after an explicit dot prefix.
 */
static void test_home_completion(void) {
    Tmp t = { 0 };
    tmp_init(&t);
    char* old_home = getenv("HOME");
    const bool had_home = old_home != nullptr;
    char saved[512] = { 0 };
    if (had_home) {
        TEST_ASSERT(strlen(old_home) < sizeof(saved));
        test_fmt(saved, sizeof(saved), "%s", old_home);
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
    if (had_home) {
        TEST_ASSERT(setenv("HOME", saved, 1) == 0);
    } else {
        TEST_ASSERT(unsetenv("HOME") == 0);
    }
    tmp_destroy(&t);
}

/**
 * append one synthetic LSP item for completion ranking tests.
 *
 * @param fx fixture owning the completion state.
 * @param label nul-terminated completion label.
 * @param back replacement distance before the cursor.
 */
static void push_lsp_item(Fx* fx, const char* label, u32 back) {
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
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &comp->items) == STATUS_OK);
    }
    TEST_ASSERT(
        byte_buffer_append(
            comp->items, slice_from_parts(reinterpret_cast(const u8*, &it), sizeof(it))
        )
        == STATUS_OK
    );
}

/**
 * verify completion ranking merges local and LSP sources without duplicates.
 */
static void test_ranking_merge(void) {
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
    u32 word_word = 0;
    u32 lsp_word = 0;
    for (u64 index = 0; index < comp_match_count(&fx.ws->comp); index += 1U) {
        const CompItem* item = &items[matches[index].item];
        ByteSlice label = comp_string(&fx.ws->comp, item->label_off, item->label_len);
        if (slice_eq(label, slice_from_cstr("fooWord"))) {
            if (item->source == COMP_SRC_WORD) {
                word_word += 1U;
            }
            if (item->source == COMP_SRC_LSP) {
                lsp_word += 1U;
            }
        }
    }
    TEST_ASSERT(lsp_word == 1U && word_word <= 1U);
    TEST_ASSERT(has_label(&fx, "foo_server") && has_label(&fx, "foo_helper"));
    for (u64 index = 1; index < comp_match_count(&fx.ws->comp); index += 1U) {
        TEST_ASSERT(matches[index - 1U].score >= matches[index].score);
        if (matches[index - 1U].score == matches[index].score) {
            TEST_ASSERT(
                items[matches[index - 1U].item].source <= items[matches[index].item].source
            );
        }
    }
    const CompItem* best = &items[matches[0].item];
    TEST_ASSERT(best->source == COMP_SRC_LSP || best->source == COMP_SRC_WORD);
    keys(&fx, "<Esc><Esc>");
    fx_destroy(&fx);
}

/**
 * verify completion idle timing, minimum characters, and disabled behavior.
 */
static void test_auto_open_timing(void) {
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
    i32 wait = comp_timeout_ms(fx.ws, fx.now);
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

/**
 * verify new typing moves the deadline and narrows visible matches.
 */
static void test_typing_narrows(void) {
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

/**
 * verify escape closes completion before leaving insert mode.
 */
static void test_escape_semantics(void) {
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

/**
 * verify completion navigation and enter acceptance.
 */
static void test_navigation_accept(void) {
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
    u64 total = buffer_total_bytes(buf);
    TEST_ASSERT(total == strlen("foobar\nfoobaz\n\nfoobaz"));
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

/**
 * verify completion accepts at every cursor and remains one undo step.
 */
static void test_multi_cursor_undo(void) {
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

/**
 * verify command-line completion filtering, acceptance, and execution.
 */
static void test_cmdline_popup(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "hello\n");
    keys(&fx, ":");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(!ex_popup_visible(fx.ws));
    keys(&fx, "wri");
    TEST_ASSERT(ex_popup_visible(fx.ws));
    u32 wide = fx.ws->prompt.cand_count;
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
    u64 typed = byte_buffer_length(fx.ws->prompt.text);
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

/**
 * verify a second enter executes the accepted command-line completion.
 */
static void test_cmdline_second_enter(void) {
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

/**
 * verify search prompts do not display command completion.
 */
static void test_search_no_popup(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "hello\n");
    keys(&fx, "/he");
    TEST_ASSERT(fx.ws->modal.mode == MODE_COMMAND);
    TEST_ASSERT(!ex_popup_visible(fx.ws));
    keys(&fx, "<Esc>");
    fx_destroy(&fx);
}

/**
 * run the registered completion tests.
 *
 * @return zero when all registered tests pass.
 */
int main(void) {
    static const TestCase cases[] = {
        { "word_index_property", test_word_index_matches },
        { "word_source_buffers", test_word_sources },
        { "current_buffer_wins", test_current_wins },
        { "path_token", test_path_token },
        { "path_completion", test_path_completion },
        { "path_home", test_home_completion },
        { "ranking_across_sources", test_ranking_merge },
        { "auto_open_timing", test_auto_open_timing },
        { "typing_narrows", test_typing_narrows },
        { "escape_semantics", test_escape_semantics },
        { "navigation_accept", test_navigation_accept },
        { "multi_cursor_accept", test_multi_cursor_undo },
        { "cmdline_popup", test_cmdline_popup },
        { "cmdline_second_enter", test_cmdline_second_enter },
        { "search_prompt_no_popup", test_search_no_popup },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
