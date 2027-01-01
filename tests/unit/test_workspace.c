/*
 * author: Walter Linhares
 * created: 2026-10-25
 * modified: 2027-01-01
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "snippet.h"
#include "workspace_internal.h"
#include "selection/selection.h"
#include "term/layout.h"
#include "editor_test_util.h"
#include "fault_allocator.h"
#include "test_harness.h"

#include <stdio.h>
#include <string.h>

constexpr u64 RELOAD_OOM_POINTS = 4096U;

typedef struct {
    Arena* scratch;
    ByteBuffer* dir;
    ByteBuffer* path;
} Tmp;

/** prepare a unique temporary directory and owned path buffers. */
static void temp_init(Tmp* fixture) {
    *fixture = (Tmp){ 0 };
    TEST_ASSERT(arena_create(1U << 16, &fixture->scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &fixture->dir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &fixture->path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(fixture->scratch, fixture->dir) == STATUS_OK);
}

/** build a borrowed path slice that is not null-terminated.
 *
 * the slice remains valid until the fixture path buffer is changed.
 *
 * @param fixture owner of the path storage
 * @param name relative file name to append
 * @return borrowed path bytes without a trailing null byte
 */
static ByteSlice temp_path(Tmp* fixture, const char* name) {
    byte_buffer_clear(fixture->path);
    TEST_ASSERT(byte_buffer_append(fixture->path, byte_buffer_slice(fixture->dir)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(fixture->path, SLICE_LIT("/")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(fixture->path, slice_from_cstr(name)) == STATUS_OK);
    return byte_buffer_slice(fixture->path);
}

/** replace path storage with the exact capacity needed for one path.
 *
 * @param fixture owner of the replaceable path buffer
 * @param name relative file name to size
 * @return exact capacity required for path bytes without a terminator
 */
static u64 temp_set_exact(Tmp* fixture, const char* name) {
    u64 needed = byte_buffer_length(fixture->dir) + 1U + slice_from_cstr(name).len;
    byte_buffer_destroy(fixture->path);
    fixture->path = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), needed, &fixture->path) == STATUS_OK);
    TEST_ASSERT(byte_buffer_capacity(fixture->path) == needed);
    return needed;
}

/** add a terminator before borrowing the current path storage.
 *
 * appending may relocate the buffer, so the returned pointer is acquired only after growth.
 * it remains valid until the fixture path buffer is changed.
 *
 * @param fixture owner of the path storage
 * @param name relative file name to append
 * @return borrowed null-terminated path pointer
 */
static const char* temp_path_cstr(Tmp* fixture, const char* name) {
    temp_path(fixture, name);
    TEST_ASSERT(byte_buffer_append(fixture->path, SLICE_LIT("\0")) == STATUS_OK);
    return reinterpret_cast(const char*, byte_buffer_data(fixture->path));
}

/** write fixture text to one file in the temporary directory. */
static void temp_write(Tmp* fixture, const char* name, const char* text) {
    const char* path = temp_path_cstr(fixture, name);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fputs(text, f) >= 0);
    TEST_ASSERT(fclose(f) == 0);
}

/** compare one file with its expected byte contents. */
static bool temp_matches(Tmp* fixture, const char* name, const char* expect) {
    const char* path = temp_path_cstr(fixture, name);
    u8 got[256];
    FILE* f = fopen(path, "rb");
    TEST_ASSERT(f != nullptr);
    u64 n = static_cast(u64, fread(got, 1, sizeof(got), f));
    TEST_ASSERT(fclose(f) == 0);
    return slice_eq(slice_from_parts(got, n), slice_from_cstr(expect));
}

/** remove fixture files and release all temporary resources. */
static void temp_cleanup(Tmp* fixture, const char* const* names, u32 count) {
    for (u32 i = 0; i < count; i += 1U) {
        TEST_ASSERT(fs_unlink(fixture->scratch, temp_path(fixture, names[i])) == STATUS_OK);
    }
    TEST_ASSERT(fs_remove_dir(fixture->scratch, byte_buffer_slice(fixture->dir)) == STATUS_OK);
    byte_buffer_destroy(fixture->path);
    byte_buffer_destroy(fixture->dir);
    arena_destroy(fixture->scratch);
}

/** split one workspace view and return the created view identifier. */
static ViewId split_view(Fx* fx, ViewId from, SplitKind kind) {
    ViewId out = VIEW_NULL;
    TEST_ASSERT(ws_split(fx->ws, from, kind, BUFFER_NULL, &out) == STATUS_OK);
    TEST_ASSERT(!view_id_is_null(out));
    return out;
}

/** return the current rectangle for one workspace view. */
static ViewRect view_rect(const Fx* fx, ViewId id) {
    return ws_view_const(fx->ws, id)->rect;
}

/** compare a rectangle with expected coordinates and dimensions. */
static bool rect_matches(ViewRect rect, u16 left, u16 top, u16 width, u16 height) {
    return rect.x == left && rect.y == top && rect.w == width && rect.h == height;
}

/** report whether two rectangles share any screen cells. */
static bool rect_overlap(ViewRect left, ViewRect right) {
    return static_cast(u32, left.x) < static_cast(u32, right.x) + right.w
           && static_cast(u32, right.x) < static_cast(u32, left.x) + left.w
           && static_cast(u32, left.y) < static_cast(u32, right.y) + right.h
           && static_cast(u32, right.y) < static_cast(u32, left.y) + left.h;
}

/** check each view rectangle, selection, and border invariant. */
static void check_view_layout(const Workspace* workspace, u16 area_h, u32 split_limit) {
    for (ViewId current = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(current);
         current = ws_next_view(workspace, current)) {
        const View* view = ws_view_const(workspace, current);
        TEST_ASSERT(static_cast(u32, view->rect.x) + view->rect.w <= workspace->view_dims.cols);
        TEST_ASSERT(static_cast(u32, view->rect.y) + view->rect.h <= area_h);
        TEST_ASSERT(sel_set_count(view->sel) >= 1 && sel_set_is_normalized(view->sel));
        TEST_ASSERT(
            byte_buffer_length(view->goals.cols)
            == sel_set_count(view->sel) * static_cast(u64, sizeof(u32))
        );
        TEST_ASSERT(
            sel_end(sel_set_items(view->sel)[sel_set_count(view->sel) - 1U])
            <= buffer_total_bytes(ws_buffer_const(workspace, view->buffer)->buf)
        );
        for (ViewId other = ws_next_view(workspace, current); !view_id_is_null(other);
             other = ws_next_view(workspace, other)) {
            TEST_ASSERT(!rect_overlap(view->rect, ws_view_const(workspace, other)->rect));
        }
        for (u32 index = 1; index < split_limit; index += 1U) {
            if (!session_split_live(workspace->session, index)) {
                continue;
            }
            const SplitNode* node = ws_split_node_const(workspace, (SplitId){ .raw = index });
            if (node->kind == SPLIT_VERTICAL && node->has_border) {
                ViewRect bar = {
                    .x = node->border_x, .y = node->rect.y, .w = 1, .h = node->rect.h
                };
                TEST_ASSERT(!rect_overlap(view->rect, bar));
            }
        }
    }
}

/** assert split-tree, selection, and visible-layout invariants. */
static void check_workspace(const Workspace* workspace) {
    u32 views = ws_view_count(workspace);
    TEST_ASSERT(views >= 1);
    TEST_ASSERT(session_split_count(workspace->session) == 2U * views - 1U);
    TEST_ASSERT(session_view_live(workspace->session, session_focus(workspace->session).raw));
    u32 leaves = 0;
    u32 split_limit = session_split_cap(workspace->session);
    for (u32 i = 1; i < split_limit; i += 1U) {
        if (!session_split_live(workspace->session, i)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(workspace, (SplitId){ .raw = i });
        if (node->kind == SPLIT_LEAF) {
            leaves += 1U;
            TEST_ASSERT(ws_view_const(workspace, node->view)->leaf.raw == i);
            TEST_ASSERT(split_id_is_null(node->first) && split_id_is_null(node->second));
        } else {
            TEST_ASSERT(
                split_id_eq(ws_split_node_const(workspace, node->first)->parent, (SplitId){ i })
            );
            TEST_ASSERT(
                split_id_eq(ws_split_node_const(workspace, node->second)->parent, (SplitId){ i })
            );
        }
        if (split_id_eq((SplitId){ i }, session_root(workspace->session))) {
            TEST_ASSERT(split_id_is_null(node->parent));
        }
    }
    TEST_ASSERT(leaves == views);
    u16 area_h = 0;
    if (workspace->view_dims.rows > workspace->view_dims.reserved_rows) {
        area_h = u16_from_u32(
            static_cast(u32, workspace->view_dims.rows) - workspace->view_dims.reserved_rows
        );
    }
    check_view_layout(workspace, area_h, split_limit);
    const View* focus = ws_focused_view_const(workspace);
    if (workspace->view_dims.cols == 0) {
        return;
    }
    if (workspace->view_dims.rows <= workspace->view_dims.reserved_rows) {
        return;
    }
    TEST_ASSERT(ws_view_visible(focus));
}

/** verify scratch-buffer creation, cycling, and close lifecycle. */
static void test_open_lifecycle(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "abc", 10, 30);
    Workspace* ws = fx.ws;
    check_workspace(ws);
    TEST_ASSERT(ws_buffer_count(ws) == 1 && ws_view_count(ws) == 1);
    TEST_ASSERT(rect_matches(view_rect(&fx, session_focus(ws->session)), 0, 0, 30, 10));
    TEST_ASSERT(ws_split_node_const(ws, session_root(ws->session))->kind == SPLIT_LEAF);

    BufferId first = ws_next_buffer(ws, BUFFER_NULL);
    BufferId scratch = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(ws, &scratch) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(ws) == 2);
    TEST_ASSERT(buffer_id_eq(ws_next_buffer(ws, first), scratch));
    TEST_ASSERT(buffer_id_is_null(ws_next_buffer(ws, scratch)));
    TEST_ASSERT(buffer_id_eq(ws_buffer_cycle(ws, first, true), scratch));
    TEST_ASSERT(buffer_id_eq(ws_buffer_cycle(ws, scratch, true), first));
    TEST_ASSERT(buffer_id_eq(ws_buffer_cycle(ws, first, false), scratch));
    TEST_ASSERT(buffer_id_eq(ws_buffer_cycle(ws, scratch, false), first));

    TEST_ASSERT(ws_close_buffer(ws, scratch, false) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(ws) == 1);
    TEST_ASSERT(buffer_id_eq(ws_buffer_cycle(ws, first, true), first));
    TEST_ASSERT(buffer_id_eq(ws_buffer_cycle(ws, first, false), first));
    check_workspace(ws);
    fx_destroy(&fx);
}

/** verify writing and matching paths when their terminator forces buffer growth. */
static void test_path_growth(void) {
    Tmp fixture = { 0 };
    temp_init(&fixture);
    TEST_ASSERT(byte_buffer_reserve(fixture.path, 1) == STATUS_OK);
    u64 needed = byte_buffer_capacity(fixture.path) + 1U;
    u64 prefix = byte_buffer_length(fixture.dir) + 1U;
    if (needed <= prefix) {
        needed = prefix + 1U;
    }
    u64 name_len = needed - prefix;
    char name[128];
    TEST_ASSERT(name_len < sizeof(name));
    for (u64 index = 0; index < name_len; index += 1U) {
        name[index] = 'x';
    }
    name[name_len] = '\0';

    TEST_ASSERT(temp_set_exact(&fixture, name) == needed);
    temp_write(&fixture, name, "capacity edge\n");
    TEST_ASSERT(byte_buffer_capacity(fixture.path) > needed);

    TEST_ASSERT(temp_set_exact(&fixture, name) == needed);
    TEST_ASSERT(temp_matches(&fixture, name, "capacity edge\n"));
    TEST_ASSERT(byte_buffer_capacity(fixture.path) > needed);
    const char* names[] = { name };
    temp_cleanup(&fixture, names, 1);
}

/** verify real, symlink, and dotted paths reuse one opened buffer. */
static BufferId check_path_reuse(Workspace* workspace, Tmp* fixture, ByteBuffer* real_copy) {
    BufferId first = ws_focused_view(workspace)->buffer;
    BufferId again = BUFFER_NULL;
    TEST_ASSERT(
        ws_open_file(workspace, fixture->scratch, byte_buffer_slice(real_copy), &again) == STATUS_OK
    );
    TEST_ASSERT(buffer_id_eq(first, again));
    TEST_ASSERT(
        ws_open_file(workspace, fixture->scratch, temp_path(fixture, "link.txt"), &again)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_id_eq(first, again));
    ByteBuffer* dotted = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &dotted) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(dotted, byte_buffer_slice(fixture->dir)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(dotted, SLICE_LIT("/./a.txt")) == STATUS_OK);
    TEST_ASSERT(
        ws_open_file(workspace, fixture->scratch, byte_buffer_slice(dotted), &again) == STATUS_OK
    );
    TEST_ASSERT(buffer_id_eq(first, again));
    TEST_ASSERT(ws_buffer_count(workspace) == 1);
    byte_buffer_destroy(dotted);
    return first;
}

/** verify canonical paths reuse buffers and distinct paths open separately. */
static void test_open_reuse(void) {
    Tmp fixture = { 0 };
    temp_init(&fixture);
    temp_write(&fixture, "a.txt", "alpha\n");
    temp_write(&fixture, "b.txt", "beta\n");
    ByteBuffer* link = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &link) == STATUS_OK);
    ByteSlice real = temp_path(&fixture, "a.txt");
    ByteBuffer* real_copy = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &real_copy) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(real_copy, real) == STATUS_OK);
    ByteSlice link_path = temp_path(&fixture, "link.txt");
    TEST_ASSERT(
        fs_create_symlink(fixture.scratch, byte_buffer_slice(real_copy), link_path) == STATUS_OK
    );

    Fx fx = { 0 };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    TEST_ASSERT(cell_grid_create(test_allocator(), 8, 40, &fx.grid) == STATUS_OK);
    ByteSlice real_path = byte_buffer_slice(real_copy);
    TEST_ASSERT(
        ws_create(
            test_allocator(), fx.frame,
            (WsOpenSpec){ .paths = &real_path, .count = 1, .rows = 8, .cols = 40 }, &fx.ws
        )
        == STATUS_OK
    );
    Workspace* ws = fx.ws;
    BufferId a = check_path_reuse(ws, &fixture, real_copy);

    BufferId again = BUFFER_NULL;
    BufferId b = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(ws, fixture.scratch, temp_path(&fixture, "b.txt"), &b) == STATUS_OK);
    TEST_ASSERT(!buffer_id_eq(a, b) && ws_buffer_count(ws) == 2);
    expect_text_at(__LINE__, ws_buffer(ws, b)->buf, "beta\n");

    BufferId missing = BUFFER_NULL;
    BufferId missing_again = BUFFER_NULL;
    TEST_ASSERT(
        ws_open_file(ws, fixture.scratch, temp_path(&fixture, "new.txt"), &missing) == STATUS_OK
    );
    ByteSlice new_path = temp_path(&fixture, "new.txt");
    TEST_ASSERT(ws_open_file(ws, fixture.scratch, new_path, &missing_again) == STATUS_OK);
    TEST_ASSERT(buffer_id_eq(missing, missing_again) && ws_buffer_count(ws) == 3);
    TEST_ASSERT(buffer_total_bytes(ws_buffer(ws, missing)->buf) == 0);
    TEST_ASSERT(ws_open_file(ws, fixture.scratch, slice_empty(), &again) == STATUS_ERR_INVALID);
    TEST_ASSERT(
        ws_open_file(ws, fixture.scratch, slice_from_cstr("/"), &again) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(ws_buffer_count(ws) == 3);

    fx_destroy(&fx);
    byte_buffer_destroy(real_copy);
    byte_buffer_destroy(link);
    const char* names[] = { "a.txt", "b.txt", "link.txt" };
    temp_cleanup(&fixture, names, 3);
}

/** verify workspace creation rejects invalid paths and accepts no paths. */
static void check_open_errors(Arena* scratch, ByteSlice path) {
    Workspace* workspace = nullptr;
    ByteSlice bad[] = { path, slice_from_cstr("/") };
    TEST_ASSERT(
        ws_create(
            test_allocator(), scratch,
            (WsOpenSpec){ .paths = bad, .count = 2, .rows = 8, .cols = 40 }, &workspace
        )
        != STATUS_OK
    );
    TEST_ASSERT(
        ws_create(
            test_allocator(), scratch,
            (WsOpenSpec){ .paths = nullptr, .count = 0, .rows = 8, .cols = 40 }, &workspace
        )
        == STATUS_OK
    );
    TEST_ASSERT(ws_buffer_count(workspace) == 1);
    ws_destroy(workspace);
}

/** verify multi-file opening order and invalid-path handling. */
static void test_open_many(void) {
    Tmp fixture = { 0 };
    temp_init(&fixture);
    temp_write(&fixture, "a.txt", "alpha\n");
    temp_write(&fixture, "b.txt", "beta\n");
    temp_write(&fixture, "c.txt", "gamma\n");
    ByteBuffer* p0 = nullptr;
    ByteBuffer* p1 = nullptr;
    ByteBuffer* p2 = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &p0) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &p1) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &p2) == STATUS_OK);
    ByteSlice s = temp_path(&fixture, "a.txt");
    TEST_ASSERT(byte_buffer_append(p0, s) == STATUS_OK);
    s = temp_path(&fixture, "b.txt");
    TEST_ASSERT(byte_buffer_append(p1, s) == STATUS_OK);
    s = temp_path(&fixture, "c.txt");
    TEST_ASSERT(byte_buffer_append(p2, s) == STATUS_OK);
    ByteSlice paths[] = {
        byte_buffer_slice(p0),
        byte_buffer_slice(p1),
        byte_buffer_slice(p2),
        byte_buffer_slice(p1),
    };

    Workspace* ws = nullptr;
    TEST_ASSERT(
        ws_create(
            test_allocator(), fixture.scratch,
            (WsOpenSpec){ .paths = paths, .count = 4, .rows = 8, .cols = 40 }, &ws
        )
        == STATUS_OK
    );
    TEST_ASSERT(ws_buffer_count(ws) == 3 && ws_view_count(ws) == 1);
    BufferId shown = ws_focused_view(ws)->buffer;
    TEST_ASSERT(buffer_id_eq(shown, ws_next_buffer(ws, BUFFER_NULL)));
    expect_text_at(__LINE__, ws_buffer(ws, shown)->buf, "alpha\n");
    BufferId second = ws_buffer_cycle(ws, shown, true);
    expect_text_at(__LINE__, ws_buffer(ws, second)->buf, "beta\n");
    TEST_ASSERT(ws_bind_buffer(ws, session_focus(ws->session), second) == STATUS_OK);
    TEST_ASSERT(buffer_id_eq(ws_focused_view(ws)->buffer, second));
    check_workspace(ws);
    ws_destroy(ws);
    check_open_errors(fixture.scratch, paths[0]);

    byte_buffer_destroy(p0);
    byte_buffer_destroy(p1);
    byte_buffer_destroy(p2);
    const char* names[] = { "a.txt", "b.txt", "c.txt" };
    temp_cleanup(&fixture, names, 3);
}

/** verify dirty buffers reject unsafe close and force-close safely. */
static void test_close_buffer_rules(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "one two\n", 10, 30);
    Workspace* ws = fx.ws;
    BufferId a = BUFFER_NULL;
    if (session_focus(ws->session).raw != 0) {
        a = ws_focused_view(ws)->buffer;
    }
    BufferId b = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(ws, &b) == STATUS_OK);
    ViewId v1 = session_focus(ws->session);
    ViewId v2 = split_view(&fx, v1, SPLIT_VERTICAL);
    TEST_ASSERT(ws_bind_buffer(ws, v2, b) == STATUS_OK);

    keys(&fx, "ix<Esc>");
    TEST_ASSERT(buffer_id_eq(ws_view(ws, v2)->buffer, b));
    ws_focus_view(ws, v1);
    keys(&fx, "ix<Esc>");
    TEST_ASSERT(ws_buffer_dirty(ws, a));
    TEST_ASSERT(ws_close_buffer(ws, a, false) == STATUS_ERR_BUSY);
    TEST_ASSERT(ws_buffer_count(ws) == 2);
    TEST_ASSERT(ws_close_buffer(ws, a, true) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(ws) == 1);
    TEST_ASSERT(buffer_id_eq(ws_view(ws, v1)->buffer, b));
    TEST_ASSERT(buffer_id_eq(ws_view(ws, v2)->buffer, b));
    check_workspace(ws);

    TEST_ASSERT(ws_buffer_dirty(ws, b));
    TEST_ASSERT(ws_close_buffer(ws, b, false) == STATUS_ERR_BUSY);
    TEST_ASSERT(ws_close_buffer(ws, b, true) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(ws) == 1);
    BufferId fresh = ws_focused_view(ws)->buffer;
    TEST_ASSERT(!buffer_id_eq(fresh, b));
    TEST_ASSERT(buffer_id_eq(ws_view(ws, v2)->buffer, fresh));
    TEST_ASSERT(buffer_total_bytes(ws_buffer(ws, fresh)->buf) == 0);
    TEST_ASSERT(!ws_buffer_dirty(ws, fresh));
    check_workspace(ws);
    fx_destroy(&fx);
}

/** verify split views share a buffer but keep independent selections. */
static void test_split_selection(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "alpha beta\ngamma\n", 10, 41);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    keys(&fx, "w");
    SelectionSet* before = nullptr;
    TEST_ASSERT(sel_set_clone(test_allocator(), ws_view(ws, a)->sel, &before) == STATUS_OK);

    ViewId b = split_view(&fx, a, SPLIT_VERTICAL);
    check_workspace(ws);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), b));
    TEST_ASSERT(buffer_id_eq(ws_view(ws, a)->buffer, ws_view(ws, b)->buffer));
    TEST_ASSERT(ws_buffer_count(ws) == 1 && ws_view_count(ws) == 2);
    TEST_ASSERT(sel_set_equal(ws_view(ws, b)->sel, before));
    TEST_ASSERT(sel_set_equal(ws_view(ws, a)->sel, before));

    keys(&fx, "j");
    TEST_ASSERT(sel_set_equal(ws_view(ws, a)->sel, before));
    TEST_ASSERT(!sel_set_equal(ws_view(ws, b)->sel, before));

    const SplitNode* root = ws_split_node_const(ws, session_root(ws->session));
    TEST_ASSERT(root->kind == SPLIT_VERTICAL && root->ratio == WS_RATIO_HALF);
    TEST_ASSERT(split_id_eq(root->first, ws_view(ws, a)->leaf));
    TEST_ASSERT(split_id_eq(root->second, ws_view(ws, b)->leaf));

    BufferId other = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(ws, &other) == STATUS_OK);
    ViewId c = VIEW_NULL;
    TEST_ASSERT(ws_split(ws, b, SPLIT_HORIZONTAL, other, &c) == STATUS_OK);
    TEST_ASSERT(buffer_id_eq(ws_view(ws, c)->buffer, other));
    TEST_ASSERT(sel_set_count(ws_view(ws, c)->sel) == 1);
    TEST_ASSERT(sel_set_items(ws_view(ws, c)->sel)[0].head == 0);
    check_workspace(ws);
    sel_set_destroy(before);
    fx_destroy(&fx);
}

/** verify vertical split borders and resize geometry. */
static void test_vertical_split_rects(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 10, 41);
    ViewId a = session_focus(fx.ws->session);
    ViewId b = split_view(&fx, a, SPLIT_VERTICAL);
    TEST_ASSERT(rect_matches(view_rect(&fx, a), 0, 0, 20, 10));
    TEST_ASSERT(rect_matches(view_rect(&fx, b), 21, 0, 20, 10));
    const SplitNode* root = ws_split_node_const(fx.ws, session_root(fx.ws->session));
    TEST_ASSERT(root->has_border && root->border_x == 20);
    ViewRect text = ws_view_rect(ws_view_const(fx.ws, b));
    TEST_ASSERT(rect_matches(text, 21, 0, 20, 9));

    ws_resize(fx.ws, 10, 40);
    TEST_ASSERT(rect_matches(view_rect(&fx, a), 0, 0, 19, 10));
    TEST_ASSERT(rect_matches(view_rect(&fx, b), 20, 0, 20, 10));
    check_workspace(fx.ws);
    fx_destroy(&fx);
}

/** verify horizontal split geometry without a border row. */
static void test_horizontal_rects(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 11, 20);
    ViewId a = session_focus(fx.ws->session);
    ViewId b = split_view(&fx, a, SPLIT_HORIZONTAL);
    TEST_ASSERT(rect_matches(view_rect(&fx, a), 0, 0, 20, 5));
    TEST_ASSERT(rect_matches(view_rect(&fx, b), 0, 5, 20, 6));
    TEST_ASSERT(!ws_split_node_const(fx.ws, session_root(fx.ws->session))->has_border);
    TEST_ASSERT(rect_matches(ws_view_rect(ws_view_const(fx.ws, a)), 0, 0, 20, 4));
    check_workspace(fx.ws);
    fx_destroy(&fx);
}

/** verify nested rectangles cover the available workspace area. */
static void test_nested_rects(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 12, 41);
    ViewId a = session_focus(fx.ws->session);
    ViewId b = split_view(&fx, a, SPLIT_VERTICAL);
    ViewId c = split_view(&fx, b, SPLIT_HORIZONTAL);
    ViewId d = split_view(&fx, c, SPLIT_VERTICAL);
    TEST_ASSERT(rect_matches(view_rect(&fx, a), 0, 0, 20, 12));
    TEST_ASSERT(rect_matches(view_rect(&fx, b), 21, 0, 20, 6));
    TEST_ASSERT(rect_matches(view_rect(&fx, c), 21, 6, 9, 6));
    TEST_ASSERT(rect_matches(view_rect(&fx, d), 31, 6, 10, 6));
    u32 cells = 0;
    ViewId ids[] = { a, b, c, d };
    for (u32 i = 0; i < 4; i += 1U) {
        cells += static_cast(u32, view_rect(&fx, ids[i]).w) * view_rect(&fx, ids[i]).h;
    }
    TEST_ASSERT(cells + 12U + 6U == 41U * 12U);
    check_workspace(fx.ws);
    fx_destroy(&fx);
}

/** create four views using a stable split arrangement. */
static void build_four_views(Fx* fx) {
    ViewId a = session_focus(fx->ws->session);
    ViewId b = split_view(fx, a, SPLIT_VERTICAL);
    split_view(fx, b, SPLIT_HORIZONTAL);
    ws_focus_view(fx->ws, a);
    split_view(fx, a, SPLIT_HORIZONTAL);
}

/** check minimum dimensions for each visible view. */
static void check_view_sizes(const Fx* fx, const ViewId* ids, u32 count) {
    for (u32 index = 0; index < count; index += 1U) {
        const View* view = ws_view_const(fx->ws, ids[index]);
        TEST_ASSERT(view->rect.h >= WS_MIN_VIEW_ROWS || !ws_view_visible(view));
        TEST_ASSERT(view->rect.w >= WS_MIN_VIEW_COLS || !ws_view_visible(view));
    }
}

/** verify layout invariants over varied terminal dimensions. */
static void test_resize_invariants(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "some text\nmore\n", 20, 60);
    build_four_views(&fx);
    ViewId all[4];
    u32 n = 0;
    for (ViewId id = ws_next_view(fx.ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(fx.ws, id)) {
        all[n] = id;
        n += 1U;
    }
    TEST_ASSERT(n == 4);
    for (u32 pass = 0; pass < 4; pass += 1U) {
        ws_focus_view(fx.ws, all[pass]);
        for (u16 rows = 0; rows <= 24; rows += 1U) {
            for (u16 cols = 0; cols <= 50; cols += 1U) {
                ws_resize(fx.ws, rows, cols);
                if (rows >= 4 && cols >= 9) {
                    check_workspace(fx.ws);
                    TEST_ASSERT(ws_view_visible(ws_focused_view_const(fx.ws)));
                    check_view_sizes(&fx, all, n);
                }
            }
        }
    }
    check_workspace(fx.ws);
    fx_destroy(&fx);
}

/** verify every view is visible when the terminal is large enough. */
static void test_ample_layout(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "t", 20, 60);
    build_four_views(&fx);
    ws_resize(fx.ws, 4, 9);
    u32 visible = 0;
    for (ViewId id = ws_next_view(fx.ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(fx.ws, id)) {
        if (ws_view_visible(ws_view_const(fx.ws, id))) {
            visible += 1U;
        }
    }
    TEST_ASSERT(visible == 4);
    ws_resize(fx.ws, 80, 200);
    check_workspace(fx.ws);
    fx_destroy(&fx);
}

/** verify the focused view remains visible on tiny terminals. */
static void test_tiny_focus(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "t", 20, 60);
    build_four_views(&fx);
    ws_resize(fx.ws, 3, 5);
    check_workspace(fx.ws);
    u32 visible = 0;
    for (ViewId id = ws_next_view(fx.ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(fx.ws, id)) {
        if (ws_view_visible(ws_view_const(fx.ws, id))) {
            visible += 1U;
        }
    }
    TEST_ASSERT(visible >= 1 && visible < 4);
    ViewId hidden = VIEW_NULL;
    for (ViewId id = ws_next_view(fx.ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(fx.ws, id)) {
        if (!ws_view_visible(ws_view_const(fx.ws, id))) {
            hidden = id;
        }
    }
    TEST_ASSERT(!view_id_is_null(hidden));
    ws_focus_view(fx.ws, hidden);
    TEST_ASSERT(ws_view_visible(ws_view_const(fx.ws, hidden)));
    check_workspace(fx.ws);

    ws_resize(fx.ws, 1, 1);
    TEST_ASSERT(ws_view_visible(ws_focused_view_const(fx.ws)));
    TEST_ASSERT(rect_matches(view_rect(&fx, session_focus(fx.ws->session)), 0, 0, 1, 1));
    ws_resize(fx.ws, 0, 0);
    TEST_ASSERT(!ws_view_visible(ws_focused_view_const(fx.ws)));
    ws_reserve_rows(fx.ws, 2);
    ws_resize(fx.ws, 10, 30);
    check_workspace(fx.ws);
    TEST_ASSERT(
        static_cast(u32, view_rect(&fx, session_focus(fx.ws->session)).y)
            + view_rect(&fx, session_focus(fx.ws->session)).h
        <= 8U
    );
    fx_destroy(&fx);
}

/** verify focus movement follows spatial direction. */
static void test_focus_direction(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 20, 41);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    ViewId b = split_view(&fx, a, SPLIT_VERTICAL);
    ViewId c = split_view(&fx, b, SPLIT_HORIZONTAL);
    ws_focus_view(ws, a);

    TEST_ASSERT(!ws_focus_direction(ws, FOCUS_LEFT));
    TEST_ASSERT(!ws_focus_direction(ws, FOCUS_UP));
    TEST_ASSERT(!ws_focus_direction(ws, FOCUS_DOWN));
    TEST_ASSERT(view_id_eq(session_focus(ws->session), a));
    TEST_ASSERT(ws_focus_direction(ws, FOCUS_RIGHT));
    TEST_ASSERT(view_id_eq(session_focus(ws->session), b));
    TEST_ASSERT(!ws_focus_direction(ws, FOCUS_RIGHT));
    TEST_ASSERT(!ws_focus_direction(ws, FOCUS_UP));
    TEST_ASSERT(ws_focus_direction(ws, FOCUS_DOWN));
    TEST_ASSERT(view_id_eq(session_focus(ws->session), c));
    TEST_ASSERT(!ws_focus_direction(ws, FOCUS_DOWN));
    TEST_ASSERT(ws_focus_direction(ws, FOCUS_UP));
    TEST_ASSERT(view_id_eq(session_focus(ws->session), b));
    TEST_ASSERT(ws_focus_direction(ws, FOCUS_DOWN));
    TEST_ASSERT(ws_focus_direction(ws, FOCUS_LEFT));
    TEST_ASSERT(view_id_eq(session_focus(ws->session), a));
    check_workspace(ws);
    fx_destroy(&fx);
}

/** verify directional focus ignores views hidden by size constraints. */
static void test_focus_hidden(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 6, 9);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    ViewId b = split_view(&fx, a, SPLIT_VERTICAL);
    ws_focus_view(ws, a);
    ws_resize(ws, 6, 8);
    TEST_ASSERT(!ws_view_visible(ws_view_const(ws, b)));
    TEST_ASSERT(!ws_focus_direction(ws, FOCUS_RIGHT));
    TEST_ASSERT(view_id_eq(session_focus(ws->session), a));
    ws_focus_cycle(ws, true);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), b));
    TEST_ASSERT(ws_view_visible(ws_view_const(ws, b)));
    TEST_ASSERT(!ws_view_visible(ws_view_const(ws, a)));
    fx_destroy(&fx);
}

/** verify view cycling follows split-tree order. */
static void test_focus_cycle(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 20, 41);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    ViewId b = split_view(&fx, a, SPLIT_VERTICAL);
    ws_focus_view(ws, a);
    ViewId d = split_view(&fx, a, SPLIT_HORIZONTAL);
    TEST_ASSERT(view_id_eq(ws_view_cycle(ws, a, true), d));
    TEST_ASSERT(view_id_eq(ws_view_cycle(ws, d, true), b));
    TEST_ASSERT(view_id_eq(ws_view_cycle(ws, b, true), a));
    TEST_ASSERT(view_id_eq(ws_view_cycle(ws, a, false), b));
    TEST_ASSERT(view_id_eq(ws_view_cycle(ws, b, false), d));
    TEST_ASSERT(view_id_eq(ws_view_cycle(ws, d, false), a));
    ws_focus_cycle(ws, true);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), b));
    ws_focus_cycle(ws, false);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), d));
    check_workspace(ws);

    Fx single = { 0 };
    fx_init(&single, "x");
    TEST_ASSERT(view_id_eq(
        ws_view_cycle(single.ws, session_focus(single.ws->session), true),
        session_focus(single.ws->session)
    ));
    TEST_ASSERT(view_id_eq(
        ws_view_cycle(single.ws, session_focus(single.ws->session), false),
        session_focus(single.ws->session)
    ));
    fx_destroy(&single);
    fx_destroy(&fx);
}

/** verify closing a view promotes its sibling and repairs layout. */
static void test_close_promote(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 12, 41);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    ViewId b = split_view(&fx, a, SPLIT_VERTICAL);
    ViewId c = split_view(&fx, b, SPLIT_HORIZONTAL);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), c));

    TEST_ASSERT(ws_close_view(ws, c) == STATUS_OK);
    check_workspace(ws);
    TEST_ASSERT(ws_view_count(ws) == 2);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), b));
    TEST_ASSERT(rect_matches(view_rect(&fx, b), 21, 0, 20, 12));
    TEST_ASSERT(ws_split_node_const(ws, session_root(ws->session))->kind == SPLIT_VERTICAL);

    TEST_ASSERT(ws_close_view(ws, a) == STATUS_OK);
    check_workspace(ws);
    TEST_ASSERT(ws_view_count(ws) == 1 && view_id_eq(session_focus(ws->session), b));
    TEST_ASSERT(rect_matches(view_rect(&fx, b), 0, 0, 41, 12));
    TEST_ASSERT(ws_split_node_const(ws, session_root(ws->session))->kind == SPLIT_LEAF);
    TEST_ASSERT(ws_close_view(ws, b) == STATUS_ERR_BUSY);
    TEST_ASSERT(ws_view_count(ws) == 1);
    fx_destroy(&fx);
}

/** verify closing unfocused views leaves focus unchanged. */
static void test_close_unfocused(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 12, 41);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    ViewId b = split_view(&fx, a, SPLIT_VERTICAL);
    ViewId c = split_view(&fx, b, SPLIT_VERTICAL);
    TEST_ASSERT(ws_close_view(ws, a) == STATUS_OK);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), c));
    check_workspace(ws);
    TEST_ASSERT(ws_close_view(ws, b) == STATUS_OK);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), c) && ws_view_count(ws) == 1);
    TEST_ASSERT(rect_matches(view_rect(&fx, c), 0, 0, 41, 12));
    fx_destroy(&fx);
}

/** verify only keeps the requested view and closes its siblings. */
static void test_only_view(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 12, 41);
    Workspace* ws = fx.ws;
    build_four_views(&fx);
    ViewId keep = session_focus(ws->session);
    ViewId other = ws_view_cycle(ws, keep, true);
    TEST_ASSERT(ws_only(ws, other) == STATUS_OK);
    TEST_ASSERT(ws_view_count(ws) == 1 && view_id_eq(session_focus(ws->session), other));
    TEST_ASSERT(session_split_count(ws->session) == 1);
    TEST_ASSERT(rect_matches(view_rect(&fx, other), 0, 0, 41, 12));
    check_workspace(ws);
    TEST_ASSERT(ws_only(ws, other) == STATUS_OK);
    TEST_ASSERT(ws_view_count(ws) == 1);
    TEST_ASSERT(ws_buffer_count(ws) == 1);
    fx_destroy(&fx);
}

/** verify views survive pool growth and closure. */
static void test_pool_growth(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "grow me\n", 60, 200);
    Workspace* ws = fx.ws;
    ViewId ids[40];
    ids[0] = session_focus(ws->session);
    for (u32 i = 1; i < 40; i += 1U) {
        SplitKind kind = SPLIT_HORIZONTAL;
        if ((i % 2U) != 0) {
            kind = SPLIT_VERTICAL;
        }
        ids[i] = split_view(&fx, ids[i - 1U], kind);
        check_workspace(ws);
    }
    TEST_ASSERT(ws_view_count(ws) == 40);
    for (u32 i = 0; i < 40; i += 1U) {
        TEST_ASSERT(session_view_live(ws->session, ids[i].raw));
    }
    for (u32 i = 0; i < 39; i += 1U) {
        TEST_ASSERT(ws_close_view(ws, ids[i]) == STATUS_OK);
        check_workspace(ws);
    }
    TEST_ASSERT(ws_view_count(ws) == 1);
    fx_destroy(&fx);
}

/** create two views sharing an editable buffer and focus the first. */
static void begin_edit_fixture(Fx* fx, ViewId* first, ViewId* second) {
    fx_init_sized(fx, "0123456789\nabcdefghij\nsecond line\nthird line\n", 8, 41);
    *first = session_focus(fx->ws->session);
    *second = split_view(fx, *first, SPLIT_VERTICAL);
    ws_focus_view(fx->ws, *first);
}

/** verify edits remap selections in other views sharing a buffer. */
static void test_edit_selections(void) {
    Fx fx = { 0 };
    ViewId a = VIEW_NULL;
    ViewId b = VIEW_NULL;
    begin_edit_fixture(&fx, &a, &b);
    Workspace* ws = fx.ws;
    sel_set_clear(ws_view(ws, b)->sel);
    TEST_ASSERT(sel_set_push(ws_view(ws, b)->sel, fwd(5, 7)) == STATUS_OK);
    TEST_ASSERT(sel_set_push(ws_view(ws, b)->sel, fwd(15, 16)) == STATUS_OK);
    TEST_ASSERT(goal_cols_reset(&ws_view(ws, b)->goals, 2) == STATUS_OK);

    keys(&fx, "iXYZ<Esc>");
    expect_text_at(__LINE__, fx_buf(&fx), "XYZ0123456789\nabcdefghij\nsecond line\nthird line\n");
    const SelectionSet* sb = ws_view(ws, b)->sel;
    TEST_ASSERT(sel_set_count(sb) == 2);
    TEST_ASSERT(sel_set_items(sb)[0].anchor == 8 && sel_set_items(sb)[0].head == 10);
    TEST_ASSERT(sel_set_items(sb)[1].anchor == 18 && sel_set_items(sb)[1].head == 19);
    check_workspace(ws);

    keys(&fx, "wdd");
    check_workspace(ws);
    keys(&fx, "u");
    check_workspace(ws);
    fx_destroy(&fx);
}

/** verify edits shift and clamp the peer view scroll anchor. */
static void test_edit_anchor(void) {
    Fx fx = { 0 };
    ViewId a = VIEW_NULL;
    ViewId b = VIEW_NULL;
    begin_edit_fixture(&fx, &a, &b);
    Workspace* ws = fx.ws;
    ws_view(ws, b)->anchor.top_line_byte = 22;
    keys(&fx, "o<Esc>");
    expect_text_at(__LINE__, fx_buf(&fx), "0123456789\n\nabcdefghij\nsecond line\nthird line\n");
    TEST_ASSERT(ws_view(ws, b)->anchor.top_line_byte == 23);
    TEST_ASSERT(ws_view(ws, a)->anchor.top_line_byte == 0);

    keys(&fx, "xxd");
    check_workspace(ws);
    TEST_ASSERT(ws_view(ws, b)->anchor.top_line_byte <= buffer_total_bytes(fx_buf(&fx)));
    fx_destroy(&fx);
}

/** verify undo and redo restore issuer and peer view state. */
static void test_undo_restore(void) {
    Fx fx = { 0 };
    ViewId a = VIEW_NULL;
    ViewId b = VIEW_NULL;
    begin_edit_fixture(&fx, &a, &b);
    Workspace* ws = fx.ws;
    sel_set_clear(ws_view(ws, b)->sel);
    TEST_ASSERT(sel_set_push(ws_view(ws, b)->sel, fwd(12, 14)) == STATUS_OK);
    TEST_ASSERT(goal_cols_reset(&ws_view(ws, b)->goals, 1) == STATUS_OK);
    ws_view(ws, b)->anchor.top_line_byte = 22;

    keys(&fx, "iXYZ<Esc>");
    TEST_ASSERT(sel_set_items(ws_view(ws, b)->sel)[0].anchor == 15);
    TEST_ASSERT(ws_view(ws, b)->anchor.top_line_byte == 25);
    keys(&fx, "ll");
    SelectionSet* moved = nullptr;
    TEST_ASSERT(sel_set_clone(test_allocator(), ws_view(ws, a)->sel, &moved) == STATUS_OK);

    keys(&fx, "u");
    expect_text_at(__LINE__, fx_buf(&fx), "0123456789\nabcdefghij\nsecond line\nthird line\n");
    TEST_ASSERT(sel_set_count(ws_view(ws, a)->sel) == 1);
    TEST_ASSERT(sel_set_items(ws_view(ws, a)->sel)[0].anchor == 0);
    TEST_ASSERT(sel_set_items(ws_view(ws, a)->sel)[0].head == 1);
    TEST_ASSERT(sel_set_items(ws_view(ws, b)->sel)[0].anchor == 12);
    TEST_ASSERT(sel_set_items(ws_view(ws, b)->sel)[0].head == 14);
    TEST_ASSERT(ws_view(ws, b)->anchor.top_line_byte == 22);
    check_workspace(ws);

    keys(&fx, "U");
    expect_text_at(__LINE__, fx_buf(&fx), "XYZ0123456789\nabcdefghij\nsecond line\nthird line\n");
    TEST_ASSERT(sel_set_items(ws_view(ws, b)->sel)[0].anchor == 15);
    TEST_ASSERT(ws_view(ws, b)->anchor.top_line_byte == 25);
    check_workspace(ws);
    sel_set_destroy(moved);
    fx_destroy(&fx);
}

/** verify undo and redo work when issued from another view. */
static void test_undo_other(void) {
    Fx fx = { 0 };
    ViewId a = VIEW_NULL;
    ViewId b = VIEW_NULL;
    begin_edit_fixture(&fx, &a, &b);
    Workspace* ws = fx.ws;
    keys(&fx, "iXYZ<Esc>");
    ws_focus_view(ws, b);
    sel_set_clear(ws_view(ws, b)->sel);
    TEST_ASSERT(sel_set_push(ws_view(ws, b)->sel, fwd(20, 22)) == STATUS_OK);
    TEST_ASSERT(goal_cols_reset(&ws_view(ws, b)->goals, 1) == STATUS_OK);
    keys(&fx, "u");
    expect_text_at(__LINE__, fx_buf(&fx), "0123456789\nabcdefghij\nsecond line\nthird line\n");
    TEST_ASSERT(sel_set_count(ws_view(ws, b)->sel) == 1);
    TEST_ASSERT(sel_set_items(ws_view(ws, b)->sel)[0].anchor == 0);
    check_workspace(ws);
    keys(&fx, "U");
    expect_text_at(__LINE__, fx_buf(&fx), "XYZ0123456789\nabcdefghij\nsecond line\nthird line\n");
    check_workspace(ws);
    fx_destroy(&fx);
}

/** verify edits do not remap views attached to another buffer. */
static void test_split_buffers(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "0123456789\n", 8, 41);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    BufferId other = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(ws, &other) == STATUS_OK);
    ViewId b = VIEW_NULL;
    TEST_ASSERT(ws_split(ws, a, SPLIT_VERTICAL, other, &b) == STATUS_OK);
    ws_focus_view(ws, a);
    keys(&fx, "iXYZ<Esc>");
    TEST_ASSERT(buffer_total_bytes(ws_buffer(ws, other)->buf) == 0);
    TEST_ASSERT(sel_set_items(ws_view(ws, b)->sel)[0].head == 0);
    TEST_ASSERT(ws_buffer_dirty(ws, ws_view(ws, a)->buffer));
    TEST_ASSERT(!ws_buffer_dirty(ws, other));
    check_workspace(ws);
    fx_destroy(&fx);
}

/** verify save refusal preserves externally changed file contents. */
static void test_save_conflict(void) {
    Tmp fixture = { 0 };
    temp_init(&fixture);
    temp_write(&fixture, "doc.txt", "base\n");
    Workspace* ws = nullptr;
    ByteSlice doc_path = temp_path(&fixture, "doc.txt");
    TEST_ASSERT(
        ws_create(
            test_allocator(), fixture.scratch,
            (WsOpenSpec){ .paths = &doc_path, .count = 1, .rows = 8, .cols = 40 }, &ws
        )
        == STATUS_OK
    );
    BufferId id = ws_focused_view(ws)->buffer;
    TEST_ASSERT(
        buffer_apply_edit(
            ws_buffer(ws, id)->buf, (BufferApplySpec){ .text = slice_from_cstr("A") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(ws_buffer_dirty(ws, id));
    TEST_ASSERT(ws_save_buffer(ws, id, fixture.scratch, slice_empty(), false) == STATUS_OK);
    TEST_ASSERT(!ws_buffer_dirty(ws, id));
    TEST_ASSERT(temp_matches(&fixture, "doc.txt", "Abase\n"));

    temp_write(&fixture, "doc.txt", "external change\n");
    TEST_ASSERT(
        buffer_apply_edit(
            ws_buffer(ws, id)->buf, (BufferApplySpec){ .text = slice_from_cstr("B") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        ws_save_buffer(ws, id, fixture.scratch, slice_empty(), false) == STATUS_ERR_CONFLICT
    );
    TEST_ASSERT(temp_matches(&fixture, "doc.txt", "external change\n"));
    TEST_ASSERT(ws_buffer_dirty(ws, id));
    TEST_ASSERT(ws_save_buffer(ws, id, fixture.scratch, slice_empty(), true) == STATUS_OK);
    TEST_ASSERT(temp_matches(&fixture, "doc.txt", "BAbase\n"));

    TEST_ASSERT(
        ws_save_buffer(ws, id, fixture.scratch, temp_path(&fixture, "copy.txt"), false) == STATUS_OK
    );
    BufferId again = BUFFER_NULL;
    TEST_ASSERT(
        ws_open_file(ws, fixture.scratch, temp_path(&fixture, "copy.txt"), &again) == STATUS_OK
    );
    TEST_ASSERT(buffer_id_eq(again, id));
    ws_destroy(ws);
    const char* names[] = { "doc.txt", "copy.txt" };
    temp_cleanup(&fixture, names, 2);
}

/** verify quit confirmation counts every dirty buffer. */
static void test_quit_dirty(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "text", 8, 40);
    Workspace* ws = fx.ws;
    BufferId other = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(ws, &other) == STATUS_OK);
    TEST_ASSERT(ws_dirty_count(ws) == 0);
    TEST_ASSERT(
        buffer_apply_edit(
            ws_buffer(ws, other)->buf, (BufferApplySpec){ .text = slice_from_cstr("z") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(ws_dirty_count(ws) == 1 && !ws_focused_dirty(ws));
    TEST_ASSERT(!ws_try_quit(ws, false) && !ws->modal.quit_requested);
    keys(&fx, "<C-q>");
    TEST_ASSERT(
        !ws->modal.quit_requested && fx_message_is(&fx, "unsaved changes: Ctrl-Q again to quit")
    );
    keys(&fx, "<C-q>");
    TEST_ASSERT(ws->modal.quit_requested);
    fx_destroy(&fx);
}

/**
 * verify workspace construction owns an empty snippet registry through teardown.
 */
static void test_snippet_lifecycle(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "text", 8U, 40U);
    TEST_ASSERT(fx.ws->snippets != nullptr);
    u32 index = 0U;
    SnipView view = { 0 };
    TEST_ASSERT(!snip_reg_next(fx.ws->snippets, slice_empty(), &index, &view));
    fx_destroy(&fx);
}

/** preserve allocation errors while retaining resolution and missing-path behavior. */
static void test_resolve_path_oom(void) {
    Tmp fixture = { 0 };
    ByteBuffer* resolved = nullptr;
    temp_init(&fixture);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &resolved) == STATUS_OK);
    TEST_ASSERT(
        ws_resolve_path(test_allocator(), fixture.scratch, SLICE_LIT("/"), &resolved) == STATUS_OK
    );
    TEST_ASSERT(slice_eq(byte_buffer_slice(resolved), SLICE_LIT("/")));
    ByteSlice missing = temp_path(&fixture, "missing-parent/file");
    TEST_ASSERT(
        ws_resolve_path(test_allocator(), fixture.scratch, missing, &resolved) == STATUS_OK
    );
    TEST_ASSERT(slice_eq(byte_buffer_slice(resolved), missing));

    FaultAllocator fault = { 0 };
    fault_allocator_init(&fault, nullptr);
    Allocator allocator = fault_allocator_iface(&fault);
    for (u64 fail_after = 0; fail_after < 2U; fail_after += 1U) {
        fault_allocator_arm(&fault, fail_after);
        TEST_ASSERT(
            ws_resolve_path(allocator, fixture.scratch, SLICE_LIT("/"), &resolved) == STATUS_ERR_OOM
        );
        TEST_ASSERT(fault.total_failures > 0U);
        fault_allocator_disarm(&fault);
        fault_allocator_reset_stats(&fault);
    }
    TEST_ASSERT(fault_allocator_is_clean(&fault));
    byte_buffer_destroy(resolved);
    temp_cleanup(&fixture, nullptr, 0U);
}

/** checks a reload that runs out of memory keeps every cursor inside the text. */
static void test_reload_oom(void) {
    Tmp fixture = { 0 };
    temp_init(&fixture);
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Fx fx = { .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    const WsOpenSpec spec = { .rows = FX_ROWS, .cols = FX_COLS };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), fx.frame, spec, &fx.ws) == STATUS_OK);
    temp_write(&fixture, "a.txt", "one two three\n");
    BufferId id = BUFFER_NULL;
    const ByteSlice path = temp_path(&fixture, "a.txt");
    TEST_ASSERT(ws_open_file(fx.ws, fixture.scratch, path, &id) == STATUS_OK);
    TEST_ASSERT(ws_bind_buffer(fx.ws, ws_next_view(fx.ws, VIEW_NULL), id) == STATUS_OK);
    keys(&fx, ":vs<CR>");

    u64 failures = 1U;
    for (u64 point = 0U; failures > 0U; point += 1U) {
        TEST_ASSERT(point < RELOAD_OOM_POINTS);
        temp_write(&fixture, "a.txt", "one two three\n");
        TEST_ASSERT(ws_reload_buffer(fx.ws, id, fixture.scratch, true) == STATUS_OK);
        for (ViewId view = ws_next_view(fx.ws, VIEW_NULL); !view_id_is_null(view);
             view = ws_next_view(fx.ws, view)) {
            TEST_ASSERT(buffer_id_eq(ws_view_const(fx.ws, view)->buffer, id));
            SelectionSet* set = ws_view(fx.ws, view)->sel;
            TEST_ASSERT(sel_set_assign_single(set, sel_point(10U)) == STATUS_OK);
        }
        temp_write(&fixture, "a.txt", "x\n");
        fault_allocator_reset_stats(&fault);
        fault_allocator_arm(&fault, point);
        const ExecStatus status = ws_reload_buffer(fx.ws, id, fixture.scratch, true);
        fault_allocator_disarm(&fault);
        failures = fault.total_failures;
        TEST_ASSERT(status == STATUS_OK || failures > 0U);
        const u64 total = buffer_total_bytes(ws_buffer_const(fx.ws, id)->buf);
        for (ViewId view = ws_next_view(fx.ws, VIEW_NULL); !view_id_is_null(view);
             view = ws_next_view(fx.ws, view)) {
            TEST_ASSERT(sel_set_primary(ws_view_const(fx.ws, view)->sel).head <= total);
        }
    }
    fx_destroy(&fx);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
    temp_cleanup(&fixture, (const char*[]){ "a.txt" }, 1U);
}

/** checks opening a go file resolves its language without a syntax override. */
static void test_go_detection(void) {
    Tmp fixture = { 0 };
    temp_init(&fixture);
    temp_write(&fixture, "main.go", "package main\n");
    Fx fx = { 0 };
    fx_init(&fx, "");
    BufferId id = BUFFER_NULL;
    TEST_ASSERT(
        ws_open_file(fx.ws, fixture.scratch, temp_path(&fixture, "main.go"), &id) == STATUS_OK
    );
    TEST_ASSERT(ws_show_opened(fx.ws, session_focus(fx.ws->session), id) == STATUS_OK);
    ByteSlice name = slice_empty();
    TEST_ASSERT(ws_buffer_language(fx.ws, ws_buffer(fx.ws, id), &name));
    TEST_ASSERT(slice_eq(name, SLICE_LIT("go")));
    TEST_ASSERT(ws_indent_width(fx.ws, ws_buffer(fx.ws, id), 4U) == 4U);
    keys(&fx, ":toggle-comment<CR>");
    FX_TEXT(&fx, "// package main\n");
    fx_destroy(&fx);
    const char* names[] = { "main.go" };
    temp_cleanup(&fixture, names, 1U);
}

/** checks language indentation defaults on opened files. */
static void test_indent_defaults(void) {
    Tmp fixture = { 0 };
    temp_init(&fixture);
    temp_write(&fixture, "Makefile", "target:\n");
    temp_write(&fixture, "main.go", "package main\n");
    temp_write(&fixture, "main.js", "const x = 1;\n");
    Fx fx = { 0 };
    fx_init(&fx, "");
    const char* names[] = { "Makefile", "main.go", "main.js" };
    for (u32 index = 0; index < 3U; index += 1U) {
        BufferId id = BUFFER_NULL;
        TEST_ASSERT(
            ws_open_file(fx.ws, fixture.scratch, temp_path(&fixture, names[index]), &id)
            == STATUS_OK
        );
        const BufferSlot* slot = ws_buffer(fx.ws, id);
        TEST_ASSERT(ws_buffer_expandtab(fx.ws, slot) == (index == 2U));
        if (index == 2U) {
            TEST_ASSERT(ws_indent_width(fx.ws, slot, 4U) == 2U);
        }
    }
    fx_destroy(&fx);
    temp_cleanup(&fixture, names, 3U);
}

/** run every registered workspace test case once. */
int main(void) {
    static const TestCase cases[] = {
        { "open_lifecycle", test_open_lifecycle },
        { "go_file_detection", test_go_detection },
        { "indent_defaults", test_indent_defaults },
        { "temp_path_growth", test_path_growth },
        { "open_file_reuses_buffer_for_same_real_path", test_open_reuse },
        { "open_all_shows_first_and_keeps_the_rest", test_open_many },
        { "close_buffer_rules", test_close_buffer_rules },
        { "split_shares_buffer_with_independent_selections", test_split_selection },
        { "vertical_split_rects", test_vertical_split_rects },
        { "horizontal_split_rects_have_no_border_row", test_horizontal_rects },
        { "nested_rects_cover_the_area", test_nested_rects },
        { "layout_invariants_at_many_sizes", test_resize_invariants },
        { "ample_terminal_shows_every_view", test_ample_layout },
        { "tiny_terminal_keeps_focused_view_visible", test_tiny_focus },
        { "focus_by_direction", test_focus_direction },
        { "directional_focus_skips_hidden_views", test_focus_hidden },
        { "focus_cycle_follows_tree_order", test_focus_cycle },
        { "close_view_promotes_sibling", test_close_promote },
        { "close_unfocused_view_keeps_focus", test_close_unfocused },
        { "only_closes_every_other_view", test_only_view },
        { "many_views_survive_pool_growth", test_pool_growth },
        { "edit_in_one_view_moves_selections_in_the_other", test_edit_selections },
        { "edit_shifts_scroll_anchor_and_deletion_clamps_it", test_edit_anchor },
        { "undo_restores_issuer_selection_and_inverse_maps_the_other", test_undo_restore },
        { "undo_issued_from_the_other_view", test_undo_other },
        { "views_on_different_buffers_do_not_remap", test_split_buffers },
        { "save_buffer_keeps_conflict_refusal", test_save_conflict },
        { "quit_check_counts_every_buffer", test_quit_dirty },
        { "snippet_registry_lifecycle", test_snippet_lifecycle },
        { "resolve_path_oom", test_resolve_path_oom },
        { "reload_oom", test_reload_oom },
    };
    test_run_all(cases, u32_from_u64(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
