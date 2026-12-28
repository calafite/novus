/*
 * author: Walter Linhares
 * created: 2026-10-25
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "workspace_internal.h"
#include "selection/selection.h"
#include "term/layout.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    Arena* scratch;
    ByteBuffer* dir;
    ByteBuffer* path;
} Tmp;

static void tmp_init(Tmp* tmp) {
    *tmp = (Tmp){ 0 };
    TEST_ASSERT(arena_create(1U << 16, &tmp->scratch) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &tmp->dir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &tmp->path) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(tmp->scratch, tmp->dir) == STATUS_OK);
}

static ByteSlice tmp_path(Tmp* tmp, const char* name) {
    byte_buffer_clear(tmp->path);
    TEST_ASSERT(byte_buffer_append(tmp->path, byte_buffer_slice(tmp->dir)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(tmp->path, SLICE_LIT("/")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(tmp->path, slice_from_cstr(name)) == STATUS_OK);
    return byte_buffer_slice(tmp->path);
}

static void tmp_write(Tmp* tmp, const char* name, const char* text) {
    ByteSlice path = tmp_path(tmp, name);
    TEST_ASSERT(byte_buffer_append(tmp->path, slice_from_parts((const u8*)"", 1)) == STATUS_OK);
    FILE* f = fopen((const char*)path.ptr, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fputs(text, f) >= 0);
    TEST_ASSERT(fclose(f) == 0);
}

static bool tmp_file_is(Tmp* tmp, const char* name, const char* expect) {
    ByteSlice path = tmp_path(tmp, name);
    TEST_ASSERT(byte_buffer_append(tmp->path, slice_from_parts((const u8*)"", 1)) == STATUS_OK);
    uint8_t got[256];
    FILE* f = fopen((const char*)path.ptr, "rb");
    TEST_ASSERT(f != nullptr);
    uint64_t n = (uint64_t)fread(got, 1, sizeof(got), f);
    TEST_ASSERT(fclose(f) == 0);
    return slice_eq(slice_from_parts(got, n), slice_from_cstr(expect));
}

static void tmp_cleanup(Tmp* tmp, const char* const* names, uint32_t count) {
    for (uint32_t i = 0; i < count; i += 1U) {
        TEST_ASSERT(fs_unlink(tmp->scratch, tmp_path(tmp, names[i])) == STATUS_OK);
    }
    TEST_ASSERT(fs_remove_dir(tmp->scratch, byte_buffer_slice(tmp->dir)) == STATUS_OK);
    byte_buffer_destroy(tmp->path);
    byte_buffer_destroy(tmp->dir);
    arena_destroy(tmp->scratch);
}

static ViewId split(Fx* fx, ViewId from, SplitKind kind) {
    ViewId out = VIEW_NULL;
    TEST_ASSERT(ws_split(fx->ws, from, kind, BUFFER_NULL, &out) == STATUS_OK);
    TEST_ASSERT(!view_id_is_null(out));
    return out;
}

static ViewRect rect_of(const Fx* fx, ViewId id) {
    return ws_view_const(fx->ws, id)->rect;
}

static bool rect_is(ViewRect r, uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    return r.x == x && r.y == y && r.w == w && r.h == h;
}

static bool rects_overlap(ViewRect a, ViewRect b) {
    return (uint32_t)a.x < (uint32_t)b.x + b.w && (uint32_t)b.x < (uint32_t)a.x + a.w
           && (uint32_t)a.y < (uint32_t)b.y + b.h && (uint32_t)b.y < (uint32_t)a.y + a.h;
}

static void check_workspace(const Workspace* ws) {
    uint32_t views = ws_view_count(ws);
    TEST_ASSERT(views >= 1);
    TEST_ASSERT(session_split_count(ws->session) == 2U * views - 1U);
    TEST_ASSERT(session_view_live(ws->session, session_focus(ws->session).raw));
    uint32_t leaves = 0;
    uint32_t split_limit = session_split_cap(ws->session);
    for (uint32_t i = 1; i < split_limit; i += 1U) {
        if (!session_split_live(ws->session, i)) {
            continue;
        }
        const SplitNode* node = ws_split_node_const(ws, (SplitId){ .raw = i });
        if (node->kind == SPLIT_LEAF) {
            leaves += 1U;
            TEST_ASSERT(ws_view_const(ws, node->view)->leaf.raw == i);
            TEST_ASSERT(split_id_is_null(node->first) && split_id_is_null(node->second));
        } else {
            TEST_ASSERT(split_id_eq(ws_split_node_const(ws, node->first)->parent, (SplitId){ i }));
            TEST_ASSERT(split_id_eq(ws_split_node_const(ws, node->second)->parent, (SplitId){ i }));
        }
        if (split_id_eq((SplitId){ i }, session_root(ws->session))) {
            TEST_ASSERT(split_id_is_null(node->parent));
        }
    }
    TEST_ASSERT(leaves == views);
    uint16_t area_h = ws->view_dims.rows > ws->view_dims.reserved_rows
                          ? u16_from_u32((uint32_t)ws->view_dims.rows - ws->view_dims.reserved_rows)
                          : 0;
    for (ViewId a = ws_next_view(ws, VIEW_NULL); !view_id_is_null(a); a = ws_next_view(ws, a)) {
        const View* va = ws_view_const(ws, a);
        TEST_ASSERT((uint32_t)va->rect.x + va->rect.w <= ws->view_dims.cols);
        TEST_ASSERT((uint32_t)va->rect.y + va->rect.h <= area_h);
        TEST_ASSERT(sel_set_count(va->sel) >= 1 && sel_set_is_normalized(va->sel));
        TEST_ASSERT(
            byte_buffer_length(va->goals.cols)
            == sel_set_count(va->sel) * (uint64_t)sizeof(uint32_t)
        );
        TEST_ASSERT(
            sel_end(sel_set_items(va->sel)[sel_set_count(va->sel) - 1U])
            <= buffer_total_bytes(ws_buffer_const(ws, va->buffer)->buf)
        );
        for (ViewId b = ws_next_view(ws, a); !view_id_is_null(b); b = ws_next_view(ws, b)) {
            const View* vb = ws_view_const(ws, b);
            TEST_ASSERT(!rects_overlap(va->rect, vb->rect));
        }
        for (uint32_t i = 1; i < split_limit; i += 1U) {
            if (!session_split_live(ws->session, i)) {
                continue;
            }
            const SplitNode* node = ws_split_node_const(ws, (SplitId){ .raw = i });
            if (node->kind == SPLIT_VERTICAL && node->has_border) {
                ViewRect bar = {
                    .x = node->border_x, .y = node->rect.y, .w = 1, .h = node->rect.h
                };
                TEST_ASSERT(!rects_overlap(va->rect, bar));
            }
        }
    }
    const View* focus = ws_focused_view_const(ws);
    if (ws->view_dims.cols > 0 && ws->view_dims.rows > ws->view_dims.reserved_rows) {
        TEST_ASSERT(ws_view_visible(focus));
    }
}

static void test_open_lifecycle(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "abc", 10, 30);
    Workspace* ws = fx.ws;
    check_workspace(ws);
    TEST_ASSERT(ws_buffer_count(ws) == 1 && ws_view_count(ws) == 1);
    TEST_ASSERT(rect_is(rect_of(&fx, session_focus(ws->session)), 0, 0, 30, 10));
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

static void test_open_file_reuses_buffer_for_same_real_path(void) {
    Tmp tmp = { 0 };
    tmp_init(&tmp);
    tmp_write(&tmp, "a.txt", "alpha\n");
    tmp_write(&tmp, "b.txt", "beta\n");
    ByteBuffer* link = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &link) == STATUS_OK);
    ByteSlice real = tmp_path(&tmp, "a.txt");
    ByteBuffer* real_copy = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &real_copy) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(real_copy, real) == STATUS_OK);
    ByteSlice link_path = tmp_path(&tmp, "link.txt");
    TEST_ASSERT(
        fs_create_symlink(tmp.scratch, byte_buffer_slice(real_copy), link_path) == STATUS_OK
    );

    Fx fx = { 0 };
    TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
    TEST_ASSERT(cell_grid_create(allocator_heap(), 8, 40, &fx.grid) == STATUS_OK);
    ByteSlice real_path = byte_buffer_slice(real_copy);
    TEST_ASSERT(
        ws_create(
            allocator_heap(), fx.frame,
            (WsOpenSpec){ .paths = &real_path, .count = 1, .rows = 8, .cols = 40 }, &fx.ws
        )
        == STATUS_OK
    );
    Workspace* ws = fx.ws;
    BufferId a = ws_focused_view(ws)->buffer;
    BufferId again = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(ws, tmp.scratch, byte_buffer_slice(real_copy), &again) == STATUS_OK);
    TEST_ASSERT(buffer_id_eq(a, again));
    TEST_ASSERT(ws_open_file(ws, tmp.scratch, tmp_path(&tmp, "link.txt"), &again) == STATUS_OK);
    TEST_ASSERT(buffer_id_eq(a, again));
    ByteBuffer* dotted = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &dotted) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(dotted, byte_buffer_slice(tmp.dir)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(dotted, SLICE_LIT("/./a.txt")) == STATUS_OK);
    TEST_ASSERT(ws_open_file(ws, tmp.scratch, byte_buffer_slice(dotted), &again) == STATUS_OK);
    TEST_ASSERT(buffer_id_eq(a, again));
    TEST_ASSERT(ws_buffer_count(ws) == 1);

    BufferId b = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(ws, tmp.scratch, tmp_path(&tmp, "b.txt"), &b) == STATUS_OK);
    TEST_ASSERT(!buffer_id_eq(a, b) && ws_buffer_count(ws) == 2);
    expect_text_at(__LINE__, ws_buffer(ws, b)->buf, "beta\n");

    BufferId missing = BUFFER_NULL;
    BufferId missing_again = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(ws, tmp.scratch, tmp_path(&tmp, "new.txt"), &missing) == STATUS_OK);
    ByteSlice new_path = tmp_path(&tmp, "new.txt");
    TEST_ASSERT(ws_open_file(ws, tmp.scratch, new_path, &missing_again) == STATUS_OK);
    TEST_ASSERT(buffer_id_eq(missing, missing_again) && ws_buffer_count(ws) == 3);
    TEST_ASSERT(buffer_total_bytes(ws_buffer(ws, missing)->buf) == 0);
    TEST_ASSERT(ws_open_file(ws, tmp.scratch, slice_empty(), &again) == STATUS_ERR_INVALID);
    TEST_ASSERT(ws_open_file(ws, tmp.scratch, slice_from_cstr("/"), &again) == STATUS_ERR_INVALID);
    TEST_ASSERT(ws_buffer_count(ws) == 3);

    fx_destroy(&fx);
    byte_buffer_destroy(dotted);
    byte_buffer_destroy(real_copy);
    byte_buffer_destroy(link);
    const char* names[] = { "a.txt", "b.txt", "link.txt" };
    tmp_cleanup(&tmp, names, 3);
}

static void test_open_all_shows_first_and_keeps_the_rest(void) {
    Tmp tmp = { 0 };
    tmp_init(&tmp);
    tmp_write(&tmp, "a.txt", "alpha\n");
    tmp_write(&tmp, "b.txt", "beta\n");
    tmp_write(&tmp, "c.txt", "gamma\n");
    ByteBuffer* p0 = nullptr;
    ByteBuffer* p1 = nullptr;
    ByteBuffer* p2 = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &p0) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &p1) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &p2) == STATUS_OK);
    ByteSlice s = tmp_path(&tmp, "a.txt");
    TEST_ASSERT(byte_buffer_append(p0, s) == STATUS_OK);
    s = tmp_path(&tmp, "b.txt");
    TEST_ASSERT(byte_buffer_append(p1, s) == STATUS_OK);
    s = tmp_path(&tmp, "c.txt");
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
            allocator_heap(), tmp.scratch,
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
    ws = nullptr;

    ByteSlice bad[] = { paths[0], slice_from_cstr("/") };
    TEST_ASSERT(
        ws_create(
            allocator_heap(), tmp.scratch,
            (WsOpenSpec){ .paths = bad, .count = 2, .rows = 8, .cols = 40 }, &ws
        )
        != STATUS_OK
    );
    TEST_ASSERT(
        ws_create(
            allocator_heap(), tmp.scratch,
            (WsOpenSpec){ .paths = nullptr, .count = 0, .rows = 8, .cols = 40 }, &ws
        )
        == STATUS_OK
    );
    TEST_ASSERT(ws_buffer_count(ws) == 1);
    ws_destroy(ws);

    byte_buffer_destroy(p0);
    byte_buffer_destroy(p1);
    byte_buffer_destroy(p2);
    const char* names[] = { "a.txt", "b.txt", "c.txt" };
    tmp_cleanup(&tmp, names, 3);
}

static void test_close_buffer_rules(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "one two\n", 10, 30);
    Workspace* ws = fx.ws;
    BufferId a = session_focus(ws->session).raw != 0 ? ws_focused_view(ws)->buffer : BUFFER_NULL;
    BufferId b = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(ws, &b) == STATUS_OK);
    ViewId v1 = session_focus(ws->session);
    ViewId v2 = split(&fx, v1, SPLIT_VERTICAL);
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

static void test_split_shares_buffer_with_independent_selections(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "alpha beta\ngamma\n", 10, 41);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    keys(&fx, "w");
    SelectionSet* before = nullptr;
    TEST_ASSERT(sel_set_clone(allocator_heap(), ws_view(ws, a)->sel, &before) == STATUS_OK);

    ViewId b = split(&fx, a, SPLIT_VERTICAL);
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

static void test_vertical_split_rects(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 10, 41);
    ViewId a = session_focus(fx.ws->session);
    ViewId b = split(&fx, a, SPLIT_VERTICAL);
    TEST_ASSERT(rect_is(rect_of(&fx, a), 0, 0, 20, 10));
    TEST_ASSERT(rect_is(rect_of(&fx, b), 21, 0, 20, 10));
    const SplitNode* root = ws_split_node_const(fx.ws, session_root(fx.ws->session));
    TEST_ASSERT(root->has_border && root->border_x == 20);
    ViewRect text = ws_view_rect(ws_view_const(fx.ws, b));
    TEST_ASSERT(rect_is(text, 21, 0, 20, 9));

    ws_resize(fx.ws, 10, 40);
    TEST_ASSERT(rect_is(rect_of(&fx, a), 0, 0, 19, 10));
    TEST_ASSERT(rect_is(rect_of(&fx, b), 20, 0, 20, 10));
    check_workspace(fx.ws);
    fx_destroy(&fx);
}

static void test_horizontal_split_rects_have_no_border_row(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 11, 20);
    ViewId a = session_focus(fx.ws->session);
    ViewId b = split(&fx, a, SPLIT_HORIZONTAL);
    TEST_ASSERT(rect_is(rect_of(&fx, a), 0, 0, 20, 5));
    TEST_ASSERT(rect_is(rect_of(&fx, b), 0, 5, 20, 6));
    TEST_ASSERT(!ws_split_node_const(fx.ws, session_root(fx.ws->session))->has_border);
    TEST_ASSERT(rect_is(ws_view_rect(ws_view_const(fx.ws, a)), 0, 0, 20, 4));
    check_workspace(fx.ws);
    fx_destroy(&fx);
}

static void test_nested_rects_cover_the_area(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 12, 41);
    ViewId a = session_focus(fx.ws->session);
    ViewId b = split(&fx, a, SPLIT_VERTICAL);
    ViewId c = split(&fx, b, SPLIT_HORIZONTAL);
    ViewId d = split(&fx, c, SPLIT_VERTICAL);
    TEST_ASSERT(rect_is(rect_of(&fx, a), 0, 0, 20, 12));
    TEST_ASSERT(rect_is(rect_of(&fx, b), 21, 0, 20, 6));
    TEST_ASSERT(rect_is(rect_of(&fx, c), 21, 6, 9, 6));
    TEST_ASSERT(rect_is(rect_of(&fx, d), 31, 6, 10, 6));
    uint32_t cells = 0;
    ViewId ids[] = { a, b, c, d };
    for (uint32_t i = 0; i < 4; i += 1U) {
        cells += (uint32_t)rect_of(&fx, ids[i]).w * rect_of(&fx, ids[i]).h;
    }
    TEST_ASSERT(cells + 12U + 6U == 41U * 12U);
    check_workspace(fx.ws);
    fx_destroy(&fx);
}

static void build_four_views(Fx* fx) {
    ViewId a = session_focus(fx->ws->session);
    ViewId b = split(fx, a, SPLIT_VERTICAL);
    ViewId c = split(fx, b, SPLIT_HORIZONTAL);
    (void)c;
    ws_focus_view(fx->ws, a);
    (void)split(fx, a, SPLIT_HORIZONTAL);
}

static void test_layout_invariants_at_many_sizes(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "some text\nmore\n", 20, 60);
    build_four_views(&fx);
    ViewId all[4];
    uint32_t n = 0;
    for (ViewId id = ws_next_view(fx.ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(fx.ws, id)) {
        all[n] = id;
        n += 1U;
    }
    TEST_ASSERT(n == 4);
    for (uint32_t pass = 0; pass < 4; pass += 1U) {
        ws_focus_view(fx.ws, all[pass]);
        for (uint16_t rows = 0; rows <= 24; rows += 1U) {
            for (uint16_t cols = 0; cols <= 50; cols += 1U) {
                ws_resize(fx.ws, rows, cols);
                if (rows >= 4 && cols >= 9) {
                    check_workspace(fx.ws);
                    TEST_ASSERT(ws_view_visible(ws_focused_view_const(fx.ws)));
                }
                if (rows >= 4 && cols >= 9) {
                    for (uint32_t i = 0; i < n; i += 1U) {
                        const View* v = ws_view_const(fx.ws, all[i]);
                        TEST_ASSERT(v->rect.h >= WS_MIN_VIEW_ROWS || !ws_view_visible(v));
                        TEST_ASSERT(v->rect.w >= WS_MIN_VIEW_COLS || !ws_view_visible(v));
                    }
                }
            }
        }
    }
    check_workspace(fx.ws);
    fx_destroy(&fx);
}

static void test_ample_terminal_shows_every_view(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "t", 20, 60);
    build_four_views(&fx);
    ws_resize(fx.ws, 4, 9);
    uint32_t visible = 0;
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

static void test_tiny_terminal_keeps_focused_view_visible(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "t", 20, 60);
    build_four_views(&fx);
    ws_resize(fx.ws, 3, 5);
    check_workspace(fx.ws);
    uint32_t visible = 0;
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
    TEST_ASSERT(rect_is(rect_of(&fx, session_focus(fx.ws->session)), 0, 0, 1, 1));
    ws_resize(fx.ws, 0, 0);
    TEST_ASSERT(!ws_view_visible(ws_focused_view_const(fx.ws)));
    ws_reserve_rows(fx.ws, 2);
    ws_resize(fx.ws, 10, 30);
    check_workspace(fx.ws);
    TEST_ASSERT(
        (uint32_t)rect_of(&fx, session_focus(fx.ws->session)).y
            + rect_of(&fx, session_focus(fx.ws->session)).h
        <= 8U
    );
    fx_destroy(&fx);
}

static void test_focus_by_direction(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 20, 41);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    ViewId b = split(&fx, a, SPLIT_VERTICAL);
    ViewId c = split(&fx, b, SPLIT_HORIZONTAL);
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

static void test_directional_focus_skips_hidden_views(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 6, 9);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    ViewId b = split(&fx, a, SPLIT_VERTICAL);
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

static void test_focus_cycle_follows_tree_order(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 20, 41);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    ViewId b = split(&fx, a, SPLIT_VERTICAL);
    ws_focus_view(ws, a);
    ViewId d = split(&fx, a, SPLIT_HORIZONTAL);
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

static void test_close_view_promotes_sibling(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 12, 41);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    ViewId b = split(&fx, a, SPLIT_VERTICAL);
    ViewId c = split(&fx, b, SPLIT_HORIZONTAL);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), c));

    TEST_ASSERT(ws_close_view(ws, c) == STATUS_OK);
    check_workspace(ws);
    TEST_ASSERT(ws_view_count(ws) == 2);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), b));
    TEST_ASSERT(rect_is(rect_of(&fx, b), 21, 0, 20, 12));
    TEST_ASSERT(ws_split_node_const(ws, session_root(ws->session))->kind == SPLIT_VERTICAL);

    TEST_ASSERT(ws_close_view(ws, a) == STATUS_OK);
    check_workspace(ws);
    TEST_ASSERT(ws_view_count(ws) == 1 && view_id_eq(session_focus(ws->session), b));
    TEST_ASSERT(rect_is(rect_of(&fx, b), 0, 0, 41, 12));
    TEST_ASSERT(ws_split_node_const(ws, session_root(ws->session))->kind == SPLIT_LEAF);
    TEST_ASSERT(ws_close_view(ws, b) == STATUS_ERR_BUSY);
    TEST_ASSERT(ws_view_count(ws) == 1);
    fx_destroy(&fx);
}

static void test_close_unfocused_view_keeps_focus(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 12, 41);
    Workspace* ws = fx.ws;
    ViewId a = session_focus(ws->session);
    ViewId b = split(&fx, a, SPLIT_VERTICAL);
    ViewId c = split(&fx, b, SPLIT_VERTICAL);
    TEST_ASSERT(ws_close_view(ws, a) == STATUS_OK);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), c));
    check_workspace(ws);
    TEST_ASSERT(ws_close_view(ws, b) == STATUS_OK);
    TEST_ASSERT(view_id_eq(session_focus(ws->session), c) && ws_view_count(ws) == 1);
    TEST_ASSERT(rect_is(rect_of(&fx, c), 0, 0, 41, 12));
    fx_destroy(&fx);
}

static void test_only_closes_every_other_view(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "x", 12, 41);
    Workspace* ws = fx.ws;
    build_four_views(&fx);
    ViewId keep = session_focus(ws->session);
    ViewId other = ws_view_cycle(ws, keep, true);
    TEST_ASSERT(ws_only(ws, other) == STATUS_OK);
    TEST_ASSERT(ws_view_count(ws) == 1 && view_id_eq(session_focus(ws->session), other));
    TEST_ASSERT(session_split_count(ws->session) == 1);
    TEST_ASSERT(rect_is(rect_of(&fx, other), 0, 0, 41, 12));
    check_workspace(ws);
    TEST_ASSERT(ws_only(ws, other) == STATUS_OK);
    TEST_ASSERT(ws_view_count(ws) == 1);
    TEST_ASSERT(ws_buffer_count(ws) == 1);
    fx_destroy(&fx);
}

static void test_many_views_survive_pool_growth(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "grow me\n", 60, 200);
    Workspace* ws = fx.ws;
    ViewId ids[40];
    ids[0] = session_focus(ws->session);
    for (uint32_t i = 1; i < 40; i += 1U) {
        ids[i] = split(&fx, ids[i - 1U], (i % 2U) == 0 ? SPLIT_HORIZONTAL : SPLIT_VERTICAL);
        check_workspace(ws);
    }
    TEST_ASSERT(ws_view_count(ws) == 40);
    for (uint32_t i = 0; i < 40; i += 1U) {
        TEST_ASSERT(session_view_live(ws->session, ids[i].raw));
    }
    for (uint32_t i = 0; i < 39; i += 1U) {
        TEST_ASSERT(ws_close_view(ws, ids[i]) == STATUS_OK);
        check_workspace(ws);
    }
    TEST_ASSERT(ws_view_count(ws) == 1);
    fx_destroy(&fx);
}

static void begin_split_edit_fixture(Fx* fx, ViewId* a, ViewId* b) {
    fx_init_sized(fx, "0123456789\nabcdefghij\nsecond line\nthird line\n", 8, 41);
    *a = session_focus(fx->ws->session);
    *b = split(fx, *a, SPLIT_VERTICAL);
    ws_focus_view(fx->ws, *a);
}

static void test_edit_in_one_view_moves_selections_in_the_other(void) {
    Fx fx = { 0 };
    ViewId a = VIEW_NULL;
    ViewId b = VIEW_NULL;
    begin_split_edit_fixture(&fx, &a, &b);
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

static void test_edit_shifts_scroll_anchor_and_deletion_clamps_it(void) {
    Fx fx = { 0 };
    ViewId a = VIEW_NULL;
    ViewId b = VIEW_NULL;
    begin_split_edit_fixture(&fx, &a, &b);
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

static void test_undo_restores_issuer_selection_and_inverse_maps_the_other(void) {
    Fx fx = { 0 };
    ViewId a = VIEW_NULL;
    ViewId b = VIEW_NULL;
    begin_split_edit_fixture(&fx, &a, &b);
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
    TEST_ASSERT(sel_set_clone(allocator_heap(), ws_view(ws, a)->sel, &moved) == STATUS_OK);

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

static void test_undo_issued_from_the_other_view(void) {
    Fx fx = { 0 };
    ViewId a = VIEW_NULL;
    ViewId b = VIEW_NULL;
    begin_split_edit_fixture(&fx, &a, &b);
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

static void test_views_on_different_buffers_do_not_remap(void) {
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

static void test_save_buffer_keeps_conflict_refusal(void) {
    Tmp tmp = { 0 };
    tmp_init(&tmp);
    tmp_write(&tmp, "doc.txt", "base\n");
    Workspace* ws = nullptr;
    ByteSlice doc_path = tmp_path(&tmp, "doc.txt");
    TEST_ASSERT(
        ws_create(
            allocator_heap(), tmp.scratch,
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
    TEST_ASSERT(ws_save_buffer(ws, id, tmp.scratch, slice_empty(), false) == STATUS_OK);
    TEST_ASSERT(!ws_buffer_dirty(ws, id));
    TEST_ASSERT(tmp_file_is(&tmp, "doc.txt", "Abase\n"));

    tmp_write(&tmp, "doc.txt", "external change\n");
    TEST_ASSERT(
        buffer_apply_edit(
            ws_buffer(ws, id)->buf, (BufferApplySpec){ .text = slice_from_cstr("B") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(ws_save_buffer(ws, id, tmp.scratch, slice_empty(), false) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(tmp_file_is(&tmp, "doc.txt", "external change\n"));
    TEST_ASSERT(ws_buffer_dirty(ws, id));
    TEST_ASSERT(ws_save_buffer(ws, id, tmp.scratch, slice_empty(), true) == STATUS_OK);
    TEST_ASSERT(tmp_file_is(&tmp, "doc.txt", "BAbase\n"));

    TEST_ASSERT(
        ws_save_buffer(ws, id, tmp.scratch, tmp_path(&tmp, "copy.txt"), false) == STATUS_OK
    );
    BufferId again = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(ws, tmp.scratch, tmp_path(&tmp, "copy.txt"), &again) == STATUS_OK);
    TEST_ASSERT(buffer_id_eq(again, id));
    ws_destroy(ws);
    const char* names[] = { "doc.txt", "copy.txt" };
    tmp_cleanup(&tmp, names, 2);
}

static void test_quit_check_counts_every_buffer(void) {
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

int main(void) {
    static const TestCase cases[] = {
        { "open_lifecycle", test_open_lifecycle },
        { "open_file_reuses_buffer_for_same_real_path",
          test_open_file_reuses_buffer_for_same_real_path },
        { "open_all_shows_first_and_keeps_the_rest", test_open_all_shows_first_and_keeps_the_rest },
        { "close_buffer_rules", test_close_buffer_rules },
        { "split_shares_buffer_with_independent_selections",
          test_split_shares_buffer_with_independent_selections },
        { "vertical_split_rects", test_vertical_split_rects },
        { "horizontal_split_rects_have_no_border_row",
          test_horizontal_split_rects_have_no_border_row },
        { "nested_rects_cover_the_area", test_nested_rects_cover_the_area },
        { "layout_invariants_at_many_sizes", test_layout_invariants_at_many_sizes },
        { "ample_terminal_shows_every_view", test_ample_terminal_shows_every_view },
        { "tiny_terminal_keeps_focused_view_visible",
          test_tiny_terminal_keeps_focused_view_visible },
        { "focus_by_direction", test_focus_by_direction },
        { "directional_focus_skips_hidden_views", test_directional_focus_skips_hidden_views },
        { "focus_cycle_follows_tree_order", test_focus_cycle_follows_tree_order },
        { "close_view_promotes_sibling", test_close_view_promotes_sibling },
        { "close_unfocused_view_keeps_focus", test_close_unfocused_view_keeps_focus },
        { "only_closes_every_other_view", test_only_closes_every_other_view },
        { "many_views_survive_pool_growth", test_many_views_survive_pool_growth },
        { "edit_in_one_view_moves_selections_in_the_other",
          test_edit_in_one_view_moves_selections_in_the_other },
        { "edit_shifts_scroll_anchor_and_deletion_clamps_it",
          test_edit_shifts_scroll_anchor_and_deletion_clamps_it },
        { "undo_restores_issuer_selection_and_inverse_maps_the_other",
          test_undo_restores_issuer_selection_and_inverse_maps_the_other },
        { "undo_issued_from_the_other_view", test_undo_issued_from_the_other_view },
        { "views_on_different_buffers_do_not_remap", test_views_on_different_buffers_do_not_remap },
        { "save_buffer_keeps_conflict_refusal", test_save_buffer_keeps_conflict_refusal },
        { "quit_check_counts_every_buffer", test_quit_check_counts_every_buffer },
    };
    test_run_all(cases, u32_from_u64(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
