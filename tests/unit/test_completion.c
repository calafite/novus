/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2027-01-01
 */
#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "comp_paths.h"
#include "comp_accept.h"
#include "comp_types.h"
#include "complete.h"
#include "snippet.h"
#include "snippet_text.h"
#include "editor.h"
#include "ex.h"
#include "words.h"
#include "workspace_internal.h"
#include "selection/selection.h"
#include "editor_test_util.h"
#include "fault_allocator.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static constexpr u64 WORDS_OOM_POINTS = 256U;
static constexpr u64 COMP_OOM_POINTS = 200U;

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

/**
 * return an empty provider used to make C-owned snippet definitions.
 *
 * @param context unused provider context.
 * @param token unused provider token.
 * @param out unused expansion output.
 * @return success status.
 */
static ExecStatus snippet_empty(void* context, u32 token, SnipExpansion* out) {
    static_cast(void, context);
    static_cast(void, token);
    static_cast(void, out);
    return STATUS_OK;
}

/**
 * register one global test snippet in the fixture workspace.
 *
 * @param fx active editor fixture.
 * @param name snippet label.
 */
static void register_snippet(Fx* fx, const char* name) {
    SnipSpec spec = {
        .name = slice_from_cstr(name),
        .detail = SLICE_LIT("test snippet"),
        .token = 3U,
        .expand = snippet_empty,
    };
    u32 id = 0U;
    u32 old_token = 0U;
    TEST_ASSERT(snip_reg_put(fx->ws->snippets, &spec, &id, &old_token) == STATUS_OK);
}

/**
 * compare the current workspace message with one expected string.
 *
 * @param workspace workspace carrying the message log.
 * @param expected expected null-terminated message.
 * @return true when the message bytes match.
 */
static bool msg_is(const Workspace* workspace, const char* expected) {
    ByteSlice actual =
        slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len);
    return slice_eq(actual, slice_from_cstr(expected));
}

typedef struct {
    Fx* fx;
    ByteSlice text;
    u64 cursor;
    u32 calls;
    bool edit_buffer;
    bool close_buffer;
    bool reload_buffer;
    bool reuse_buffer;
    ByteSlice path;
    u64 revision;
    bool reused_slot;
    bool matched_revision;
    bool matched_selection;
    ExecStatus failure;
} SnipTestState;

/**
 * fill provider-owned output and optionally mutate or close the focused buffer.
 *
 * @param context pointer to a SnipTestState.
 * @param token unused provider token.
 * @param out caller-owned expansion buffer and cursor destination.
 * @return success status or the first mutation or append error.
 */
static ExecStatus snippet_expand(void* context, u32 token, SnipExpansion* out) {
    static_cast(void, token);
    SnipTestState* state = static_cast(SnipTestState*, context);
    state->calls += 1U;
    if (state->failure != STATUS_OK) {
        ws_set_message(state->fx->ws, "provider: expansion rejected");
        return state->failure;
    }
    if (state->edit_buffer) {
        ExecStatus status = buffer_apply_edit(
            fx_buf(state->fx),
            (BufferApplySpec){ .offset = 0U, .delete_length = 0U, .text = SLICE_LIT("!") }, nullptr
        );
        if (status != STATUS_OK) {
            return status;
        }
    }
    if (state->close_buffer) {
        BufferId id = session_focused_view(state->fx->ws->session)->buffer;
        ExecStatus status = ws_close_buffer(state->fx->ws, id, true);
        if (status != STATUS_OK) {
            return status;
        }
    }
    if (state->reload_buffer) {
        BufferId id = session_focused_view(state->fx->ws->session)->buffer;
        ExecStatus status = ws_reload_buffer(state->fx->ws, id, state->fx->frame, true);
        if (status != STATUS_OK) {
            return status;
        }
        FX_SET(state->fx, 0U, sel_point(2U));
        state->matched_revision = buffer_edit_rev(fx_buf(state->fx)) == state->revision;
        state->matched_selection = sel_set_primary(fx_view(state->fx)->sel).head == 2U;
    }
    if (state->reuse_buffer) {
        BufferId previous = session_focused_view(state->fx->ws->session)->buffer;
        ExecStatus status = ws_close_buffer(state->fx->ws, previous, true);
        if (status != STATUS_OK) {
            return status;
        }
        BufferId id = BUFFER_NULL;
        status = ws_open_file(state->fx->ws, state->fx->frame, state->path, &id);
        if (status != STATUS_OK) {
            return status;
        }
        state->reused_slot = buffer_id_eq(id, previous);
        status = ws_show_opened(state->fx->ws, session_focus(state->fx->ws->session), id);
        if (status != STATUS_OK) {
            return status;
        }
        FX_SET(state->fx, 0U, sel_point(2U));
        state->matched_revision = buffer_edit_rev(fx_buf(state->fx)) == state->revision;
        state->matched_selection = sel_set_primary(fx_view(state->fx)->sel).head == 2U;
    }
    out->cursor = state->cursor;
    return byte_buffer_append(out->text, state->text);
}

/**
 * register one stateful test provider and capture its stable definition id.
 *
 * @param fx active editor fixture.
 * @param name snippet label.
 * @param state provider state that outlives acceptance.
 * @return stable snippet definition id.
 */
static u32 register_stateful_snippet(Fx* fx, const char* name, SnipTestState* state) {
    SnipSpec spec = {
        .name = slice_from_cstr(name),
        .owner = 5U,
        .token = 1U,
        .expand = snippet_expand,
        .context = state,
    };
    u32 id = 0U;
    u32 old_token = 0U;
    TEST_ASSERT(snip_reg_put(fx->ws->snippets, &spec, &id, &old_token) == STATUS_OK);
    return id;
}

/**
 * open a manually requested snippet popup in insert mode.
 *
 * @param fx active editor fixture with a cursor after @ and its name.
 * @param state provider state for the registered definition.
 * @param name snippet name.
 */
static void open_snippet(Fx* fx, SnipTestState* state, const char* name) {
    fx->ws->modal.mode = MODE_INSERT;
    register_stateful_snippet(fx, name, state);
    TEST_ASSERT(comp_open(fx->ws, true) == STATUS_OK);
    TEST_ASSERT(fx->ws->comp.open);
    TEST_ASSERT(comp_snippet_selected(fx->ws));
}

/**
 * verify the at trigger opens only outside identifier words and matches prefixes.
 */
static void test_snippet_trigger(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "");
    register_snippet(&fx, "header");
    keys(&fx, "i@");
    TEST_ASSERT(fx.ws->comp.open);
    TEST_ASSERT(has_label(&fx, "header"));
    keys(&fx, "hea");
    TEST_ASSERT(fx.ws->comp.open && has_label(&fx, "header"));
    keys(&fx, "zzz");
    TEST_ASSERT(!fx.ws->comp.open);
    fx_destroy(&fx);
}

/**
 * verify snippet names match only a byte prefix of the typed name.
 */
static void test_snippet_prefix_filter(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "");
    register_snippet(&fx, "header");
    keys(&fx, "i@hdr");
    TEST_ASSERT(!fx.ws->comp.open || !has_label(&fx, "header"));
    keys(&fx, "<Esc>");
    keys(&fx, "i@e");
    TEST_ASSERT(!fx.ws->comp.open || !has_label(&fx, "header"));
    fx_destroy(&fx);
}

/**
 * verify a matching snippet outranks a word that matches the same prefix.
 */
static void test_snippet_ranks_first(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "header_size\n");
    end_cursor(&fx);
    register_snippet(&fx, "headers");
    keys(&fx, "i@hea<C-x>");
    TEST_ASSERT(has_label(&fx, "header_size"));
    TEST_ASSERT(comp_snippet_selected(fx.ws));
    fx_destroy(&fx);
}

/**
 * verify words join a popup opened by the trigger after the usual pause.
 */
static void test_snippet_words_join(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "header_size\n");
    end_cursor(&fx);
    register_snippet(&fx, "headers");
    keys(&fx, "i@hea");
    TEST_ASSERT(fx.ws->comp.open && !has_label(&fx, "header_size"));
    TEST_ASSERT(comp_tick(fx.ws, fx.now + FX_SECOND_NS) == STATUS_OK);
    TEST_ASSERT(has_label(&fx, "header_size") && has_label(&fx, "headers"));
    TEST_ASSERT(comp_timeout_ms(fx.ws, fx.now + FX_SECOND_NS) < 0);
    fx_destroy(&fx);
}

/**
 * verify a host-like at sign does not trigger snippet completion.
 */
static void test_snippet_word_boundary(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "walter");
    register_snippet(&fx, "host");
    keys(&fx, "A@host");
    TEST_ASSERT(!fx.ws->comp.open);
    fx_destroy(&fx);
}

/**
 * verify disabled auto completion still allows a manual snippet request.
 */
static void test_snippet_manual(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "");
    register_snippet(&fx, "header");
    fx.ws->options.auto_completion = false;
    keys(&fx, "i@");
    TEST_ASSERT(!fx.ws->comp.open);
    keys(&fx, "<C-x>");
    TEST_ASSERT(fx.ws->comp.open && has_label(&fx, "header"));
    fx_destroy(&fx);
}

/**
 * verify snippet candidates survive deletion regather and late LSP completion.
 */
static void test_snippet_regather(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "");
    SnipTestState state = { .fx = &fx, .text = SLICE_LIT("done"), .cursor = 4U };
    register_stateful_snippet(&fx, "header", &state);
    keys(&fx, "i@header");
    TEST_ASSERT(fx.ws->comp.open && has_label(&fx, "header"));
    TEST_ASSERT(comp_open(fx.ws, true) == STATUS_OK);
    TEST_ASSERT(fx.ws->comp.open && has_label(&fx, "header"));
    keys(&fx, "<BS>");
    TEST_ASSERT(fx.ws->comp.open && has_label(&fx, "header"));
    keys(&fx, "r");
    TEST_ASSERT(fx.ws->comp.open && has_label(&fx, "header"));
    EditCtx edit = editor_focus(fx.ws);
    CompCursor cursor = { 0 };
    TEST_ASSERT(comp_cursor(&edit, &cursor) == STATUS_OK);
    TEST_ASSERT(comp_lsp_begin(fx.ws, &cursor) == STATUS_OK);
    TEST_ASSERT(comp_lsp_finish(fx.ws, false) == STATUS_OK);
    TEST_ASSERT(fx.ws->comp.open && has_label(&fx, "header"));
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    FX_TEXT(&fx, "done");
    fx_destroy(&fx);
}

/**
 * verify acceptance after shortening keeps the request replacement base.
 */
static void test_snip_shortened(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "");
    SnipTestState state = { .fx = &fx, .text = SLICE_LIT("done"), .cursor = 4U };
    register_stateful_snippet(&fx, "header", &state);
    keys(&fx, "i@header");
    TEST_ASSERT(comp_open(fx.ws, true) == STATUS_OK);
    keys(&fx, "<BS>");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    FX_TEXT(&fx, "done");
    fx_destroy(&fx);
}

/**
 * verify enter closes a selected snippet popup and inserts a normal newline.
 */
static void test_snippet_enter_newline(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "");
    register_snippet(&fx, "header");
    keys(&fx, "i@<CR>");
    TEST_ASSERT(!fx.ws->comp.open);
    expect_text_at(__LINE__, fx_buf(&fx), "@\n");
    fx_destroy(&fx);
}

/**
 * verify one expansion indents each cursor and preserves the marked cursor on undo.
 */
static void test_snippet_multi_accept(void) {
    Fx fx = { 0 };
    fx_init(&fx, "  @x\n\t@x");
    FX_SET(&fx, 0U, sel_point(4U), sel_point(8U));
    SnipTestState state = { .fx = &fx, .text = SLICE_LIT("A\nB"), .cursor = 2U };
    open_snippet(&fx, &state, "x");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    FX_TEXT(&fx, "  A\n  B\n\tA\n\tB");
    TEST_ASSERT(state.calls == 1U);
    TEST_ASSERT(sel_set_count(fx_view(&fx)->sel) == 2U);
    TEST_ASSERT(sel_set_items(fx_view(&fx)->sel)[0].head == 6U);
    TEST_ASSERT(sel_set_items(fx_view(&fx)->sel)[1].head == 12U);
    keys(&fx, "<Esc>u");
    FX_TEXT(&fx, "  @x\n\t@x");
    fx_destroy(&fx);
}

/**
 * verify a secondary cursor with different text cannot replace that text.
 */
static void test_snippet_secondary_text(void) {
    Fx fx = { 0 };
    fx_init(&fx, "@x\nab");
    FX_SET(&fx, 0U, sel_point(2U), sel_point(5U));
    SnipTestState state = { .fx = &fx, .text = SLICE_LIT("done"), .cursor = 4U };
    open_snippet(&fx, &state, "x");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    FX_TEXT(&fx, "@x\nab");
    TEST_ASSERT(state.calls == 0U);
    TEST_ASSERT(msg_is(fx.ws, "snippet: every cursor must follow the same trigger"));
    fx_destroy(&fx);
}

/**
 * verify CRLF save bytes are generated from LF-normalized buffer text.
 */
static void test_snippet_crlf_save(void) {
    Fx fx = { 0 };
    fx_init(&fx, "@x");
    FX_SET(&fx, 0U, sel_point(2U));
    SnipTestState state = { .fx = &fx, .text = SLICE_LIT("A\nB"), .cursor = 3U };
    open_snippet(&fx, &state, "x");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    buffer_set_crlf(fx_buf(&fx), true);
    char path[] = "/tmp/novus_snippet_save_XXXXXX";
    i32 descriptor = static_cast(i32, mkstemp(path));
    TEST_ASSERT(descriptor >= 0);
    TEST_ASSERT(close(descriptor) == 0);
    TEST_ASSERT(buffer_set_path(fx_buf(&fx), slice_from_cstr(path)) == STATUS_OK);
    TEST_ASSERT(buffer_save(fx_buf(&fx), fx.frame, slice_empty(), true) == STATUS_OK);
    FILE* file = fopen(path, "rb");
    TEST_ASSERT(file != nullptr);
    u8 bytes[8] = { 0U };
    usize length = fread(bytes, 1U, sizeof(bytes), file);
    TEST_ASSERT(fclose(file) == 0);
    TEST_ASSERT(length == 4U);
    TEST_ASSERT(memcmp(bytes, "A\r\nB", 4U) == 0);
    TEST_ASSERT(unlink(path) == 0);
    fx_destroy(&fx);
}

/**
 * verify Tab accepts the selected snippet through the popup key route.
 */
static void test_snippet_tab_accept(void) {
    Fx fx = { 0 };
    fx_init(&fx, "@x");
    FX_SET(&fx, 0U, sel_point(2U));
    SnipTestState state = { .fx = &fx, .text = SLICE_LIT("done"), .cursor = 4U };
    open_snippet(&fx, &state, "x");
    keys(&fx, "<Tab>");
    FX_TEXT(&fx, "done");
    TEST_ASSERT(state.calls == 1U && !fx.ws->comp.open);
    fx_destroy(&fx);
}

/**
 * verify accepted text joins the open insert undo group with its trigger.
 */
static void test_snippet_undo(void) {
    Fx fx = { 0 };
    comp_fx(&fx, "");
    SnipTestState state = { .fx = &fx, .text = SLICE_LIT("expanded"), .cursor = 8U };
    register_stateful_snippet(&fx, "x", &state);
    keys(&fx, "i@x<Tab>");
    FX_TEXT(&fx, "expanded");
    TEST_ASSERT(state.calls == 1U);
    keys(&fx, "<Esc>u");
    FX_TEXT(&fx, "");
    fx_destroy(&fx);
}

/**
 * verify invalid provider output leaves completion text unapplied and reports an error.
 */
static void test_snippet_invalid_output(void) {
    Fx fx = { 0 };
    fx_init(&fx, "@x");
    FX_SET(&fx, 0U, sel_point(2U));
    const u8 invalid[] = { 'a', 0U, 'b' };
    SnipTestState state = {
        .fx = &fx,
        .text = slice_from_parts(invalid, sizeof(invalid)),
        .cursor = 1U,
    };
    open_snippet(&fx, &state, "x");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    FX_TEXT(&fx, "@x");
    TEST_ASSERT(msg_is(fx.ws, "snippet: expansion is invalid or too large"));
    fx_destroy(&fx);
}

/**
 * verify the aggregate expansion limit rejects all edits before buffer mutation.
 */
static void test_snippet_total_limit(void) {
    Fx fx = { 0 };
    ByteBuffer* large = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), SNIP_EXPANSION_MAX, &large) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(large, SNIP_EXPANSION_MAX) == STATUS_OK);
    memset(byte_buffer_mutable_data(large), 'a', SNIP_EXPANSION_MAX);
    char initial[52];
    for (u32 index = 0U; index < 17U; index += 1U) {
        initial[index * 3U] = '@';
        initial[index * 3U + 1U] = 'x';
        initial[index * 3U + 2U] = '\n';
    }
    initial[51] = '\0';
    fx_init(&fx, initial);
    SelectionSet* selections = fx_view(&fx)->sel;
    sel_set_clear(selections);
    for (u32 index = 0U; index < 17U; index += 1U) {
        TEST_ASSERT(
            sel_set_push(selections, sel_point(static_cast(u64, index) * 3U + 2U)) == STATUS_OK
        );
    }
    TEST_ASSERT(goal_cols_reset(&fx_view(&fx)->goals, 17U) == STATUS_OK);
    u64 revision = buffer_edit_rev(fx_buf(&fx));
    SnipTestState state = {
        .fx = &fx,
        .text = byte_buffer_slice(large),
        .cursor = SNIP_EXPANSION_MAX,
    };
    open_snippet(&fx, &state, "x");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    TEST_ASSERT(buffer_edit_rev(fx_buf(&fx)) == revision);
    TEST_ASSERT(msg_is(fx.ws, "snippet: expansion is invalid or too large"));
    TEST_ASSERT(buffer_total_bytes(fx_buf(&fx)) == 51U);
    TEST_ASSERT(state.calls == 1U);
    fx_destroy(&fx);
    byte_buffer_destroy(large);
}

/**
 * keep the primary cursor at the mapped location when empty edits collapse.
 */
static void test_empty_cursor_map(void) {
    Fx fx = { 0 };
    fx_init(&fx, "@@ @");
    SelectionSet* selections = fx_view(&fx)->sel;
    sel_set_clear(selections);
    TEST_ASSERT(sel_set_push(selections, sel_point(1U)) == STATUS_OK);
    TEST_ASSERT(sel_set_push(selections, sel_point(2U)) == STATUS_OK);
    TEST_ASSERT(sel_set_push(selections, sel_point(4U)) == STATUS_OK);
    sel_set_set_primary(selections, 1U);
    SnipTestState state = { .fx = &fx, .text = slice_empty(), .cursor = 0U };
    open_snippet(&fx, &state, "x");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    FX_TEXT(&fx, " ");
    TEST_ASSERT(sel_set_primary(fx_view(&fx)->sel).head == 0U);
    fx_destroy(&fx);
}

/**
 * verify provider errors leave the buffer untouched and distinguish OOM propagation.
 */
static void test_snippet_provider_error(void) {
    Fx fx = { 0 };
    fx_init(&fx, "@x");
    FX_SET(&fx, 0U, sel_point(2U));
    SnipTestState state = {
        .fx = &fx,
        .text = SLICE_LIT("ignored"),
        .cursor = 0U,
        .failure = STATUS_ERR_INVALID,
    };
    open_snippet(&fx, &state, "x");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    FX_TEXT(&fx, "@x");
    TEST_ASSERT(msg_is(fx.ws, "provider: expansion rejected"));
    state.failure = STATUS_ERR_OOM;
    TEST_ASSERT(comp_open(fx.ws, true) == STATUS_OK);
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_ERR_OOM);
    FX_TEXT(&fx, "@x");
    fx_destroy(&fx);
}

/**
 * verify provider edits are detected and no snippet replacement follows them.
 */
static void test_snippet_reentrant_edit(void) {
    Fx fx = { 0 };
    fx_init(&fx, "@x");
    FX_SET(&fx, 0U, sel_point(2U));
    SnipTestState state = {
        .fx = &fx,
        .text = SLICE_LIT("expanded"),
        .cursor = 8U,
        .edit_buffer = true,
    };
    open_snippet(&fx, &state, "x");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    FX_TEXT(&fx, "!@x");
    TEST_ASSERT(msg_is(fx.ws, "snippet: the buffer changed during expansion"));
    fx_destroy(&fx);
}

/**
 * verify provider buffer closure is detected without dereferencing stale state.
 */
static void test_snippet_reentrant_close(void) {
    Fx fx = { 0 };
    fx_init(&fx, "@x");
    FX_SET(&fx, 0U, sel_point(2U));
    SnipTestState state = {
        .fx = &fx,
        .text = SLICE_LIT("expanded"),
        .cursor = 8U,
        .close_buffer = true,
    };
    open_snippet(&fx, &state, "x");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    TEST_ASSERT(msg_is(fx.ws, "snippet: the buffer changed during expansion"));
    fx_destroy(&fx);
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
 * reject a provider reload even when revision and selection values match.
 */
static void test_snip_reload(void) {
    Tmp temp = { 0 };
    tmp_init(&temp);
    char path[400];
    test_fmt(path, sizeof(path), "%s/reload.c", temp.dir);
    Fx fx = { 0 };
    comp_fx(&fx, "");
    open_file(&fx, &temp, "reload.c");
    write_file(path, "@x");
    TEST_ASSERT(
        ws_reload_buffer(fx.ws, session_focused_view(fx.ws->session)->buffer, fx.frame, true)
        == STATUS_OK
    );
    FX_SET(&fx, 0U, sel_point(2U));
    SnipTestState state = {
        .fx = &fx,
        .text = SLICE_LIT("expanded"),
        .cursor = 8U,
        .reload_buffer = true,
        .revision = buffer_edit_rev(fx_buf(&fx)),
    };
    open_snippet(&fx, &state, "x");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    FX_TEXT(&fx, "@x");
    TEST_ASSERT(state.matched_revision && state.matched_selection);
    TEST_ASSERT(msg_is(fx.ws, "snippet: the buffer changed during expansion"));
    fx_destroy(&fx);
    tmp_destroy(&temp);
}

/**
 * reject a closed buffer slot reused with matching revision and selections.
 */
static void test_snippet_reentrant_reuse(void) {
    Tmp temp = { 0 };
    tmp_init(&temp);
    char path[400];
    test_fmt(path, sizeof(path), "%s/reuse.c", temp.dir);
    write_file(path, "@x");
    Fx fx = { 0 };
    comp_fx(&fx, "");
    open_file(&fx, &temp, "reuse.c");
    write_file(path, "@x");
    TEST_ASSERT(
        ws_reload_buffer(fx.ws, session_focused_view(fx.ws->session)->buffer, fx.frame, true)
        == STATUS_OK
    );
    FX_SET(&fx, 0U, sel_point(2U));
    SnipTestState state = {
        .fx = &fx,
        .text = SLICE_LIT("expanded"),
        .cursor = 8U,
        .reuse_buffer = true,
        .path = slice_from_cstr(path),
        .revision = buffer_edit_rev(fx_buf(&fx)),
    };
    open_snippet(&fx, &state, "x");
    TEST_ASSERT(comp_accept(fx.ws) == STATUS_OK);
    FX_TEXT(&fx, "@x");
    TEST_ASSERT(state.reused_slot && state.matched_revision && state.matched_selection);
    TEST_ASSERT(msg_is(fx.ws, "snippet: the buffer changed during expansion"));
    fx_destroy(&fx);
    tmp_destroy(&temp);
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

/** checks a word index whose update runs out of memory is never trusted afterwards. */
static void test_words_oom(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Fx fx = { 0 };
    fx_init(&fx, "alpha beta gamma delta");
    keys(&fx, "wd");
    const UndoStep step = {
        .node_id = undo_tree_current(buffer_undo_tree(fx_buf(&fx))),
        .is_inverse = true,
    };

    u64 failures = 1U;
    for (u64 point = 0U; failures > 0U; point += 1U) {
        TEST_ASSERT(point < WORDS_OOM_POINTS);
        WordIndex index = { 0 };
        words_init(&index, fault_allocator_iface(&fault));
        TEST_ASSERT(words_rebuild(&index, fx_buf(&fx)) == STATUS_OK);
        keys(&fx, "u");
        fault_allocator_reset_stats(&fault);
        fault_allocator_arm(&fault, point);
        const ExecStatus status = words_on_steps(&index, fx_buf(&fx), &step, 1U);
        fault_allocator_disarm(&fault);
        failures = fault.total_failures;
        TEST_ASSERT(index.valid == (failures == 0U));
        TEST_ASSERT((status == STATUS_OK) == (failures == 0U));
        words_destroy(&index);
        keys(&fx, "U");
    }
    fx_destroy(&fx);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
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
 * keep snippet matching available inside a path-like directory prefix.
 */
static void test_snippet_path_prefix(void) {
    Tmp temp = { 0 };
    tmp_init(&temp);
    Fx fx = { 0 };
    comp_fx(&fx, "");
    open_file(&fx, &temp, "main.c");
    register_snippet(&fx, "header");
    keys(&fx, "i./sub/@hea");
    TEST_ASSERT(fx.ws->comp.open && has_label(&fx, "header"));
    keys(&fx, "der");
    TEST_ASSERT(fx.ws->comp.open && has_label(&fx, "header"));
    fx_destroy(&fx);
    tmp_destroy(&temp);
}

/**
 * verify deleting the trigger inside a path leaves only path candidates.
 */
static void test_snippet_path_deleted(void) {
    Tmp temp = { 0 };
    tmp_init(&temp);
    Fx fx = { 0 };
    comp_fx(&fx, "");
    open_file(&fx, &temp, "main.c");
    register_snippet(&fx, "header");
    keys(&fx, "i./@");
    TEST_ASSERT(fx.ws->comp.open && has_label(&fx, "header"));
    keys(&fx, "<BS>");
    TEST_ASSERT(!has_label(&fx, "header"));
    keys(&fx, "h");
    TEST_ASSERT(!has_label(&fx, "header"));
    fx_destroy(&fx);
    tmp_destroy(&temp);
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

/** an accepted item to repeat while each allocation in turn fails. */
typedef struct {
    bool snippet;
    const char* before;
    const char* after;
} AcceptCase;

/**
 * accept one completion at two cursors with memory running out after some allocations.
 *
 * @param test completion to accept and the text expected around it.
 * @param point number of allocations that succeed.
 * @return true when the completion ran out of memory.
 */
static bool accept_fails(const AcceptCase* test, u64 point) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Fx fx = { .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    const WsOpenSpec spec = { .rows = FX_ROWS, .cols = FX_COLS };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), fx.frame, spec, &fx.ws) == STATUS_OK);
    fx.ws->options.auto_completion = true;
    const BufferApplySpec fill = { .text = slice_from_cstr("conftest\n\n\n") };
    TEST_ASSERT(buffer_apply_edit(fx_buf(&fx), fill, nullptr) == STATUS_OK);
    keys(&fx, ":vsplit<CR>");
    FX_SET(&fx, 0, sel_point(9), sel_point(10));
    SnipTestState state = { .fx = &fx, .text = SLICE_LIT("A\nB"), .cursor = 3U };
    if (test->snippet) {
        keys(&fx, "i@x");
        open_snippet(&fx, &state, "x");
    } else {
        keys(&fx, "iconf<C-x>");
    }
    TEST_ASSERT(fx.ws->comp.open);
    FX_TEXT(&fx, test->before);

    fault_allocator_arm(&fault, point);
    const ExecStatus status = comp_accept(fx.ws);
    fault_allocator_disarm(&fault);
    const SelectionSet* set = fx_view(&fx)->sel;
    TEST_ASSERT(sel_set_is_normalized(set));
    u8 text[64] = { 0 };
    const u64 length = buffer_total_bytes(fx_buf(&fx));
    TEST_ASSERT(length <= sizeof(text));
    TEST_ASSERT(buffer_read(fx_buf(&fx), 0U, length, text) == STATUS_OK);
    const ByteSlice got = slice_from_parts(text, length);
    const char* want = test->before;
    if (!slice_eq(got, slice_from_cstr(want))) {
        want = test->after;
    }
    TEST_ASSERT(slice_eq(got, slice_from_cstr(want)));
    TEST_ASSERT(sel_set_count(set) == 2U);
    TEST_ASSERT(sel_set_items(set)[1].head == strlen(want) - 1U);
    comp_close(fx.ws);
    keys(&fx, "<Esc>u");
    FX_TEXT(&fx, "conftest\n\n\n");
    fx_destroy(&fx);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
    return status == STATUS_ERR_OOM;
}

/**
 * verify a completion that runs out of memory keeps the cursors with their text.
 */
static void test_accept_oom(void) {
    const AcceptCase cases[] = {
        { false, "conftest\nconf\nconf\n", "conftest\nconftest\nconftest\n" },
        { true, "conftest\n@x\n@x\n", "conftest\nA\nB\nA\nB\n" },
    };
    for (u64 index = 0U; index < sizeof(cases) / sizeof(cases[0]); index += 1U) {
        u64 point = 0U;
        while (accept_fails(&cases[index], point)) {
            point += 1U;
            TEST_ASSERT(point < COMP_OOM_POINTS);
        }
        TEST_ASSERT(point > 0U);
    }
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
        { "snippet_trigger", test_snippet_trigger },
        { "snippet_prefix_filter", test_snippet_prefix_filter },
        { "snippet_ranks_first", test_snippet_ranks_first },
        { "snippet_words_join", test_snippet_words_join },
        { "snippet_word_boundary", test_snippet_word_boundary },
        { "snippet_manual", test_snippet_manual },
        { "snippet_regather", test_snippet_regather },
        { "snip_shortened", test_snip_shortened },
        { "snippet_enter_newline", test_snippet_enter_newline },
        { "snippet_multi_accept", test_snippet_multi_accept },
        { "snippet_secondary_text", test_snippet_secondary_text },
        { "snippet_crlf_save", test_snippet_crlf_save },
        { "snippet_tab_accept", test_snippet_tab_accept },
        { "snippet_undo", test_snippet_undo },
        { "snippet_invalid_output", test_snippet_invalid_output },
        { "snippet_total_limit", test_snippet_total_limit },
        { "snippet_empty_cursor_map", test_empty_cursor_map },
        { "snippet_provider_error", test_snippet_provider_error },
        { "snippet_reentrant_edit", test_snippet_reentrant_edit },
        { "snippet_reentrant_close", test_snippet_reentrant_close },
        { "snippet_reentrant_reload", test_snip_reload },
        { "snippet_reentrant_reuse", test_snippet_reentrant_reuse },
        { "word_source_buffers", test_word_sources },
        { "current_buffer_wins", test_current_wins },
        { "path_token", test_path_token },
        { "path_completion", test_path_completion },
        { "snippet_path_prefix", test_snippet_path_prefix },
        { "snippet_path_deleted", test_snippet_path_deleted },
        { "path_home", test_home_completion },
        { "ranking_across_sources", test_ranking_merge },
        { "auto_open_timing", test_auto_open_timing },
        { "typing_narrows", test_typing_narrows },
        { "escape_semantics", test_escape_semantics },
        { "navigation_accept", test_navigation_accept },
        { "multi_cursor_accept", test_multi_cursor_undo },
        { "accept_oom", test_accept_oom },
        { "words_oom", test_words_oom },
        { "cmdline_popup", test_cmdline_popup },
        { "cmdline_second_enter", test_cmdline_second_enter },
        { "search_prompt_no_popup", test_search_no_popup },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
