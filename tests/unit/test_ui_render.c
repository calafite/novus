/*
 * author: Walter Linhares
 * created: 2026-12-02
 * modified: 2026-12-29
 */

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "render.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "lsp/diag.h"
#include "lsp/overlay.h"
#include "lsp_test_internal.h"
#include "selection/selection.h"
#include "term/grid.h"
#include "ui/githead.h"
#include "ui/icons.h"
#include "ui/paint.h"
#include "ui/statusline.h"
#include "ui/ui_options.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

constexpr u16 TALL = 12;
constexpr u32 WIDTHS[] = { 40, 80, 140 };
constexpr u32 WIDTH_COUNT = 3;

typedef struct {
    char dir[128];
} TmpDir;

/** create a unique temporary directory for ui rendering tests. */
static void tmp_make(TmpDir* temp) {
    test_fmt(temp->dir, sizeof(temp->dir), "/tmp/novus-ui-XXXXXX");
    TEST_ASSERT(mkdtemp(temp->dir) != nullptr);
}

/** recursively remove a temporary directory created by tmp_make. */
static void tmp_remove(const TmpDir* temp) {
    char cmd[300];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", temp->dir);
    TEST_ASSERT(system(cmd) == 0);
}

/** write text to a file path inside temp. */
static void tmp_write(const TmpDir* temp, const char* name, const char* text) {
    char path[300];
    test_fmt(path, sizeof(path), "%s/%s", temp->dir, name);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}

/** configure the fixture with default modern ui options and clock value. */
static void modern_look(Fx* fx, bool icons) {
    fx->ws->options.ui = ui_options_default();
    fx->ws->options.ui.icons = icons;
    fx->ws->options.ui.inlay_hints = true;
    fx->ws->options.layout.relative_line_numbers = true;
    theme_reset_default(fx->ws->theme);
    fx->ws->timing.clock_minute = 9 * 60 + 5;
    ws_relayout(fx->ws);
    fx_view(fx)->cfg.show_line_numbers = true;
}

/** flatten a rendered grid row into a null-terminated string buffer. */
static u64 row_text(const Fx* fx, u16 row, char* out, u64 capacity) {
    u64 len = 0;
    for (u16 c = 0; c < cell_grid_cols(fx->grid); c += 1U) {
        ByteSlice b = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, row, c));
        for (u64 i = 0; i < b.len && len + 1U < capacity; i += 1U) {
            out[len] = static_cast(char, b.ptr[i]);
            len += 1U;
        }
    }
    out[len] = 0;
    return len;
}

/** return true when rendered row contains needle as a substring. */
static bool row_has(const Fx* fx, u16 row, const char* needle) {
    char buf[1024];
    static_cast(void, row_text(fx, row, buf, sizeof(buf)));
    return strstr(buf, needle) != nullptr;
}

/** find the starting column of needle in row, or -1 if absent. */
static i32 find_col(const Fx* fx, u16 row, const char* needle) {
    u64 n = strlen(needle);
    for (u16 c = 0; static_cast(u32, c) + n <= cell_grid_cols(fx->grid); c += 1U) {
        bool hit = true;
        for (u64 i = 0; i < n && hit; i += 1U) {
            char one[2] = { needle[i], 0 };
            hit = fx_cell_is(fx, row, u16_from_u64(c + i), one);
        }
        if (hit) {
            return static_cast(i32, c);
        }
    }
    return -1;
}

/** open a file inside temp using the ex edit command. */
static void open_in(Fx* fx, const TmpDir* temp, const char* name) {
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), ":e %s/%s<CR>", temp->dir, name);
    keys(fx, cmd);
}

/** create a fixture with three open files for tabline tests. */
static void tabs_fixture(Fx* fx, TmpDir* temp, u32 cols, bool icons) {
    tmp_make(temp);
    tmp_write(temp, "main.rs", "fn main() {}\n");
    tmp_write(temp, "lib.rs", "pub fn x() {}\n");
    tmp_write(temp, "notes.md", "# notes\n");
    fx_init_sized(fx, "", TALL, u16_from_u32(cols));
    modern_look(fx, icons);
    open_in(fx, temp, "main.rs");
    open_in(fx, temp, "lib.rs");
    open_in(fx, temp, "notes.md");
    open_in(fx, temp, "main.rs");
    fx_render(fx);
}

/** verify tabline active, inactive, and modified buffer indicators. */
static void test_tabline_states(void) {
    for (u32 w = 0; w < WIDTH_COUNT; w += 1U) {
        for (u32 icons = 0; icons < 2U; icons += 1U) {
            Fx fx = { 0 };
            TmpDir t = { 0 };
            tabs_fixture(&fx, &t, WIDTHS[w], icons != 0);
            TEST_ASSERT(fx.ws->view_dims.top_rows == 1U);
            char row[1024];
            static_cast(void, row_text(&fx, 0, row, sizeof(row)));
            TEST_ASSERT(strstr(row, "main.rs") != nullptr);
            i32 col = find_col(&fx, 0, "main.rs");
            TEST_ASSERT(col >= 0);
            const Cell* a = cell_grid_at(fx.grid, 0, u16_from_u32(static_cast(u32, col)));
            TEST_ASSERT((a->attrs & CELL_ATTR_BOLD) != 0 && (a->attrs & CELL_ATTR_ITALIC) != 0);
            TEST_ASSERT(color_eq(a->fg, theme_role_color(fx.ws->theme, THEME_ROLE_TAB_ACTIVE_FG)));
            if (WIDTHS[w] >= 80U) {
                i32 icol = find_col(&fx, 0, "lib.rs");
                TEST_ASSERT(icol >= 0 && find_col(&fx, 0, "notes.md") >= 0);
                const Cell* ic = cell_grid_at(fx.grid, 0, u16_from_u32(static_cast(u32, icol)));
                TEST_ASSERT((ic->attrs & CELL_ATTR_BOLD) == 0);
                TEST_ASSERT(
                    color_eq(ic->fg, theme_role_color(fx.ws->theme, THEME_ROLE_TAB_INACTIVE_FG))
                );
            }
            TEST_ASSERT(!row_has(&fx, 0, "\xE2\x97\x8F") && !row_has(&fx, 0, " + "));
            keys(&fx, "ix<Esc>");
            fx_render(&fx);
            const char* marker = "+";
            if (icons != 0) {
                marker = "\xE2\x97\x8F";
            }
            TEST_ASSERT(row_has(&fx, 0, marker));
            fx_destroy(&fx);
            tmp_remove(&t);
        }
    }
}

/** verify tabline display modes and diagnostic warning counts. */
static void test_tabline_modes_diag(void) {
    Fx fx = { 0 };
    TmpDir t = { 0 };
    tabs_fixture(&fx, &t, 80, false);
    BufferSlot* slot = fx_slot(&fx);
    ByteSlice msg = slice_from_cstr("w");
    LspDiagSet* diags = lsp_doc_diags_mut(slot->lsp);
    TEST_ASSERT(lsp_diags_push(diags, 0, 2, LSP_SEV_WARNING, msg) == STATUS_OK);
    TEST_ASSERT(lsp_diags_push(diags, 3, 4, LSP_SEV_WARNING, msg) == STATUS_OK);
    TEST_ASSERT(lsp_diags_finish(diags) == STATUS_OK);
    fx_render(&fx);
    TEST_ASSERT(row_has(&fx, 0, "main.rs W 2"));

    fx.ws->options.ui.tabline = TABLINE_NEVER;
    ws_relayout(fx.ws);
    fx_render(&fx);
    TEST_ASSERT(fx.ws->view_dims.top_rows == 0);
    TEST_ASSERT(!row_has(&fx, 0, "notes.md"));

    fx.ws->options.ui.tabline = TABLINE_ALWAYS;
    ws_relayout(fx.ws);
    TEST_ASSERT(fx.ws->view_dims.top_rows == 1U);
    fx_destroy(&fx);
    tmp_remove(&t);

    Fx single = { 0 };
    fx_init_sized(&single, "x\n", TALL, 40);
    modern_look(&single, false);
    TEST_ASSERT(single.ws->view_dims.top_rows == 0);
    single.ws->options.ui.tabline = TABLINE_ALWAYS;
    ws_relayout(single.ws);
    TEST_ASSERT(single.ws->view_dims.top_rows == 1U);
    fx_destroy(&single);
}

/** verify overflowing tabline scrolls to keep the active tab visible. */
static void test_tabline_overflow(void) {
    Fx fx = { 0 };
    TmpDir t = { 0 };
    tmp_make(&t);
    char name[64];
    fx_init_sized(&fx, "", TALL, 40);
    modern_look(&fx, false);
    for (u32 i = 0; i < 8U; i += 1U) {
        test_fmt(name, sizeof(name), "module_number_%u.rs", i);
        tmp_write(&t, name, "x\n");
        open_in(&fx, &t, name);
    }
    fx_render(&fx);
    TEST_ASSERT(row_has(&fx, 0, "module_number_7.rs"));
    TEST_ASSERT(!row_has(&fx, 0, "module_number_0.rs"));
    TEST_ASSERT(row_has(&fx, 0, "<"));
    keys(&fx, ":b module_number_0.rs<CR>");
    fx_render(&fx);
    TEST_ASSERT(row_has(&fx, 0, "module_number_0.rs"));
    TEST_ASSERT(!row_has(&fx, 0, "module_number_7.rs"));
    TEST_ASSERT(row_has(&fx, 0, ">"));
    fx_destroy(&fx);
    tmp_remove(&t);
}

/** verify relative line numbers and cursorline highlighting. */
static void test_gutter_cursorline(void) {
    for (u32 w = 0; w < WIDTH_COUNT; w += 1U) {
        Fx fx = { 0 };
        fx_init_sized(&fx, "a\nb\nc\nd\ne\n", TALL, u16_from_u32(WIDTHS[w]));
        modern_look(&fx, true);
        fx.ws->options.ui.tabline = TABLINE_NEVER;
        ws_relayout(fx.ws);
        keys(&fx, "jj");
        fx_render(&fx);
        char r2[256];
        static_cast(void, row_text(&fx, 2, r2, sizeof(r2)));
        TEST_ASSERT(strstr(r2, "3") != nullptr);
        char r0[256];
        static_cast(void, row_text(&fx, 0, r0, sizeof(r0)));
        TEST_ASSERT(strstr(r0, "2") != nullptr && strstr(r0, "1") == nullptr);
        char r4[256];
        static_cast(void, row_text(&fx, 4, r4, sizeof(r4)));
        TEST_ASSERT(strstr(r4, "2") != nullptr);
        const Cell* cur = nullptr;
        for (u16 c = 0; c < 6U; c += 1U) {
            const Cell* cell = cell_grid_at(fx.grid, 2, c);
            ByteSlice b = cell_grid_cell_bytes(fx.grid, cell);
            if (b.len == 1 && b.ptr[0] == '3') {
                cur = cell;
            }
        }
        TEST_ASSERT(cur != nullptr);
        TEST_ASSERT((cur->attrs & CELL_ATTR_BOLD) != 0 && (cur->attrs & CELL_ATTR_DIM) == 0);
        const Cell* other = nullptr;
        for (u16 c = 0; c < 6U; c += 1U) {
            const Cell* cell = cell_grid_at(fx.grid, 0, c);
            ByteSlice b = cell_grid_cell_bytes(fx.grid, cell);
            if (b.len == 1 && b.ptr[0] == '2') {
                other = cell;
            }
        }
        TEST_ASSERT(other != nullptr && (other->attrs & CELL_ATTR_DIM) != 0);
        u16 last = u16_from_u32(WIDTHS[w] - 1U);
        TEST_ASSERT(color_eq(
            cell_grid_at(fx.grid, 2, last)->bg,
            theme_role_color(fx.ws->theme, THEME_ROLE_CURSORLINE_BG)
        ));
        TEST_ASSERT(!color_eq(
            cell_grid_at(fx.grid, 1, last)->bg,
            theme_role_color(fx.ws->theme, THEME_ROLE_CURSORLINE_BG)
        ));
        fx.ws->options.ui.cursorline = false;
        fx_render(&fx);
        TEST_ASSERT(!color_eq(
            cell_grid_at(fx.grid, 2, last)->bg,
            theme_role_color(fx.ws->theme, THEME_ROLE_CURSORLINE_BG)
        ));
        fx_destroy(&fx);
    }
}

/** check whether the grid cell at row and column matches text. */
static bool cell_text_is(const Fx* fx, u16 row, u16 column, const char* text) {
    return fx_cell_is(fx, row, column, text);
}

/** verify indent guide rendering with icon and ascii fallback glyphs. */
static void test_indent_guides(void) {
    for (u32 icons = 0; icons < 2U; icons += 1U) {
        Fx fx = { 0 };
        fx_init_sized(&fx, "fn f() {\n        x\n\ty\n  \t z\n\n   w\n}\n", TALL, 40);
        modern_look(&fx, icons != 0);
        fx.ws->options.ui.tabline = TABLINE_NEVER;
        fx.ws->options.ui.cursorline = false;
        ws_relayout(fx.ws);
        fx_view(&fx)->cfg.show_line_numbers = false;
        fx_view(&fx)->cfg.tabstop = 4;
        keys(&fx, "gg");
        fx_render(&fx);
        const char* bar = "|";
        if (icons != 0) {
            bar = "\xE2\x94\x82";
        }
        TEST_ASSERT(cell_text_is(&fx, 1, 0, bar));
        TEST_ASSERT(cell_text_is(&fx, 1, 4, bar));
        TEST_ASSERT(cell_text_is(&fx, 1, 1, " "));
        TEST_ASSERT(cell_text_is(&fx, 1, 8, "x"));
        TEST_ASSERT(cell_text_is(&fx, 2, 0, bar));
        TEST_ASSERT(cell_text_is(&fx, 2, 4, "y"));
        TEST_ASSERT(cell_text_is(&fx, 3, 0, bar));
        TEST_ASSERT(cell_text_is(&fx, 3, 4, bar));
        TEST_ASSERT(cell_text_is(&fx, 3, 5, "z"));
        TEST_ASSERT(!cell_text_is(&fx, 4, 0, bar));
        TEST_ASSERT(cell_text_is(&fx, 5, 0, bar));
        TEST_ASSERT(cell_text_is(&fx, 5, 3, "w"));
        TEST_ASSERT(cell_text_is(&fx, 0, 0, "f"));
        TEST_ASSERT(cell_text_is(&fx, 6, 0, "}"));
        TEST_ASSERT(color_eq(
            cell_grid_at(fx.grid, 1, 4)->fg,
            theme_role_color(fx.ws->theme, THEME_ROLE_INDENT_GUIDE_FG)
        ));
        FX_TEXT(&fx, "fn f() {\n        x\n\ty\n  \t z\n\n   w\n}\n");

        const Selection sel = fwd(9, 18);
        FX_SET(&fx, 0, sel);
        fx_render(&fx);
        TEST_ASSERT(!cell_text_is(&fx, 1, 0, bar));
        TEST_ASSERT(!cell_text_is(&fx, 1, 4, bar));
        fx.ws->options.ui.indent_guides = false;
        fx_render(&fx);
        TEST_ASSERT(cell_text_is(&fx, 1, 0, " "));
        fx_destroy(&fx);
    }
}

/** verify statusline segments drop in priority order as width shrinks. */
static void test_statusline_drops(void) {
    StatusInfo info = {
        .meta = {
            .mode = STATUS_MODE_NORMAL,
            .focused = true,
            .git = git_head_parse(slice_from_cstr("ref: refs/heads/feature\n")),
            .clock_minute = 125,
        },
        .doc = {
            .path = slice_from_cstr("src/main.rs"),
            .symbol = slice_from_cstr("main"),
            .language = slice_from_cstr("rust"),
            .encoding = slice_from_cstr("BOM CRLF"),
            .language_icon = ICON_FILE_RUST,
            .file_icon = ICON_FILE_RUST,
        },
        .cursor = {
            .selections = 1,
            .percent = 42,
            .line = 12,
            .column = 7,
        },
        .diag = {
            .errors = 1,
            .warnings = 2,
        },
    };
    u32 all = (1U << STATUS_SEG_COUNT) - 1U;
    TEST_ASSERT(statusline_plan(&info, 200, false, WIDTH_MODE_UNICODE) == all);
    u32 prev = all;
    u32 order_seen = 0;
    for (u32 cols = 200; cols > 10U; cols -= 1U) {
        u32 plan = statusline_plan(&info, cols, false, WIDTH_MODE_UNICODE);
        TEST_ASSERT((plan & ~prev) == 0);
        u32 dropped = prev & ~plan;
        if (dropped != 0) {
            TEST_ASSERT((dropped & (dropped - 1U)) == 0);
            TEST_ASSERT(dropped == (1U << order_seen));
            order_seen += 1U;
        }
        prev = plan;
    }
    TEST_ASSERT(order_seen == STATUS_SEG_COUNT);
    u32 plan40 = statusline_plan(&info, 40, false, WIDTH_MODE_UNICODE);
    TEST_ASSERT(plan40 != all);
    TEST_ASSERT((plan40 & STATUS_SEG_PATH) != 0);
    TEST_ASSERT((plan40 & STATUS_SEG_CLOCK) == 0);
    info.doc.encoding = slice_empty();
    u32 plan40_plain = statusline_plan(&info, 40, false, WIDTH_MODE_UNICODE);
    TEST_ASSERT(
        (plan40_plain & (STATUS_SEG_PATH | STATUS_SEG_DIAG)) == (STATUS_SEG_PATH | STATUS_SEG_DIAG)
    );
    TEST_ASSERT((plan40_plain & STATUS_SEG_CLOCK) == 0);
}

/** verify statusline rendering across widths, modes, and style options. */
static void test_statusline_widths(void) {
    for (u32 w = 0; w < WIDTH_COUNT; w += 1U) {
        for (u32 icons = 0; icons < 2U; icons += 1U) {
            Fx fx = { 0 };
            fx_init_sized(&fx, "hello\nworld\n", TALL, u16_from_u32(WIDTHS[w]));
            modern_look(&fx, icons != 0);
            fx_render(&fx);
            u16 last = TALL - 1U;
            TEST_ASSERT(row_has(&fx, last, "NORMAL"));
            TEST_ASSERT(row_has(&fx, last, "1:1"));
            TEST_ASSERT(row_has(&fx, last, "[No Name]"));
            if (WIDTHS[w] >= 80U) {
                TEST_ASSERT(row_has(&fx, last, "09:05"));
            }
            TEST_ASSERT(color_eq(
                cell_grid_at(fx.grid, last, 1)->bg,
                theme_role_color(fx.ws->theme, THEME_ROLE_MODE_NORMAL_BG)
            ));
            keys(&fx, "i");
            fx_render(&fx);
            TEST_ASSERT(row_has(&fx, last, "INSERT"));
            TEST_ASSERT(color_eq(
                cell_grid_at(fx.grid, last, 1)->bg,
                theme_role_color(fx.ws->theme, THEME_ROLE_MODE_INSERT_BG)
            ));
            keys(&fx, "<Esc>v");
            fx_render(&fx);
            TEST_ASSERT(row_has(&fx, last, "SELECT"));
            TEST_ASSERT(color_eq(
                cell_grid_at(fx.grid, last, 1)->bg,
                theme_role_color(fx.ws->theme, THEME_ROLE_MODE_SELECT_BG)
            ));
            fx.ws->options.ui.clock = false;
            fx_render(&fx);
            TEST_ASSERT(!row_has(&fx, last, "09:05"));
            fx.ws->options.ui.powerline = false;
            fx_render(&fx);
            TEST_ASSERT(!row_has(&fx, last, "SELECT") && row_has(&fx, last, "SEL"));
            fx_destroy(&fx);
        }
    }
}

/** verify the statusline clock uses the injected minute value. */
static void test_clock_is_injected(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x\n", TALL, 80);
    modern_look(&fx, false);
    fx.ws->timing.clock_minute = 23 * 60 + 59;
    fx_render(&fx);
    TEST_ASSERT(row_has(&fx, TALL - 1U, "23:59"));
    fx.ws->timing.clock_minute = 0;
    fx_render(&fx);
    TEST_ASSERT(row_has(&fx, TALL - 1U, "00:00"));
    fx.ws->timing.clock_minute = -1;
    fx_render(&fx);
    TEST_ASSERT(!row_has(&fx, TALL - 1U, ":0"));
    fx_destroy(&fx);
}

/** create git branch, worktree, and detached head fixture directories. */
static void setup_git_fixture(const TmpDir* temp) {
    char cmd[600];
    test_fmt(
        cmd, sizeof(cmd),
        "mkdir -p '%s/a/.git' '%s/a/src/deep' '%s/b/src' '%s/real.git' '%s/c' && "
        "printf 'ref: refs/heads/main\\n' > '%s/a/.git/HEAD' && "
        "printf '0123456789abcdef0123456789abcdef01234567\\n' > '%s/c/HEAD' && "
        "printf 'ref: refs/heads/wt-branch\\n' > '%s/real.git/HEAD' && "
        "printf 'gitdir: %s/real.git\\n' > '%s/b/.git' && "
        "mkdir -p '%s/c/.git' && cp '%s/c/HEAD' '%s/c/.git/HEAD'",
        temp->dir, temp->dir, temp->dir, temp->dir, temp->dir, temp->dir, temp->dir, temp->dir,
        temp->dir, temp->dir, temp->dir, temp->dir, temp->dir
    );
    TEST_ASSERT(system(cmd) == 0);
    tmp_write(temp, "a/src/deep/f.c", "x\n");
    tmp_write(temp, "b/src/g.c", "x\n");
    tmp_write(temp, "c/h.c", "x\n");
}

/** verify git head discovery for branches, worktrees, and detached commits. */
static void test_git_head_variants(void) {
    TmpDir t = { 0 };
    tmp_make(&t);
    setup_git_fixture(&t);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    char path[400];
    GitHead head = { 0 };

    test_fmt(path, sizeof(path), "%s/a/src/deep/f.c", t.dir);
    TEST_ASSERT(
        git_head_read(test_allocator(), scratch, slice_from_cstr(path), &head) == STATUS_OK
    );
    TEST_ASSERT(head.kind == GIT_HEAD_BRANCH);
    TEST_ASSERT(slice_eq(git_head_name(&head), slice_from_cstr("main")));

    test_fmt(path, sizeof(path), "%s/b/src/g.c", t.dir);
    TEST_ASSERT(
        git_head_read(test_allocator(), scratch, slice_from_cstr(path), &head) == STATUS_OK
    );
    TEST_ASSERT(head.kind == GIT_HEAD_BRANCH);
    TEST_ASSERT(slice_eq(git_head_name(&head), slice_from_cstr("wt-branch")));

    test_fmt(path, sizeof(path), "%s/c/h.c", t.dir);
    TEST_ASSERT(
        git_head_read(test_allocator(), scratch, slice_from_cstr(path), &head) == STATUS_OK
    );
    TEST_ASSERT(head.kind == GIT_HEAD_DETACHED);
    TEST_ASSERT(slice_eq(git_head_name(&head), slice_from_cstr("0123456")));

    ByteSlice nowhere = slice_from_cstr("/nonexistent-novus/x.c");
    TEST_ASSERT(git_head_read(test_allocator(), scratch, nowhere, &head) == STATUS_OK);
    TEST_ASSERT(head.kind == GIT_HEAD_NONE);
    TEST_ASSERT(git_head_read(test_allocator(), scratch, slice_empty(), &head) == STATUS_OK);
    TEST_ASSERT(head.kind == GIT_HEAD_NONE);
    TEST_ASSERT(git_head_parse(slice_from_cstr("garbage")).kind == GIT_HEAD_NONE);
    arena_destroy(scratch);

    Fx fx = { 0 };
    fx_init_sized(&fx, "", TALL, 140);
    modern_look(&fx, false);
    open_in(&fx, &t, "a/src/deep/f.c");
    fx.ws->msg_log->message_len = 0;
    fx_render(&fx);
    TEST_ASSERT(row_has(&fx, TALL - 1U, "git main"));
    char hp[300];
    test_fmt(hp, sizeof(hp), "printf 'ref: refs/heads/other\\n' > '%s/a/.git/HEAD'", t.dir);
    TEST_ASSERT(system(hp) == 0);
    fx_render(&fx);
    TEST_ASSERT(row_has(&fx, TALL - 1U, "git main"));
    keys(&fx, ":w<CR>");
    fx.ws->msg_log->message_len = 0;
    fx_render(&fx);
    TEST_ASSERT(row_has(&fx, TALL - 1U, "git other"));
    fx_destroy(&fx);
    tmp_remove(&t);
}

/** verify ex and normal command status feedback messages and error styling. */
static void test_command_feedback(void) {
    TmpDir t = { 0 };
    tmp_make(&t);
    tmp_write(&t, "one.txt", "line one\nline two\n");
    tmp_write(&t, "two.txt", "x\n");
    Fx fx = { 0 };
    fx_init_sized(&fx, "", TALL, 80);
    modern_look(&fx, true);
    open_in(&fx, &t, "one.txt");
    char want[300];
    test_fmt(want, sizeof(want), "\"%s/one.txt\" 2L, 18B opened", t.dir);
    TEST_ASSERT(fx_message_is(&fx, want));
    keys(&fx, "ix<Esc>:w<CR>");
    test_fmt(want, sizeof(want), "\"%s/one.txt\" 2L, 19B written", t.dir);
    TEST_ASSERT(fx_message_is(&fx, want));
    TEST_ASSERT(!fx.ws->msg_log->message_is_error);
    open_in(&fx, &t, "two.txt");
    keys(&fx, ":b one<CR>");
    test_fmt(want, sizeof(want), "buffer 2/2: \"%s/one.txt\"", t.dir);
    TEST_ASSERT(fx_message_is(&fx, want));
    keys(&fx, ":bn<CR>");
    test_fmt(want, sizeof(want), "buffer 1/2: \"%s/two.txt\"", t.dir);
    TEST_ASSERT(fx_message_is(&fx, want));
    keys(&fx, ":set tabstop 2<CR>");
    TEST_ASSERT(fx_message_is(&fx, "tabstop = 2"));
    keys(&fx, ":set cursorline false<CR>");
    TEST_ASSERT(fx_message_is(&fx, "cursorline = false"));
    keys(&fx, ":map normal H goto_line_start<CR>");
    TEST_ASSERT(fx.ws->msg_log->message_len > 0 && !fx.ws->msg_log->message_is_error);
    keys(&fx, ":set nosuch 1<CR>");
    TEST_ASSERT(fx_message_is(&fx, "unknown option") && fx.ws->msg_log->message_is_error);
    fx_render(&fx);
    bool found_error_face = false;
    for (u16 c = 0; c < cell_grid_cols(fx.grid); c += 1U) {
        if (color_eq(
                cell_grid_at(fx.grid, TALL - 1U, c)->fg,
                theme_role_color(fx.ws->theme, THEME_ROLE_MESSAGE_ERROR_FG)
            )) {
            found_error_face = true;
        }
    }
    TEST_ASSERT(found_error_face);
    keys(&fx, "ix<Esc>:q<CR>");
    TEST_ASSERT(fx.ws->msg_log->message_is_error && fx.ws->msg_log->message_len > 0);
    keys(&fx, ":e<CR>");
    TEST_ASSERT(fx.ws->msg_log->message_is_error);
    keys(&fx, ":e!<CR>");
    TEST_ASSERT(!fx.ws->msg_log->message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "\"x\" ") == false && fx.ws->msg_log->message_len > 0);
    keys(&fx, "u");
    TEST_ASSERT(fx_message_is(&fx, "already at oldest change") || fx_message_is(&fx, "undo"));
    keys(&fx, "yy");
    TEST_ASSERT(fx_message_is(&fx, "yanked 1 selection"));
    fx_destroy(&fx);
    tmp_remove(&t);
}

/** append an unstyled inlay hint at byte for rendering coverage. */
static void add_hint(Fx* fx, u64 byte, const char* text) {
    LspHints* h = lsp_doc_hints_mut(fx_slot(fx)->lsp);
    TEST_ASSERT(lsp_hints_push(h, byte, slice_from_cstr(text)) == STATUS_OK);
}

/**
 * adds a hint with an explicit display role for rendering coverage.
 *
 * the role is layout metadata and does not change the label or anchor.
 */
static void add_styled_hint(Fx* fx, u64 byte, const char* text, LayoutVirtualStyle style) {
    LspHints* hints = lsp_doc_hints_mut(fx_slot(fx)->lsp);
    TEST_ASSERT(lsp_hints_push_kind(hints, byte, slice_from_cstr(text), style) == STATUS_OK);
}

/** stamp active inlay hints into the workspace layout metadata. */
static void finish_hints(Fx* fx) {
    lsp_ui_stamp_hints(fx->ws->lspui, lsp_doc_hints_mut(fx_slot(fx)->lsp));
}

/** initialize a minimal fixture configured for inlay hint rendering tests. */
static void hints_fixture(Fx* fx, const char* text, u32 cols) {
    fx_init_sized(fx, text, TALL, u16_from_u32(cols));
    modern_look(fx, true);
    fx->ws->options.ui.tabline = TABLINE_NEVER;
    fx->ws->options.ui.cursorline = false;
    fx->ws->options.ui.indent_guides = false;
    ws_relayout(fx->ws);
    fx_view(fx)->cfg.show_line_numbers = false;
}

/** verify inlay hint layout placement, styling, and cursor movement. */
static void test_inlay_layout_cursor(void) {
    Fx fx = { 0 };
    hints_fixture(&fx, "let x = 1;\n", 40);
    add_hint(&fx, 5, ": i32");
    finish_hints(&fx);
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "let x: i32 = 1;"));
    const Cell* hint = cell_grid_at(fx.grid, 0, 5);
    TEST_ASSERT((hint->attrs & CELL_ATTR_ITALIC) != 0);
    TEST_ASSERT(color_eq(hint->fg, theme_role_color(fx.ws->theme, THEME_ROLE_INLAY_HINT_FG)));
    FX_TEXT(&fx, "let x = 1;\n");

    FX_SET(&fx, 0, fwd(4, 5));
    fx_render(&fx);
    TEST_ASSERT(fx.cursor.col == 4U);
    FX_SET(&fx, 0, fwd(5, 6));
    fx_render(&fx);
    TEST_ASSERT(fx.cursor.col == 10U);
    keys(&fx, "h");
    fx_render(&fx);
    FX_SELS(&fx, fwd(4, 5));
    keys(&fx, "l");
    FX_SELS(&fx, fwd(5, 6));
    keys(&fx, "l");
    FX_SELS(&fx, fwd(6, 7));
    FX_SET(&fx, 0, fwd(4, 7));
    keys(&fx, "y");
    TEST_ASSERT(fx_reg_is(&fx, fx_reg('"'), 0, "x ="));
    fx_destroy(&fx);
}

/** verify inlay hint wrapping and insert-mode cursor positioning. */
static void test_inlay_wrap_insert(void) {
    Fx fx = { 0 };
    hints_fixture(&fx, "abcdefgh\n", 8);
    fx_view(&fx)->cfg.wrap = true;
    add_hint(&fx, 4, "XY");
    finish_hints(&fx);
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "abcdXYef"));
    TEST_ASSERT(fx_row_starts_with(&fx, 1, "gh"));
    FX_SET(&fx, 0, fwd(6, 7));
    fx_render(&fx);
    TEST_ASSERT(fx.cursor.row == 1U && fx.cursor.col == 0U);
    FX_SET(&fx, 0, fwd(4, 5));
    keys(&fx, "i");
    fx_render(&fx);
    TEST_ASSERT(fx.cursor.row == 0U && fx.cursor.col == 4U);
    keys(&fx, "Q");
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "abcdQXYe"));
    fx_destroy(&fx);
}

/**
 * renders type and parameter hints with semantic colors and preserves ordinary fallback.
 *
 * adjacent labels exercise mixed roles in one virtual-text run without changing placement.
 */
static void test_inlay_kind_colors(void) {
    Fx fx = { 0 };
    hints_fixture(&fx, "ab = 1;\n", 40);
    theme_set_role(fx.ws->theme, THEME_ROLE_INLAY_HINT_FG, color_rgb(180, 180, 180));
    theme_set_role(fx.ws->theme, THEME_ROLE_SYN_TYPE, color_rgb(240, 80, 80));
    theme_set_role(fx.ws->theme, THEME_ROLE_SYN_VARIABLE, color_rgb(80, 180, 240));
    add_styled_hint(&fx, 2, ": T", LAYOUT_VIRT_STYLE_TYPE);
    add_styled_hint(&fx, 2, " p", LAYOUT_VIRT_STYLE_PARAMETER);
    add_hint(&fx, 2, " ?");
    finish_hints(&fx);
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "ab: T p ? = 1;"));
    const Cell* type_cell = cell_grid_at(fx.grid, 0, 4);
    const Cell* parameter_cell = cell_grid_at(fx.grid, 0, 6);
    const Cell* ordinary_cell = cell_grid_at(fx.grid, 0, 8);
    TEST_ASSERT(color_eq(type_cell->fg, theme_role_color(fx.ws->theme, THEME_ROLE_SYN_TYPE)));
    TEST_ASSERT(
        color_eq(parameter_cell->fg, theme_role_color(fx.ws->theme, THEME_ROLE_SYN_VARIABLE))
    );
    TEST_ASSERT(
        color_eq(ordinary_cell->fg, theme_role_color(fx.ws->theme, THEME_ROLE_INLAY_HINT_FG))
    );
    TEST_ASSERT(!color_eq(type_cell->fg, parameter_cell->fg));
    TEST_ASSERT(!color_eq(type_cell->fg, ordinary_cell->fg));
    TEST_ASSERT(!color_eq(parameter_cell->fg, ordinary_cell->fg));

    theme_set_role(fx.ws->theme, THEME_ROLE_SYN_TYPE, color_default());
    theme_set_role(fx.ws->theme, THEME_ROLE_SYN_VARIABLE, color_default());
    fx_render(&fx);
    TEST_ASSERT(color_eq(
        cell_grid_at(fx.grid, 0, 4)->fg, theme_role_color(fx.ws->theme, THEME_ROLE_INLAY_HINT_FG)
    ));
    TEST_ASSERT(color_eq(
        cell_grid_at(fx.grid, 0, 6)->fg, theme_role_color(fx.ws->theme, THEME_ROLE_INLAY_HINT_FG)
    ));
    fx_destroy(&fx);
}

/** verify inlay hint byte remapping across edits, undo, and disabling. */
static void test_inlay_remap_refresh(void) {
    Fx fx = { 0 };
    hints_fixture(&fx, "ab = 1;\n", 40);
    add_hint(&fx, 2, ": T");
    finish_hints(&fx);
    LspHints* h = lsp_doc_hints_mut(fx_slot(&fx)->lsp);
    lsp_hints_set_stale(h, false);
    u64 epoch = lsp_hints_epoch(h);
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "ab: T = 1;"));
    FX_SET(&fx, 0, fwd(0, 1));
    keys(&fx, "iZZ<Esc>");
    TEST_ASSERT(lsp_hints_items(h)[0].byte == 4U);
    TEST_ASSERT(lsp_hints_is_stale(h));
    TEST_ASSERT(lsp_hints_epoch(h) != epoch);
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "ZZab: T = 1;"));
    keys(&fx, "u");
    TEST_ASSERT(lsp_hints_items(h)[0].byte == 2U);
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "ab: T = 1;"));

    lsp_hints_clear(h);
    lsp_ui_stamp_hints(fx.ws->lspui, h);
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "ab = 1;"));
    fx.ws->options.ui.inlay_hints = false;
    add_hint(&fx, 2, ": T");
    finish_hints(&fx);
    fx_render(&fx);
    TEST_ASSERT(fx_row_starts_with(&fx, 0, "ab = 1;"));
    fx_destroy(&fx);
}

/** verify ui option parsing and state updates via set commands. */
static void test_ui_options_roundtrip(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x\n", TALL, 60);
    keys(&fx, ":set tabline always<CR>");
    TEST_ASSERT(fx.ws->options.ui.tabline == TABLINE_ALWAYS && fx.ws->view_dims.top_rows == 1U);
    keys(&fx, ":set tabline never<CR>");
    TEST_ASSERT(fx.ws->view_dims.top_rows == 0);
    keys(&fx, ":set tabline sometimes<CR>");
    TEST_ASSERT(fx.ws->msg_log->message_is_error);
    keys(&fx, ":set cursorline<CR>");
    keys(&fx, ":set indent_guides true<CR>");
    TEST_ASSERT(fx.ws->options.ui.indent_guides);
    keys(&fx, ":set inlay_hints false<CR>");
    TEST_ASSERT(!fx.ws->options.ui.inlay_hints);
    keys(&fx, ":set icons false<CR>");
    TEST_ASSERT(!fx.ws->options.ui.icons);
    keys(&fx, ":set clock true<CR>");
    TEST_ASSERT(fx.ws->options.ui.clock);
    keys(&fx, ":set nowhich_key<CR>");
    TEST_ASSERT(!fx.ws->options.ui.which_key);
    keys(&fx, ":set which_key<CR>");
    TEST_ASSERT(fx.ws->options.ui.which_key);
    keys(&fx, ":set which_key false<CR>");
    TEST_ASSERT(!fx.ws->options.ui.which_key);
    keys(&fx, ":set relativenumber true<CR>");
    TEST_ASSERT(fx.ws->options.layout.relative_line_numbers);
    keys(&fx, ":set statusline plain<CR>");
    TEST_ASSERT(!fx.ws->options.ui.powerline);
    fx_destroy(&fx);
}

/** verify every icon occupies one cell and maps known paths and languages. */
static void test_icons_one_cell(void) {
    for (u32 id = 0; id <= static_cast(u32, ICON_FOLDER_OPEN); id += 1U) {
        TEST_ASSERT(icon_cells(static_cast(IconId, id), true) == 1U);
        TEST_ASSERT(icon_slot_cells(static_cast(IconId, id), true) == 2U);
        TEST_ASSERT(
            icon_text(static_cast(IconId, id), false).len
            == icon_cells(static_cast(IconId, id), false)
        );
    }
    TEST_ASSERT(icon_for_path(slice_from_cstr("a/b.rs")) == ICON_FILE_RUST);
    TEST_ASSERT(icon_for_path(slice_from_cstr("Makefile")) == ICON_FILE_GENERIC);
    TEST_ASSERT(icon_for_language(slice_from_cstr("python")) == ICON_FILE_PYTHON);
}

/** return true when any rendered row in the grid contains needle. */
static bool grid_has(const Fx* fx, const char* needle) {
    for (u16 r = 0; r < cell_grid_rows(fx->grid); r += 1U) {
        if (row_has(fx, r, needle)) {
            return true;
        }
    }
    return false;
}

/** verify which-key prefix popups for goto, space, window, and remaps. */
static void test_which_key_menus(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello\n", TALL, 80);
    modern_look(&fx, true);

    keys(&fx, "g");
    fx_render(&fx);
    TEST_ASSERT(grid_has(&fx, "goto"));
    TEST_ASSERT(grid_has(&fx, "definition"));
    TEST_ASSERT(grid_has(&fx, "declaration"));

    keys(&fx, "<Esc>");
    fx_render(&fx);
    TEST_ASSERT(!grid_has(&fx, "definition"));

    keys(&fx, " ");
    fx_render(&fx);
    TEST_ASSERT(grid_has(&fx, "space"));
    TEST_ASSERT(grid_has(&fx, "file picker"));
    keys(&fx, "<Esc>");

    keys(&fx, ":map space x :quit<CR>");
    keys(&fx, ":map space z quit<CR>");
    keys(&fx, " ");
    fx_render(&fx);
    TEST_ASSERT(grid_has(&fx, ":quit"));
    TEST_ASSERT(grid_has(&fx, "Quit"));
    keys(&fx, "<Esc>");

    keys(&fx, "<C-w>");
    fx_render(&fx);
    TEST_ASSERT(grid_has(&fx, "window"));
    TEST_ASSERT(grid_has(&fx, "v/C-v"));
    TEST_ASSERT(grid_has(&fx, "Split the window vertically"));
    keys(&fx, "<Esc>");

    fx_destroy(&fx);

    Fx narrow = { 0 };
    fx_init_sized(&narrow, "hello\n", 8, 40);
    modern_look(&narrow, true);
    keys(&narrow, "g");
    fx_render(&narrow);
    TEST_ASSERT(grid_has(&narrow, "goto"));
    keys(&narrow, "<Esc>");
    fx_destroy(&narrow);
}

/** verify which-key register preview and option suppression. */
static void test_which_key_registers(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "alpha\nbeta\n", TALL, 80);
    modern_look(&fx, true);

    keys(&fx, "\"");
    fx_render(&fx);
    TEST_ASSERT(grid_has(&fx, "registers"));
    TEST_ASSERT(grid_has(&fx, "(no registers populated)"));

    keys(&fx, "<Esc>");
    fx_render(&fx);
    TEST_ASSERT(!grid_has(&fx, "(no registers populated)"));

    keys(&fx, "xy");
    keys(&fx, "jx\"ay");
    keys(&fx, "\"");
    fx_render(&fx);
    TEST_ASSERT(grid_has(&fx, "registers"));
    TEST_ASSERT(grid_has(&fx, "alpha\\n"));
    TEST_ASSERT(grid_has(&fx, "beta\\n"));

    keys(&fx, "<Esc>");
    fx_render(&fx);
    TEST_ASSERT(!grid_has(&fx, "registers"));

    keys(&fx, ":set nowhich_key<CR>");
    TEST_ASSERT(!fx.ws->options.ui.which_key);
    keys(&fx, "g");
    fx_render(&fx);
    TEST_ASSERT(!grid_has(&fx, "definition"));
    keys(&fx, "<Esc>");

    fx.ws->options.ui = ui_options_classic();
    TEST_ASSERT(!fx.ws->options.ui.which_key);
    keys(&fx, "\"");
    fx_render(&fx);
    TEST_ASSERT(!grid_has(&fx, "registers"));
    keys(&fx, "<Esc>");

    fx_destroy(&fx);
}

/** run all ui rendering unit tests. */
int main(void) {
    static const TestCase CASES[] = {
        { "tabline_active_inactive_modified", test_tabline_states },
        { "tabline_modes_diagnostics", test_tabline_modes_diag },
        { "tabline_overflow", test_tabline_overflow },
        { "gutter_relative_cursorline", test_gutter_cursorline },
        { "indent_guides", test_indent_guides },
        { "statusline_drop_order", test_statusline_drops },
        { "statusline_render", test_statusline_widths },
        { "clock_injected", test_clock_is_injected },
        { "git_head", test_git_head_variants },
        { "command_feedback", test_command_feedback },
        { "inlay_layout_cursor", test_inlay_layout_cursor },
        { "inlay_wrap_insert", test_inlay_wrap_insert },
        { "inlay_kind_colors_fallback", test_inlay_kind_colors },
        { "inlay_remap_refresh", test_inlay_remap_refresh },
        { "ui_options", test_ui_options_roundtrip },
        { "icons_one_cell", test_icons_one_cell },
        { "which_key_prefix_menus", test_which_key_menus },
        { "which_key_registers", test_which_key_registers },
    };
    test_run_all(CASES, static_cast(u32, sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
