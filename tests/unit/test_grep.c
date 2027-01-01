/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2027-01-01
 */
#include "buffer/buffer.h"
#include "cmd_registry.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "editor_test_util.h"
#include "fault_allocator.h"
#include "grep.h"
#include "picker.h"
#include "render.h"
#include "selection/selection.h"
#include "term/grid.h"
#include "term/input.h"
#include "test_harness.h"
#include "ui/theme.h"
#include "workspace_internal.h"

#include <stdio.h>
#include <string.h>

static constexpr u64 TEST_ARENA_CAP = 128ULL * 1024ULL;
static constexpr u64 UNLIMITED_BUDGET = UINT64_MAX;
static constexpr u64 GREP_OOM_POINTS = 1000U;

/**
 * write raw bytes to path, aborting the test on any I/O failure.
 *
 * @param path nul-terminated filesystem path to create or truncate.
 * @param data raw byte pointer to write.
 * @param length byte count to write.
 */
static void write_raw_file(const char* path, const void* data, usize length) {
    FILE* file = fopen(path, "wb");
    TEST_ASSERT(file != nullptr);
    if (length > 0U) {
        TEST_ASSERT(fwrite(data, 1U, length, file) == length);
    }
    TEST_ASSERT(fclose(file) == 0);
}

/**
 * write a nul-terminated C string to path.
 *
 * @param path nul-terminated filesystem path to create or truncate.
 * @param text nul-terminated string content.
 */
static void write_text_file(const char* path, const char* text) {
    write_raw_file(path, text, strlen(text));
}

/**
 * format dir/name into a caller-owned fixed path buffer.
 *
 * @param out destination buffer receiving the nul-terminated path.
 * @param capacity byte capacity of out.
 * @param directory directory path buffer without trailing slash.
 * @param name relative filename.
 */
static void join_cpath(char* out, usize capacity, const ByteBuffer* directory, const char* name) {
    ByteSlice dir_slice = byte_buffer_slice(directory);
    u64 name_len = strlen(name);
    TEST_ASSERT(dir_slice.len + 1U + name_len + 1U <= capacity);
    memcpy(out, dir_slice.ptr, dir_slice.len);
    out[dir_slice.len] = '/';
    memcpy(out + dir_slice.len + 1U, name, name_len);
    out[dir_slice.len + 1U + name_len] = '\0';
}

/**
 * return true when haystack contains the literal substring needle.
 *
 * @param haystack byte slice to search.
 * @param needle nul-terminated substring.
 * @return true when needle appears inside haystack.
 */
static bool slice_has(ByteSlice haystack, const char* needle) {
    ByteSlice sub = slice_from_cstr(needle);
    if (sub.len == 0U) {
        return true;
    }
    if (sub.len > haystack.len) {
        return false;
    }
    u64 last = haystack.len - sub.len;
    for (u64 index = 0U; index <= last; index += 1U) {
        if (memcmp(haystack.ptr + index, sub.ptr, sub.len) == 0) {
            return true;
        }
    }
    return false;
}

typedef struct {
    u16 row;
    u16 from_col;
    u16 to_col;
} GridRowSpan;

/**
 * check whether any cell inside span matches the vertical box-drawing divider glyph.
 *
 * @param grid rendered cell grid.
 * @param span target row and half-open column range.
 * @return true when a vertical separator glyph is found inside the column range.
 */
static bool row_has_vbar(const CellGrid* grid, GridRowSpan span) {
    const u8 vbar[3] = { 0xE2U, 0x94U, 0x82U };
    ByteSlice want = slice_from_parts(vbar, sizeof(vbar));
    for (u16 col = span.from_col; col < span.to_col; col += 1U) {
        ByteSlice got = cell_grid_cell_bytes(grid, cell_grid_at(grid, span.row, col));
        if (slice_eq(got, want)) {
            return true;
        }
    }
    return false;
}

/**
 * check whether the rendered characters inside span contain needle.
 *
 * @param grid rendered cell grid.
 * @param span target row and half-open column range.
 * @param needle nul-terminated ASCII substring to locate.
 * @return true when needle appears in the extracted row text.
 */
static bool row_span_has(const CellGrid* grid, GridRowSpan span, const char* needle) {
    u8 text[256];
    u64 len = 0U;
    for (u16 col = span.from_col; col < span.to_col && len < sizeof(text); col += 1U) {
        ByteSlice bytes = cell_grid_cell_bytes(grid, cell_grid_at(grid, span.row, col));
        if (bytes.len == 1U) {
            text[len] = bytes.ptr[0];
            len += 1U;
        } else if (bytes.len == 0U) {
            text[len] = ' ';
            len += 1U;
        }
    }
    return slice_has(slice_from_parts(text, len), needle);
}

/**
 * run grep_step until the active grep scan completes.
 *
 * @param workspace owner of the active grep job.
 */
static void drain_grep(Workspace* workspace) {
    u32 guard = 0U;
    while (grep_is_active(workspace)) {
        TEST_ASSERT(grep_step(workspace, fs_monotonic_ns(), UNLIMITED_BUDGET) == STATUS_OK);
        guard += 1U;
        TEST_ASSERT(guard < 1000U);
    }
}

/**
 * populate a temporary directory with source, ignored, and binary fixture files.
 *
 * @param scratch arena used for temp directory creation.
 * @param allocator allocator owning the returned directory path buffer.
 * @return directory path buffer owned by caller.
 */
static ByteBuffer* make_fixture_dir(Arena* scratch, Allocator allocator) {
    ByteBuffer* dir = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator, 0U, &dir) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, dir) == STATUS_OK);

    char path[512];
    join_cpath(path, sizeof(path), dir, ".gitignore");
    write_text_file(path, "ignored.c\n");

    join_cpath(path, sizeof(path), dir, "alpha.c");
    write_text_file(path, "int main(void) {\n    return needle_one();\n}\n");

    join_cpath(path, sizeof(path), dir, "beta.c");
    write_text_file(path, "void helper(void) {\n  int value = 42;\n    needle_two();\n}\n");

    join_cpath(path, sizeof(path), dir, "ignored.c");
    write_text_file(path, "int ignored = needle_secret();\n");

    join_cpath(path, sizeof(path), dir, "blob.bin");
    const u8 bin_bytes[] = { 'n', 'e', 'e', 'd', 'l', 'e', '_', 'b', 'i', 'n', 0U, 'x' };
    write_raw_file(path, bin_bytes, sizeof(bin_bytes));
    return dir;
}

/**
 * remove fixture files and the temporary directory.
 *
 * @param scratch arena used for unlink calls.
 * @param directory fixture directory path buffer.
 */
static void cleanup_fixture_dir(Arena* scratch, ByteBuffer* directory) {
    const char* names[] = { ".gitignore", "alpha.c", "beta.c", "ignored.c", "blob.bin" };
    char path[512];
    for (u64 index = 0U; index < sizeof(names) / sizeof(names[0]); index += 1U) {
        join_cpath(path, sizeof(path), directory, names[index]);
        static_cast(void, fs_unlink(scratch, slice_from_cstr(path)));
    }
    static_cast(void, fs_remove_dir(scratch, byte_buffer_slice(directory)));
    byte_buffer_destroy(directory);
}

/**
 * find the index of the first grep match whose label contains needle, or UINT32_MAX.
 *
 * @param picker picker state to search.
 * @param needle nul-terminated substring to locate.
 * @return zero-based match index, or UINT32_MAX when absent.
 */
static u32 find_match_containing(const PickerState* picker, const char* needle) {
    u32 count = picker_match_count(picker);
    for (u32 index = 0U; index < count; index += 1U) {
        const PickerItem* item = picker_item_at(picker, picker_match_at(picker, index)->item_idx);
        if (slice_has(picker_item_label(picker, item), needle)) {
            return index;
        }
    }
    return UINT32_MAX;
}

/**
 * verify multi-file regex grep, exact line/col, trimmed snippet, .gitignore, and binary skipping.
 */
static void test_grep_filters(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(TEST_ARENA_CAP, &scratch) == STATUS_OK);
    Allocator alloc = fault_allocator_iface(&fault);
    ByteBuffer* dir = make_fixture_dir(scratch, alloc);

    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 100U };
    TEST_ASSERT(ws_create(alloc, scratch, open, &ws) == STATUS_OK);
    TEST_ASSERT(cmd_reg_find(ws_commands(ws), SLICE_LIT("grep")) != nullptr);

    TEST_ASSERT(
        grep_open(ws, scratch, SLICE_LIT("needle_[a-z]+"), byte_buffer_slice(dir)) == STATUS_OK
    );
    drain_grep(ws);

    TEST_ASSERT(ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(ws->picker.kind == PICKER_GREP);
    TEST_ASSERT(picker_match_count(&ws->picker) == 2U);
    TEST_ASSERT(find_match_containing(&ws->picker, "needle_secret") == UINT32_MAX);
    TEST_ASSERT(find_match_containing(&ws->picker, "needle_bin") == UINT32_MAX);

    u32 alpha_idx = find_match_containing(&ws->picker, "alpha.c:2:12: return needle_one();");
    TEST_ASSERT(alpha_idx != UINT32_MAX);
    u32 beta_idx = find_match_containing(&ws->picker, "beta.c:3:5: needle_two();");
    TEST_ASSERT(beta_idx != UINT32_MAX);

    const PickerItem* alpha_item =
        picker_item_at(&ws->picker, picker_match_at(&ws->picker, alpha_idx)->item_idx);
    TEST_ASSERT(alpha_item->line == 2U);
    TEST_ASSERT(alpha_item->col == 12U);

    TEST_ASSERT(picker_click(ws, scratch, beta_idx, true) == STATUS_OK);
    TEST_ASSERT(ws->modal.mode == MODE_NORMAL);
    const Buffer* opened = ws_focused_buffer_const(ws)->buf;
    TEST_ASSERT(slice_has(buffer_file_path(opened), "beta.c"));
    u64 cursor_byte = sel_set_primary(ws_focused_view_const(ws)->sel).head;
    u64 line = 0U;
    u64 line_start = 0U;
    TEST_ASSERT(buffer_line_at(opened, cursor_byte, &line, &line_start) == STATUS_OK);
    TEST_ASSERT(line + 1U == 3U);
    TEST_ASSERT(cursor_byte - line_start + 1U == 5U);

    ws_destroy(ws);
    cleanup_fixture_dir(scratch, dir);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify invalid regex patterns report an error cleanly without crashing or leaking.
 */
static void test_grep_invalid_regex(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(TEST_ARENA_CAP, &scratch) == STATUS_OK);
    Allocator alloc = fault_allocator_iface(&fault);
    ByteBuffer* dir = make_fixture_dir(scratch, alloc);

    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(alloc, scratch, open, &ws) == STATUS_OK);

    ExecStatus st = grep_open(ws, scratch, SLICE_LIT("[unclosed"), byte_buffer_slice(dir));
    TEST_ASSERT(st == STATUS_ERR_INVALID);
    TEST_ASSERT(ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!grep_is_active(ws));
    ByteSlice msg = slice_from_parts(ws->msg_log->message, ws->msg_log->message_len);
    TEST_ASSERT(slice_has(msg, "grep:"));

    TEST_ASSERT(grep_open(ws, scratch, slice_empty(), byte_buffer_slice(dir)) == STATUS_OK);
    TEST_ASSERT(ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(ws->picker.kind == PICKER_GREP);
    TEST_ASSERT(grep_restart_query(ws, scratch, SLICE_LIT("(bad")) == STATUS_OK);
    TEST_ASSERT(ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(picker_match_count(&ws->picker) == 0U);
    msg = slice_from_parts(ws->msg_log->message, ws->msg_log->message_len);
    TEST_ASSERT(slice_has(msg, "grep:"));

    picker_close(ws);
    TEST_ASSERT(!grep_is_active(ws));
    ws_destroy(ws);
    cleanup_fixture_dir(scratch, dir);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/** verify the wide preview divider, header, code, and selected highlight. */
static void check_wide_preview(const Workspace* workspace, const CellGrid* grid) {
    bool saw_sep = false;
    bool saw_header = false;
    bool saw_code = false;
    bool saw_highlight = false;
    CellColor cursor_bg = theme_role_color(workspace->theme, THEME_ROLE_CURSORLINE_BG);
    if (color_is_default(cursor_bg)) {
        cursor_bg = theme_role_color(workspace->theme, THEME_ROLE_PICKER_SEL_BG);
    }
    for (u16 row = 5U; row < 20U; row += 1U) {
        GridRowSpan sep_span = { .row = row, .from_col = 45U, .to_col = 55U };
        GridRowSpan preview_span = { .row = row, .from_col = 50U, .to_col = 90U };
        if (row_has_vbar(grid, sep_span)) {
            saw_sep = true;
        }
        if (row_span_has(grid, preview_span, "alpha.c:2")) {
            saw_header = true;
        }
        if (row_span_has(grid, preview_span, "return needle_one();")) {
            saw_code = true;
            const Cell* cell = cell_grid_at(grid, row, 55U);
            if (color_eq(cell->bg, cursor_bg)) {
                saw_highlight = true;
            }
        }
    }
    TEST_ASSERT(saw_sep);
    TEST_ASSERT(saw_header);
    TEST_ASSERT(saw_code);
    TEST_ASSERT(saw_highlight);
}

/** verify narrow layout keeps preview out of the picker pane. */
static void check_narrow_preview(const CellGrid* grid) {
    bool narrow_split = false;
    for (u16 row = 5U; row < 20U; row += 1U) {
        GridRowSpan sep_span = { .row = row, .from_col = 25U, .to_col = 35U };
        if (row_has_vbar(grid, sep_span)) {
            narrow_split = true;
        }
    }
    TEST_ASSERT(!narrow_split);
}

/**
 * verify wide picker renders a split syntax-highlighted preview pane and narrow picker stays
 * single-column.
 */
static void test_picker_preview(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(TEST_ARENA_CAP, &scratch) == STATUS_OK);
    Allocator alloc = fault_allocator_iface(&fault);
    ByteBuffer* dir = make_fixture_dir(scratch, alloc);

    Workspace* ws = nullptr;
    WsOpenSpec wide = { .rows = 24U, .cols = 100U };
    TEST_ASSERT(ws_create(alloc, scratch, wide, &ws) == STATUS_OK);
    TEST_ASSERT(
        grep_open(ws, scratch, SLICE_LIT("needle_one"), byte_buffer_slice(dir)) == STATUS_OK
    );
    drain_grep(ws);
    TEST_ASSERT(picker_match_count(&ws->picker) == 1U);

    CellGrid* wide_grid = nullptr;
    TEST_ASSERT(cell_grid_create(alloc, 24U, 100U, &wide_grid) == STATUS_OK);
    RenderCursor cursor = { 0 };
    TEST_ASSERT(render_workspace(ws, wide_grid, scratch, &cursor) == STATUS_OK);

    check_wide_preview(ws, wide_grid);
    cell_grid_destroy(wide_grid);

    ws_resize(ws, 24U, 60U);
    CellGrid* narrow_grid = nullptr;
    TEST_ASSERT(cell_grid_create(alloc, 24U, 60U, &narrow_grid) == STATUS_OK);
    TEST_ASSERT(render_workspace(ws, narrow_grid, scratch, &cursor) == STATUS_OK);
    check_narrow_preview(narrow_grid);
    cell_grid_destroy(narrow_grid);

    picker_close(ws);
    TEST_ASSERT(ws->picker.preview == nullptr);
    ws_destroy(ws);
    cleanup_fixture_dir(scratch, dir);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify Space / opens the live grep picker and Escape cancels cleanly with zero leaks.
 */
static void test_grep_cancel(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello world\n", 24U, 80U);
    fx_send(
        &fx, (InputEvent){ .kind = INPUT_EVENT_KEY,
                           .as.key = { .code = KEY_CODEPOINT, .codepoint = ' ' } }
    );
    fx_send(
        &fx, (InputEvent){ .kind = INPUT_EVENT_KEY,
                           .as.key = { .code = KEY_CODEPOINT, .codepoint = '/' } }
    );
    TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws->picker.kind == PICKER_GREP);
    fx_send(&fx, (InputEvent){ .kind = INPUT_EVENT_KEY, .as.key = { .code = KEY_ESC } });
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!grep_is_active(fx.ws));
    fx_destroy(&fx);
}

/**
 * return true when data is syntactically valid UTF-8 with no split codepoint at the end.
 *
 * @param data byte slice to validate.
 * @return true when all UTF-8 sequences are complete and well formed.
 */
static bool is_valid_utf8(ByteSlice data) {
    u64 idx = 0U;
    while (idx < data.len) {
        u8 b0 = data.ptr[idx];
        u64 need = 0U;
        if (b0 < 0x80U) {
            need = 1U;
        } else if ((b0 & 0xE0U) == 0xC0U) {
            need = 2U;
        } else if ((b0 & 0xF0U) == 0xE0U) {
            need = 3U;
        } else if ((b0 & 0xF8U) == 0xF0U) {
            need = 4U;
        } else {
            return false;
        }
        if (idx + need > data.len) {
            return false;
        }
        for (u64 k = 1U; k < need; k += 1U) {
            if ((data.ptr[idx + k] & 0xC0U) != 0x80U) {
                return false;
            }
        }
        idx += need;
    }
    return true;
}

/**
 * verify grep snippet truncation backs off to a UTF-8 codepoint boundary.
 */
static void test_grep_utf8(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(TEST_ARENA_CAP, &scratch) == STATUS_OK);
    Allocator alloc = fault_allocator_iface(&fault);
    ByteBuffer* dir = nullptr;
    TEST_ASSERT(byte_buffer_create(alloc, 0U, &dir) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, dir) == STATUS_OK);

    u8 line[200];
    memset(line, 'a', 159U);
    line[159U] = 0xC3U;
    line[160U] = 0xA9U;
    memset(line + 161U, 'z', 30U);
    line[191U] = '\n';
    char path[512];
    join_cpath(path, sizeof(path), dir, "utf8.txt");
    write_raw_file(path, line, 192U);

    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 100U };
    TEST_ASSERT(ws_create(alloc, scratch, open, &ws) == STATUS_OK);
    TEST_ASSERT(grep_open(ws, scratch, SLICE_LIT("aaaa"), byte_buffer_slice(dir)) == STATUS_OK);
    drain_grep(ws);
    TEST_ASSERT(picker_match_count(&ws->picker) == 1U);
    const PickerItem* item =
        picker_item_at(&ws->picker, picker_match_at(&ws->picker, 0U)->item_idx);
    ByteSlice label = picker_item_label(&ws->picker, item);
    TEST_ASSERT(is_valid_utf8(label));
    TEST_ASSERT(slice_has(label, "utf8.txt:1:1: "));

    picker_close(ws);
    ws_destroy(ws);
    static_cast(void, fs_unlink(scratch, slice_from_cstr(path)));
    static_cast(void, fs_remove_dir(scratch, byte_buffer_slice(dir)));
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/** verify the rendered filename cluster and original preview text. */
static void check_utf8_preview(const CellGrid* grid, ByteSlice cluster) {
    bool saw_header = false;
    bool saw_old = false;
    for (u16 row = 5U; row < 20U; row += 1U) {
        GridRowSpan preview = { .row = row, .from_col = 50U, .to_col = 95U };
        for (u16 col = preview.from_col; col < preview.to_col; col += 1U) {
            ByteSlice got = cell_grid_cell_bytes(grid, cell_grid_at(grid, row, col));
            if (slice_eq(got, cluster)) {
                saw_header = true;
            }
        }
        if (row_span_has(grid, preview, "token_aaa")) {
            saw_old = true;
        }
    }
    TEST_ASSERT(saw_header);
    TEST_ASSERT(saw_old);
}

/** apply equal-length edits and verify each preview cache revision. */
static void check_cache_edits(
    Workspace* workspace,
    CellGrid* grid,
    Arena* scratch,
    RenderCursor* cursor,
    BufferId opened_id
) {
    Buffer* buffer = ws_slot_mut(workspace, opened_id)->buf;
    BufferApplySpec first_edit = {
        .offset = 10U,
        .delete_length = 3U,
        .text = SLICE_LIT("bbb"),
        .pre_selection = slice_empty(),
        .post_selection = slice_empty(),
    };
    TEST_ASSERT(buffer_apply_edit(buffer, first_edit, nullptr) == STATUS_OK);
    TEST_ASSERT(buffer_is_dirty(buffer));
    TEST_ASSERT(render_workspace(workspace, grid, scratch, cursor) == STATUS_OK);
    bool saw_mid = false;
    for (u16 row = 5U; row < 20U; row += 1U) {
        GridRowSpan preview = { .row = row, .from_col = 50U, .to_col = 95U };
        if (row_span_has(grid, preview, "token_bbb")) {
            saw_mid = true;
        }
    }
    TEST_ASSERT(saw_mid);

    BufferApplySpec second_edit = {
        .offset = 10U,
        .delete_length = 3U,
        .text = SLICE_LIT("ccc"),
        .pre_selection = slice_empty(),
        .post_selection = slice_empty(),
    };
    TEST_ASSERT(buffer_apply_edit(buffer, second_edit, nullptr) == STATUS_OK);
    TEST_ASSERT(buffer_is_dirty(buffer));
    TEST_ASSERT(render_workspace(workspace, grid, scratch, cursor) == STATUS_OK);
    bool saw_new = false;
    bool still_old = false;
    for (u16 row = 5U; row < 20U; row += 1U) {
        GridRowSpan preview = { .row = row, .from_col = 50U, .to_col = 95U };
        if (row_span_has(grid, preview, "token_ccc")) {
            saw_new = true;
        }
        if (row_span_has(grid, preview, "token_bbb")) {
            still_old = true;
        }
    }
    TEST_ASSERT(saw_new);
    TEST_ASSERT(!still_old);
}

/**
 * verify picker preview renders multi-byte UTF-8 headers cleanly and invalidates cache on
 * same-length dirty buffer edits.
 */
static void test_preview_utf8(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(TEST_ARENA_CAP, &scratch) == STATUS_OK);
    Allocator alloc = fault_allocator_iface(&fault);
    ByteBuffer* dir = nullptr;
    TEST_ASSERT(byte_buffer_create(alloc, 0U, &dir) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, dir) == STATUS_OK);

    const char* name = "caf\xC3\xA9.c";
    char path[512];
    join_cpath(path, sizeof(path), dir, name);
    write_text_file(path, "int token_aaa = 1;\n");

    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 100U };
    TEST_ASSERT(ws_create(alloc, scratch, open, &ws) == STATUS_OK);
    BufferId opened_id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(ws, scratch, slice_from_cstr(path), &opened_id) == STATUS_OK);
    TEST_ASSERT(grep_open(ws, scratch, SLICE_LIT("token_"), byte_buffer_slice(dir)) == STATUS_OK);
    drain_grep(ws);
    TEST_ASSERT(picker_match_count(&ws->picker) == 1U);

    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(alloc, 24U, 100U, &grid) == STATUS_OK);
    RenderCursor cursor = { 0 };
    TEST_ASSERT(render_workspace(ws, grid, scratch, &cursor) == STATUS_OK);

    const u8 e_acute[2] = { 0xC3U, 0xA9U };
    ByteSlice want_cluster = slice_from_parts(e_acute, sizeof(e_acute));
    check_utf8_preview(grid, want_cluster);
    check_cache_edits(ws, grid, scratch, &cursor, opened_id);

    cell_grid_destroy(grid);
    picker_close(ws);
    ws_destroy(ws);
    static_cast(void, fs_unlink(scratch, slice_from_cstr(path)));
    static_cast(void, fs_remove_dir(scratch, byte_buffer_slice(dir)));
    byte_buffer_destroy(dir);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify a project search that runs out of memory ends instead of trying the same file forever.
 */
static void test_grep_oom(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(TEST_ARENA_CAP, &scratch) == STATUS_OK);
    Allocator alloc = fault_allocator_iface(&fault);
    ByteBuffer* dir = make_fixture_dir(scratch, alloc);
    ExecStatus status = STATUS_ERR_OOM;
    u64 point = 0U;
    for (; status != STATUS_OK; point += 1U) {
        TEST_ASSERT(status == STATUS_ERR_OOM);
        TEST_ASSERT(point < GREP_OOM_POINTS);
        Workspace* ws = nullptr;
        WsOpenSpec open = { .rows = 24U, .cols = 100U };
        TEST_ASSERT(ws_create(alloc, scratch, open, &ws) == STATUS_OK);
        fault_allocator_arm(&fault, point);
        status = grep_open(ws, scratch, SLICE_LIT("needle_[a-z]+"), byte_buffer_slice(dir));
        fault_allocator_disarm(&fault);
        if (status != STATUS_OK) {
            TEST_ASSERT(!grep_is_active(ws));
        }
        ws_destroy(ws);
    }
    TEST_ASSERT(point > 1U);

    cleanup_fixture_dir(scratch, dir);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/** register and run grep and preview behavior tests. */
int main(void) {
    test_grep_filters();
    test_grep_invalid_regex();
    test_picker_preview();
    test_grep_utf8();
    test_preview_utf8();
    test_grep_cancel();
    test_grep_oom();
    return 0;
}
