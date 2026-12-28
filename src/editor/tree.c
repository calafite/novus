/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-27
 */
#include "editor/tree.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/ex.h"
#include "editor/feedback.h"
#include "editor/keymap.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"
#include "term/input.h"
#include "text/utf8.h"
#include "ui/file_tree.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t TREE_DIR_MODE = 0755;
constexpr uint32_t TREE_FILE_MODE = 0644;
constexpr uint32_t TREE_DELETE_MAX_DIRS = 1U << 20;
constexpr uint32_t TREE_LABEL_NAME_COLS = 28;
constexpr uint32_t TREE_PAGE_MIN = 1;

[[nodiscard]] ExecStatus tree_state_init(TreeState* tree) {
    assert(tree != nullptr);
    *tree = (TreeState){ 0 };
    heap_buf_init(&tree->op_path);
    heap_buf_init(&tree->op_label);
    return ftree_create(allocator_heap(), &tree->model);
}

void tree_state_destroy(TreeState* tree) {
    assert(tree != nullptr);
    ftree_destroy(tree->model);
    tree->model = nullptr;
    heap_buf_destroy(&tree->op_path);
    heap_buf_destroy(&tree->op_label);
}

uint16_t tree_effective_cols(const Workspace* ws) {
    if (!ws->tree.visible || ws->cols < TREE_AUTOHIDE_COLS || ws->rows < TREE_MIN_ROWS) {
        return 0;
    }
    uint32_t want = max_u32(ws->options.ui.tree_width, TREE_MIN_COLS);
    return u16_from_u32(min_u32(want, (uint32_t)ws->cols / 2U));
}

static uint32_t pane_rows(const Workspace* ws) {
    uint32_t taken = (uint32_t)ws->reserved_rows + ws->top_rows;
    return ws->rows > taken ? (uint32_t)ws->rows - taken : 0U;
}

uint32_t tree_list_rows(const Workspace* ws) {
    if (ws->tree_cols == 0) {
        return 0;
    }
    uint32_t rows = pane_rows(ws);
    return rows >= TREE_MIN_ROWS ? rows - 2U : rows;
}

void tree_scroll_selected_into_view(Workspace* ws) {
    FileTree* tree = ws->tree.model;
    uint32_t count = ftree_count(tree);
    uint32_t rows = tree_list_rows(ws);
    if (count == 0 || rows == 0) {
        ftree_set_selected(tree, 0U);
        ftree_set_scroll_top(tree, 0U);
        return;
    }
    uint32_t selected = min_u32(ftree_selected(tree), count - 1U);
    uint32_t scroll_top = ftree_scroll_top(tree);
    if (selected < scroll_top) {
        scroll_top = selected;
    } else if (selected >= scroll_top + rows) {
        scroll_top = selected + 1U - rows;
    }
    if (count > rows && scroll_top > count - rows) {
        scroll_top = count - rows;
    }
    ftree_set_selected(tree, selected);
    ftree_set_scroll_top(tree, scroll_top);
}

static bool show_all(const Workspace* ws) {
    return ws->options.ui.tree_hidden;
}

static void append_clean(MsgBuf* msg, ByteSlice text) {
    uint64_t pos = 0;
    while (pos < text.len) {
        TextToken tok = { 0 };
        if (!utf8_decode_next(text, pos, &tok)) {
            break;
        }
        bool clean = !tok.is_raw_byte && tok.codepoint >= 0x20U
                     && !(tok.codepoint >= 0x7FU && tok.codepoint <= 0x9FU);
        if (clean) {
            msgbuf_append(msg, slice_sub(text, pos, pos + tok.byte_len));
        } else {
            msgbuf_append(msg, slice_from_cstr("?"));
        }
        pos += tok.byte_len;
    }
}

static void say(Workspace* ws, const char* head, ByteSlice name, const char* tail, bool error) {
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr(head));
    append_clean(&msg, name);
    msgbuf_append(&msg, slice_from_cstr(tail));
    if (error) {
        ws_set_error_bytes(ws, slice_from_parts(msg.data, msg.len));
    } else {
        msgbuf_publish(ws, &msg);
    }
}

static ExecStatus soft_error(Workspace* ws, ExecStatus st, const char* text) {
    if (st == STATUS_ERR_OOM) {
        return st;
    }
    ws_set_error(ws, text);
    return STATUS_OK;
}

static ExecStatus load_root(Workspace* ws, Arena* scratch, ByteSlice dir) {
    ArenaMark mark = arena_mark(scratch);
    HeapBuf cwd = { 0 };
    heap_buf_init(&cwd);
    ExecStatus st = STATUS_OK;
    if (dir.len == 0) {
        st = fs_getcwd(&cwd);
        dir = slice_from_parts(cwd.data, cwd.len);
    }
    if (st == STATUS_OK) {
        st = ftree_set_root(ws->tree.model, scratch, dir, show_all(ws));
    }
    heap_buf_destroy(&cwd);
    arena_rewind(scratch, mark);
    return st;
}

static void relayout(Workspace* ws) {
    ws_resize(ws, ws->rows, ws->cols);
}

void tree_leave_focus(Workspace* ws) {
    ws->tree.focused = false;
    ws->tree.pending = TREE_PENDING_NONE;
    ws->tree.count = 0;
}

[[nodiscard]] ExecStatus tree_refresh(Workspace* ws, Arena* scratch) {
    assert(ws != nullptr);
    if (!ftree_has_root(ws->tree.model)) {
        return STATUS_OK;
    }
    ExecStatus st = ftree_refresh(ws->tree.model, scratch, show_all(ws));
    ws->tree.stale = false;
    if (st != STATUS_OK) {
        return soft_error(ws, st, "tree refresh failed");
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus tree_show(Workspace* ws, Arena* scratch, bool focus) {
    assert(ws != nullptr);
    bool loaded_now = false;
    if (!ftree_has_root(ws->tree.model)) {
        ExecStatus st = load_root(ws, scratch, slice_empty());
        if (st != STATUS_OK) {
            return soft_error(ws, st, "cannot read the working directory");
        }
        loaded_now = true;
    }
    bool was_visible = ws->tree.visible;
    ws->tree.visible = true;
    ws->tree.followed = 0;
    if (!was_visible) {
        relayout(ws);
    }
    if (ws->tree_cols == 0) {
        ws_set_error(ws, "terminal too narrow for the file tree");
        return STATUS_OK;
    }
    if (focus) {
        ws->tree.focused = true;
        ws->tree.pending = TREE_PENDING_NONE;
        ws->tree.count = 0;
    }
    if (!loaded_now && (focus || ws->tree.stale)) {
        ExecStatus st = tree_refresh(ws, scratch);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return tree_sync(ws, scratch);
}

void tree_hide(Workspace* ws) {
    assert(ws != nullptr);
    ws->tree.visible = false;
    ws->tree.focused = false;
    relayout(ws);
}

[[nodiscard]] ExecStatus tree_space_e(Workspace* ws, Arena* scratch) {
    if (ws->tree.visible && ws->tree.focused) {
        tree_leave_focus(ws);
        return STATUS_OK;
    }
    return tree_show(ws, scratch, true);
}

[[nodiscard]] ExecStatus tree_set_root(Workspace* ws, Arena* scratch, ByteSlice dir) {
    assert(ws != nullptr);
    ExecStatus st = load_root(ws, scratch, dir);
    if (st != STATUS_OK) {
        const char* text = st == STATUS_ERR_NOT_FOUND ? "directory not found"
                           : st == STATUS_ERR_INVALID ? "not a directory"
                                                      : "cannot read directory";
        return soft_error(ws, st, text);
    }
    ws->tree.followed = 0;
    ws->tree.stale = false;
    if (!ws->tree.visible) {
        ws->tree.visible = true;
        relayout(ws);
    }
    if (ws->tree_cols > 0) {
        ws->tree.focused = true;
    }
    say(ws, "tree root ", ftree_root(ws->tree.model), "", false);
    return tree_sync(ws, scratch);
}

bool tree_is_command(ByteSlice cmd) {
    return slice_eq(cmd, slice_from_cstr("tree")) || slice_eq(cmd, slice_from_cstr("tree-toggle"))
           || slice_eq(cmd, slice_from_cstr("tree-focus"))
           || slice_eq(cmd, slice_from_cstr("tree-refresh"));
}

[[nodiscard]] ExecStatus tree_command(
    Workspace* ws,
    Arena* scratch,
    ByteSlice cmd,
    const ByteSlice* args,
    uint32_t argc
) {
    assert(ws != nullptr);
    bool plain = slice_eq(cmd, slice_from_cstr("tree"));
    if (plain && argc == 1U) {
        if (args[0].len == 0) {
            ws_set_error(ws, "invalid directory");
            return STATUS_ERR_INVALID;
        }
        return tree_set_root(ws, scratch, args[0]);
    }
    if (argc != 0) {
        ws_set_error(ws, "usage: :tree [dir], :tree-toggle, :tree-focus, :tree-refresh");
        return STATUS_ERR_INVALID;
    }
    if (slice_eq(cmd, slice_from_cstr("tree-refresh"))) {
        if (!ws->tree.visible) {
            ws_set_error(ws, "the file tree is not shown");
            return STATUS_ERR_INVALID;
        }
        ExecStatus st = tree_refresh(ws, scratch);
        if (st == STATUS_OK && ws->message_len == 0) {
            ws_set_message(ws, "tree refreshed");
        }
        return st;
    }
    if (slice_eq(cmd, slice_from_cstr("tree-focus"))) {
        return tree_show(ws, scratch, true);
    }
    if (ws->tree.visible) {
        tree_hide(ws);
        ws_set_message(ws, "tree closed");
        return STATUS_OK;
    }
    return tree_show(ws, scratch, plain);
}

[[nodiscard]] ExecStatus tree_sync(Workspace* ws, Arena* scratch) {
    assert(ws != nullptr);
    TreeState* tree = &ws->tree;
    if (!tree->visible || ws->tree_cols == 0 || !ftree_has_root(tree->model)) {
        return STATUS_OK;
    }
    if (tree->stale) {
        ExecStatus st = tree_refresh(ws, scratch);
        if (st != STATUS_OK) {
            return st;
        }
    }
    BufferId current = ws_focused_view_const(ws)->buffer;
    if (!ws->options.ui.tree_follow || current.raw == tree->followed) {
        return STATUS_OK;
    }
    tree->followed = current.raw;
    const BufferSlot* slot = ws_buffer_const(ws, current);
    if (slot->real_path.len == 0) {
        return STATUS_OK;
    }
    uint32_t idx = 0;
    ExecStatus st = ftree_reveal(
        tree->model, scratch, slice_from_parts(slot->real_path.data, slot->real_path.len),
        show_all(ws), &idx
    );
    if (st == STATUS_OK) {
        ftree_set_selected(tree->model, idx);
        tree_scroll_selected_into_view(ws);
    }
    return st == STATUS_ERR_OOM ? st : STATUS_OK;
}

static bool is_char(const KeyChord* chord, uint32_t cp) {
    return chord->code == KEY_CODEPOINT && chord->mods == 0 && chord->codepoint == cp;
}

static void move_selection(Workspace* ws, uint32_t count, bool down) {
    FileTree* tree = ws->tree.model;
    uint32_t total = ftree_count(tree);
    if (total == 0) {
        return;
    }
    uint32_t selected = ftree_selected(tree);
    if (down) {
        selected = min_u32(selected + min_u32(count, total), total - 1U);
    } else {
        selected = selected > count ? selected - count : 0U;
    }
    ftree_set_selected(tree, selected);
    tree_scroll_selected_into_view(ws);
}

static void expand_selected(Workspace* ws, Arena* scratch) {
    FileTree* tree = ws->tree.model;
    ExecStatus st = ftree_expand(tree, scratch, ftree_selected(tree), show_all(ws));
    if (st == STATUS_ERR_OVERFLOW) {
        ws_set_error(ws, "the tree is too large or too deep to expand");
    } else if (st != STATUS_OK && st != STATUS_ERR_OOM) {
        ws_set_error(ws, "cannot read directory");
    }
    tree_scroll_selected_into_view(ws);
}

static ExecStatus open_selected(Workspace* ws, Arena* scratch) {
    FileTree* tree = ws->tree.model;
    ByteSlice path = slice_empty();
    ExecStatus st = ftree_path(tree, ftree_selected(tree), scratch, &path);
    if (st != STATUS_OK) {
        return soft_error(ws, st, "path too deep");
    }
    ws->message_len = 0;
    ws->message_is_error = false;
    BufferId id = BUFFER_NULL;
    st = ws_open_file(ws, scratch, path, &id);
    if (st != STATUS_OK) {
        return soft_error(ws, st, st == STATUS_ERR_INVALID ? "not a regular file" : "open failed");
    }
    if (!buffer_id_eq(ws_focused_view_const(ws)->buffer, id)) {
        st = ws_show_opened_buffer(ws, ws->focus, id);
        if (st != STATUS_OK) {
            return st;
        }
    }
    tree_leave_focus(ws);
    if (ws->message_len == 0 && buffer_has_disk_stat(ws_buffer_const(ws, id)->buf)) {
        feedback_file(ws, id, "opened");
    }
    return STATUS_OK;
}

static ExecStatus activate(Workspace* ws, Arena* scratch, bool enter) {
    FileTree* tree = ws->tree.model;
    if (ftree_count(tree) == 0) {
        return STATUS_OK;
    }
    uint32_t selected = ftree_selected(tree);
    const TreeEntry* entry = ftree_entry(tree, selected);
    if (!entry->is_dir) {
        return open_selected(ws, scratch);
    }
    if (!entry->expanded) {
        expand_selected(ws, scratch);
    } else if (enter) {
        ftree_collapse(tree, selected);
    } else if (ftree_subtree_end(tree, selected) > selected + 1U) {
        ftree_set_selected(tree, selected + 1U);
    }
    tree_scroll_selected_into_view(ws);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus tree_click(Workspace* ws, Arena* scratch, uint32_t index) {
    assert(ws != nullptr);
    FileTree* tree = ws->tree.model;
    if (index >= ftree_count(tree)) {
        return STATUS_OK;
    }
    ws->tree.focused = true;
    ws->tree.pending = TREE_PENDING_NONE;
    ws->tree.count = 0;
    ftree_set_selected(tree, index);
    return activate(ws, scratch, true);
}

void tree_scroll_rows(Workspace* ws, int32_t rows) {
    assert(ws != nullptr);
    FileTree* tree = ws->tree.model;
    uint32_t count = ftree_count(tree);
    uint32_t visible = tree_list_rows(ws);
    uint32_t max_top = count > visible ? count - visible : 0U;
    int64_t top = (int64_t)ftree_scroll_top(tree) + rows;
    top = top < 0 ? 0 : top;
    uint32_t scroll_top = min_u32(u32_from_u64((uint64_t)top), max_top);
    ftree_set_scroll_top(tree, scroll_top);
    if (visible > 0 && count > 0) {
        uint32_t selected = max_u32(ftree_selected(tree), scroll_top);
        selected = min_u32(selected, scroll_top + visible - 1U);
        ftree_set_selected(tree, selected);
    }
}

static void go_left(Workspace* ws) {
    FileTree* tree = ws->tree.model;
    if (ftree_count(tree) == 0) {
        return;
    }
    uint32_t selected = ftree_selected(tree);
    const TreeEntry* entry = ftree_entry(tree, selected);
    if (entry->is_dir && entry->expanded) {
        ftree_collapse(tree, selected);
    } else {
        uint32_t parent = ftree_parent(tree, selected);
        if (parent != FTREE_NONE) {
            ftree_set_selected(tree, parent);
        }
    }
    tree_scroll_selected_into_view(ws);
}

static ExecStatus prefill_prompt(Workspace* ws, PromptKind kind, ByteSlice text) {
    ExecStatus st = ex_prompt_open(ws, kind);
    if (st == STATUS_OK && text.len > 0) {
        st = heap_buf_append(&ws->prompt.text, text.ptr, text.len);
        ws->prompt.cursor = u32_from_u64(ws->prompt.text.len);
    }
    return st;
}

static ExecStatus add_prompt(Workspace* ws, Arena* scratch) {
    FileTree* tree = ws->tree.model;
    ByteSlice dir = slice_empty();
    uint32_t sel = ftree_selected(tree);
    if (ftree_count(tree) > 0) {
        const TreeEntry* entry = ftree_entry(tree, sel);
        uint32_t target = entry->is_dir ? sel : ftree_parent(tree, sel);
        if (target != FTREE_NONE) {
            ExecStatus st = ftree_rel_path(tree, target, scratch, &dir);
            if (st != STATUS_OK) {
                return soft_error(ws, st, "path too deep");
            }
        }
    }
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    ExecStatus st = heap_buf_append(&text, dir.ptr, dir.len);
    if (st == STATUS_OK && dir.len > 0) {
        st = heap_buf_append(&text, "/", 1);
    }
    if (st == STATUS_OK) {
        st = prefill_prompt(ws, PROMPT_TREE_ADD, slice_from_parts(text.data, text.len));
    }
    heap_buf_destroy(&text);
    return st;
}

typedef struct {
    ByteSlice comps[FTREE_MAX_DEPTH];
    uint32_t count;
    bool trailing_slash;
} TypedPath;

static const char* typed_path_parse(ByteSlice text, TypedPath* out) {
    *out = (TypedPath){ 0 };
    if (text.len == 0) {
        return "empty name";
    }
    if (text.ptr[0] == '/') {
        return "the path is relative to the tree root";
    }
    out->trailing_slash = text.ptr[text.len - 1U] == '/';
    uint64_t pos = 0;
    while (pos < text.len) {
        uint64_t end = pos;
        while (end < text.len && text.ptr[end] != '/') {
            end += 1U;
        }
        if (end > pos) {
            ByteSlice comp = slice_sub(text, pos, end);
            if (!ftree_name_is_plain(comp)) {
                return "invalid name";
            }
            if (out->count + 1U >= FTREE_MAX_DEPTH) {
                return "path too deep";
            }
            out->comps[out->count] = comp;
            out->count += 1U;
        }
        pos = end + 1U;
    }
    return out->count == 0 ? "empty name" : nullptr;
}

static ExecStatus join_typed(
    Arena* scratch,
    ByteSlice root,
    const TypedPath* path,
    uint32_t upto,
    ByteSlice* out
) {
    ByteSlice cur = root;
    for (uint32_t i = 0; i < upto; i += 1U) {
        uint64_t total = cur.len + 1U + path->comps[i].len;
        void* raw = nullptr;
        ExecStatus st = arena_alloc(scratch, total, 1, &raw);
        if (st != STATUS_OK) {
            return st;
        }
        uint8_t* dst = raw;
        core_memcpy(dst, cur.ptr, cur.len);
        uint64_t pos = cur.len;
        if (!(pos > 0 && dst[pos - 1U] == '/')) {
            dst[pos] = '/';
            pos += 1U;
        }
        core_memcpy(dst + pos, path->comps[i].ptr, path->comps[i].len);
        cur = slice_from_parts(dst, pos + path->comps[i].len);
    }
    *out = cur;
    return STATUS_OK;
}

static ExecStatus make_parents(Workspace* ws, Arena* scratch, const TypedPath* path, bool* out_ok) {
    ByteSlice root = ftree_root(ws->tree.model);
    *out_ok = false;
    for (uint32_t i = 1; i < path->count; i += 1U) {
        ByteSlice dir = slice_empty();
        ExecStatus st = join_typed(scratch, root, path, i, &dir);
        FsKind kind = FS_KIND_NONE;
        if (st == STATUS_OK) {
            st = fs_path_kind(scratch, dir, &kind);
        }
        if (st != STATUS_OK) {
            return soft_error(ws, st, "cannot inspect path");
        }
        if (kind == FS_KIND_NONE) {
            st = fs_mkdir(scratch, dir, TREE_DIR_MODE);
            if (st != STATUS_OK) {
                return soft_error(ws, st, "cannot create directory");
            }
        } else if (kind == FS_KIND_FILE || kind == FS_KIND_OTHER) {
            say(ws, "not a directory: ", path->comps[i - 1U], "", true);
            return STATUS_OK;
        }
    }
    *out_ok = true;
    return STATUS_OK;
}

static void reselect(Workspace* ws, Arena* scratch, ByteSlice abs_path) {
    uint32_t idx = 0;
    ExecStatus st = ftree_reveal(ws->tree.model, scratch, abs_path, show_all(ws), &idx);
    if (st == STATUS_OK) {
        ftree_set_selected(ws->tree.model, idx);
        tree_scroll_selected_into_view(ws);
    }
}

static ExecStatus add_confirm(Workspace* ws, Arena* scratch, ByteSlice text) {
    TypedPath path = { 0 };
    const char* err = typed_path_parse(text, &path);
    if (err != nullptr) {
        ws_set_error(ws, err);
        return STATUS_OK;
    }
    bool parents_ok = false;
    ExecStatus st = make_parents(ws, scratch, &path, &parents_ok);
    if (st != STATUS_OK || !parents_ok) {
        return st;
    }
    ByteSlice abs_path = slice_empty();
    st = join_typed(scratch, ftree_root(ws->tree.model), &path, path.count, &abs_path);
    if (st != STATUS_OK) {
        return st;
    }
    if (path.trailing_slash) {
        st = fs_mkdir(scratch, abs_path, TREE_DIR_MODE);
    } else {
        st = fs_create_empty_file(scratch, abs_path, TREE_FILE_MODE);
    }
    if (st != STATUS_OK) {
        if (st == STATUS_ERR_CONFLICT) {
            say(ws, "already exists: ", path.comps[path.count - 1U], "", true);
            return STATUS_OK;
        }
        return soft_error(ws, st, "cannot create it");
    }
    st = tree_refresh(ws, scratch);
    if (st == STATUS_OK) {
        reselect(ws, scratch, abs_path);
        say(ws, path.trailing_slash ? "created directory " : "created ",
            slice_sub(text, 0, text.len), "", false);
    }
    return st;
}

static ExecStatus entry_real_path(Arena* scratch, ByteSlice abs_path, ByteSlice* out) {
    uint64_t slash = 0;
    for (uint64_t i = 0; i < abs_path.len; i += 1U) {
        if (abs_path.ptr[i] == '/') {
            slash = i;
        }
    }
    ByteSlice parent = slash == 0 ? slice_from_cstr("/") : slice_take(abs_path, slash);
    ByteSlice name = slice_drop(abs_path, slash + 1U);
    HeapBuf real = { 0 };
    heap_buf_init(&real);
    ExecStatus st = fs_resolve_target_path(scratch, parent, &real);
    if (st == STATUS_OK) {
        bool need_slash = real.len > 0 && real.data[real.len - 1U] != '/';
        uint64_t total = real.len + (need_slash ? 1U : 0U) + name.len;
        void* raw = nullptr;
        st = arena_alloc(scratch, total, 1, &raw);
        if (st == STATUS_OK) {
            uint8_t* dst = raw;
            core_memcpy(dst, real.data, real.len);
            if (need_slash) {
                dst[real.len] = '/';
            }
            core_memcpy(dst + real.len + (need_slash ? 1U : 0U), name.ptr, name.len);
            *out = slice_from_parts(dst, total);
        }
    }
    heap_buf_destroy(&real);
    return st;
}

static bool buffer_covered(const BufferSlot* slot, ByteSlice real, bool is_dir) {
    ByteSlice have = slice_from_parts(slot->real_path.data, slot->real_path.len);
    if (have.len == 0) {
        return false;
    }
    if (!is_dir) {
        return slice_eq(have, real);
    }
    return have.len > real.len && slice_starts_with(have, real) && have.ptr[real.len] == '/';
}

typedef struct {
    uint32_t* ids;
    uint32_t count;
    BufferId dirty;
} Affected;

static ExecStatus collect_affected(
    const Workspace* ws,
    Arena* scratch,
    ByteSlice real,
    bool is_dir,
    Affected* out
) {
    *out = (Affected){ 0 };
    uint32_t total = ws_buffer_count(ws);
    void* raw = nullptr;
    ExecStatus st = arena_alloc(scratch, (uint64_t)total * 4U + 4U, 4, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    out->ids = raw;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const BufferSlot* slot = ws_buffer_const(ws, id);
        if (!buffer_covered(slot, real, is_dir)) {
            continue;
        }
        out->ids[out->count] = id.raw;
        out->count += 1U;
        if (slot->group_open || ws_buffer_dirty(ws, id)) {
            out->dirty = id;
        }
    }
    return STATUS_OK;
}

static void say_unsaved(Workspace* ws, BufferId id) {
    const BufferSlot* slot = ws_buffer_const(ws, id);
    say(ws, "unsaved changes in ", buffer_file_path(slot->buf), ": save or close it first", true);
}

static ExecStatus entry_target(
    Workspace* ws,
    Arena* scratch,
    uint32_t idx,
    ByteSlice* out_abs,
    ByteSlice* out_rel
) {
    FileTree* tree = ws->tree.model;
    ExecStatus st = ftree_path(tree, idx, scratch, out_abs);
    if (st == STATUS_OK) {
        st = ftree_rel_path(tree, idx, scratch, out_rel);
    }
    return st == STATUS_OK ? st : soft_error(ws, st, "path too deep");
}

static bool rel_is_plain(ByteSlice rel) {
    uint64_t pos = 0;
    while (pos < rel.len) {
        uint64_t end = pos;
        while (end < rel.len && rel.ptr[end] != '/') {
            end += 1U;
        }
        if (!ftree_name_is_plain(slice_sub(rel, pos, end))) {
            return false;
        }
        pos = end + 1U;
    }
    return true;
}

static ExecStatus remember_target(Workspace* ws, ByteSlice abs_path) {
    ws->tree.op_path.len = 0;
    return heap_buf_append(&ws->tree.op_path, abs_path.ptr, abs_path.len);
}

static ExecStatus rename_prompt(Workspace* ws, Arena* scratch) {
    FileTree* tree = ws->tree.model;
    if (ftree_count(tree) == 0) {
        return STATUS_OK;
    }
    uint32_t selected = ftree_selected(tree);
    ByteSlice abs_path = slice_empty();
    ByteSlice rel = slice_empty();
    ExecStatus st = entry_target(ws, scratch, selected, &abs_path, &rel);
    if (st != STATUS_OK || rel.len == 0) {
        return st;
    }
    if (!rel_is_plain(rel)) {
        ws_set_error(ws, "this name cannot be edited here");
        return STATUS_OK;
    }
    bool is_dir = ftree_entry(tree, selected)->is_dir;
    ByteSlice real = slice_empty();
    Affected affected = { 0 };
    st = entry_real_path(scratch, abs_path, &real);
    if (st == STATUS_OK) {
        st = collect_affected(ws, scratch, real, is_dir, &affected);
    }
    if (st != STATUS_OK) {
        return soft_error(ws, st, "cannot inspect path");
    }
    if (!buffer_id_is_null(affected.dirty)) {
        say_unsaved(ws, affected.dirty);
        return STATUS_OK;
    }
    st = remember_target(ws, abs_path);
    if (st == STATUS_OK) {
        st = prefill_prompt(ws, PROMPT_TREE_RENAME, rel);
    }
    return st;
}

static ExecStatus rename_confirm(Workspace* ws, Arena* scratch, ByteSlice text) {
    ByteSlice old_abs = slice_empty();
    ExecStatus st = arena_copy_slice(
        scratch, slice_from_parts(ws->tree.op_path.data, ws->tree.op_path.len), &old_abs
    );
    if (st != STATUS_OK) {
        return st;
    }
    TypedPath path = { 0 };
    const char* err = typed_path_parse(text, &path);
    if (err != nullptr) {
        ws_set_error(ws, err);
        return STATUS_OK;
    }
    ByteSlice new_abs = slice_empty();
    st = join_typed(scratch, ftree_root(ws->tree.model), &path, path.count, &new_abs);
    if (st != STATUS_OK) {
        return st;
    }
    if (slice_eq(new_abs, old_abs)) {
        ws_set_message(ws, "name unchanged");
        return STATUS_OK;
    }
    if (new_abs.len > old_abs.len && slice_starts_with(new_abs, old_abs)
        && new_abs.ptr[old_abs.len] == '/') {
        ws_set_error(ws, "cannot move a directory into itself");
        return STATUS_OK;
    }
    FsKind kind = FS_KIND_NONE;
    st = fs_path_kind(scratch, old_abs, &kind);
    if (st != STATUS_OK || kind == FS_KIND_NONE) {
        return soft_error(ws, st, "it no longer exists: refresh the tree with R");
    }
    ByteSlice old_real = slice_empty();
    Affected affected = { 0 };
    st = entry_real_path(scratch, old_abs, &old_real);
    if (st == STATUS_OK) {
        st = collect_affected(ws, scratch, old_real, kind == FS_KIND_DIR, &affected);
    }
    if (st != STATUS_OK) {
        return soft_error(ws, st, "cannot inspect path");
    }
    if (!buffer_id_is_null(affected.dirty)) {
        say_unsaved(ws, affected.dirty);
        return STATUS_OK;
    }
    bool parents_ok = false;
    st = make_parents(ws, scratch, &path, &parents_ok);
    if (st != STATUS_OK || !parents_ok) {
        return st;
    }
    st = fs_rename(scratch, old_abs, new_abs);
    if (st != STATUS_OK) {
        if (st == STATUS_ERR_CONFLICT) {
            say(ws, "already exists: ", path.comps[path.count - 1U], "", true);
            return STATUS_OK;
        }
        return soft_error(ws, st, "rename failed");
    }
    for (uint32_t i = 0; i < affected.count; i += 1U) {
        BufferId id = { .raw = affected.ids[i] };
        const BufferSlot* slot = ws_buffer_const(ws, id);
        ByteSlice have = slice_from_parts(slot->real_path.data, slot->real_path.len);
        ByteSlice suffix = slice_drop(have, old_real.len);
        uint64_t total = new_abs.len + suffix.len;
        void* raw = nullptr;
        st = arena_alloc(scratch, total + 1U, 1, &raw);
        if (st != STATUS_OK) {
            return st;
        }
        core_memcpy(raw, new_abs.ptr, new_abs.len);
        core_memcpy((uint8_t*)raw + new_abs.len, suffix.ptr, suffix.len);
        ByteSlice moved = slice_from_parts(raw, total);
        st = ws_buffer_moved(ws, id, scratch, moved);
        if (st != STATUS_OK) {
            return st;
        }
    }
    st = tree_refresh(ws, scratch);
    if (st == STATUS_OK) {
        reselect(ws, scratch, new_abs);
        say(ws, "renamed to ", text, "", false);
    }
    return st;
}

static void append_label_name(MsgBuf* label, ByteSlice name) {
    uint64_t shown = min_u64(name.len, TREE_LABEL_NAME_COLS);
    for (uint64_t i = 0; i < shown; i += 1U) {
        uint8_t ch = name.ptr[i];
        uint8_t plain = ch >= 0x20U && ch < 0x7FU ? ch : (uint8_t)'?';
        msgbuf_append(label, slice_from_parts(&plain, 1));
    }
    if (shown < name.len) {
        msgbuf_append(label, slice_from_cstr("..."));
    }
}

static ExecStatus delete_prompt(Workspace* ws, Arena* scratch) {
    FileTree* tree = ws->tree.model;
    if (ftree_count(tree) == 0) {
        return STATUS_OK;
    }
    uint32_t selected = ftree_selected(tree);
    ByteSlice abs_path = slice_empty();
    ByteSlice rel = slice_empty();
    ExecStatus st = entry_target(ws, scratch, selected, &abs_path, &rel);
    if (st != STATUS_OK || rel.len == 0) {
        return st;
    }
    const TreeEntry* entry = ftree_entry(tree, selected);
    ByteSlice real = slice_empty();
    Affected affected = { 0 };
    st = entry_real_path(scratch, abs_path, &real);
    if (st == STATUS_OK) {
        st = collect_affected(ws, scratch, real, entry->is_dir, &affected);
    }
    if (st != STATUS_OK) {
        return soft_error(ws, st, "cannot inspect path");
    }
    if (!buffer_id_is_null(affected.dirty)) {
        say_unsaved(ws, affected.dirty);
        return STATUS_OK;
    }
    ByteSlice name = ftree_name(tree, entry);
    ws->tree.op_label.len = 0;
    MsgBuf label = { 0 };
    msgbuf_append(&label, slice_from_cstr(entry->is_dir ? "delete dir " : "delete "));
    append_label_name(&label, name);
    msgbuf_append(&label, slice_from_cstr("? [y/N]:"));
    st = heap_buf_append(&ws->tree.op_label, label.data, label.len);
    if (st == STATUS_OK) {
        st = remember_target(ws, abs_path);
    }
    if (st == STATUS_OK) {
        st = ex_prompt_open(ws, PROMPT_TREE_DELETE);
    }
    return st;
}

typedef struct {
    HeapBuf blob;
    HeapBuf spans;
    uint32_t count;
} DirList;

static ExecStatus dir_list_push(DirList* list, ByteSlice path) {
    if (list->count >= TREE_DELETE_MAX_DIRS) {
        return STATUS_ERR_OVERFLOW;
    }
    ByteSpan span = { .off = list->blob.len, .len = path.len };
    ExecStatus st = heap_buf_append(&list->blob, path.ptr, path.len);
    if (st == STATUS_OK) {
        st = heap_buf_append(&list->spans, &span, (uint64_t)sizeof(span));
    }
    list->count += st == STATUS_OK ? 1U : 0U;
    return st;
}

static ByteSlice dir_list_at(const DirList* list, uint32_t idx) {
    ByteSpan span = { 0 };
    core_memcpy(&span, list->spans.data + (uint64_t)idx * sizeof(span), (uint64_t)sizeof(span));
    return slice_from_parts(list->blob.data + span.off, span.len);
}

static ExecStatus remove_children(DirList* dirs, uint32_t idx, Arena* scratch, uint64_t* removed) {
    ByteSlice dir = dir_list_at(dirs, idx);
    HeapBuf names = { 0 };
    HeapBuf entries = { 0 };
    heap_buf_init(&names);
    heap_buf_init(&entries);
    ByteSlice dir_copy = slice_empty();
    ExecStatus st = arena_copy_slice(scratch, dir, &dir_copy);
    if (st == STATUS_OK) {
        st = fs_list_dir(scratch, dir_copy, &names, &entries);
    }
    uint64_t found = entries.len / (uint64_t)sizeof(FsDirEntry);
    const FsDirEntry* ents = (const FsDirEntry*)(const void*)entries.data;
    for (uint64_t i = 0; st == STATUS_OK && i < found; i += 1U) {
        ArenaMark mark = arena_mark(scratch);
        ByteSlice name = slice_from_parts(names.data + ents[i].name_off, ents[i].name_len);
        uint64_t total = dir_copy.len + 1U + name.len;
        void* raw = nullptr;
        st = arena_alloc(scratch, total, 1, &raw);
        FsKind kind = FS_KIND_NONE;
        ByteSlice child = slice_empty();
        if (st == STATUS_OK) {
            uint8_t* dst = raw;
            core_memcpy(dst, dir_copy.ptr, dir_copy.len);
            dst[dir_copy.len] = '/';
            core_memcpy(dst + dir_copy.len + 1U, name.ptr, name.len);
            child = slice_from_parts(dst, total);
            st = fs_path_kind(scratch, child, &kind);
        }
        if (st == STATUS_OK && kind == FS_KIND_DIR) {
            st = dir_list_push(dirs, child);
        } else if (st == STATUS_OK && kind != FS_KIND_NONE) {
            st = fs_unlink(scratch, child);
            *removed += st == STATUS_OK ? 1U : 0U;
        }
        arena_rewind(scratch, mark);
    }
    heap_buf_destroy(&names);
    heap_buf_destroy(&entries);
    return st;
}

/* Directories are listed breadth first and removed in reverse, so children go before parents. */
static ExecStatus remove_tree(Arena* scratch, ByteSlice root, uint64_t* removed) {
    DirList dirs = { 0 };
    heap_buf_init(&dirs.blob);
    heap_buf_init(&dirs.spans);
    ExecStatus st = dir_list_push(&dirs, root);
    for (uint32_t next = 0; st == STATUS_OK && next < dirs.count; next += 1U) {
        st = remove_children(&dirs, next, scratch, removed);
    }
    for (uint32_t i = dirs.count; st == STATUS_OK && i > 0; i -= 1U) {
        ArenaMark mark = arena_mark(scratch);
        ByteSlice dir = slice_empty();
        st = arena_copy_slice(scratch, dir_list_at(&dirs, i - 1U), &dir);
        if (st == STATUS_OK) {
            st = fs_rmdir(scratch, dir);
        }
        *removed += st == STATUS_OK ? 1U : 0U;
        arena_rewind(scratch, mark);
    }
    heap_buf_destroy(&dirs.blob);
    heap_buf_destroy(&dirs.spans);
    return st;
}

static ExecStatus delete_confirm(Workspace* ws, Arena* scratch) {
    ByteSlice abs_path = slice_empty();
    ExecStatus st = arena_copy_slice(
        scratch, slice_from_parts(ws->tree.op_path.data, ws->tree.op_path.len), &abs_path
    );
    if (st != STATUS_OK) {
        return st;
    }
    FsKind kind = FS_KIND_NONE;
    st = fs_path_kind(scratch, abs_path, &kind);
    if (st != STATUS_OK || kind == FS_KIND_NONE) {
        return soft_error(ws, st, "it no longer exists: refresh the tree with R");
    }
    ByteSlice real = slice_empty();
    Affected affected = { 0 };
    st = entry_real_path(scratch, abs_path, &real);
    if (st == STATUS_OK) {
        st = collect_affected(ws, scratch, real, kind == FS_KIND_DIR, &affected);
    }
    if (st != STATUS_OK) {
        return soft_error(ws, st, "cannot inspect path");
    }
    if (!buffer_id_is_null(affected.dirty)) {
        say_unsaved(ws, affected.dirty);
        return STATUS_OK;
    }
    uint64_t removed = 0;
    if (kind == FS_KIND_DIR) {
        st = remove_tree(scratch, abs_path, &removed);
    } else {
        st = fs_unlink(scratch, abs_path);
        removed += st == STATUS_OK ? 1U : 0U;
    }
    for (uint32_t i = 0; i < affected.count; i += 1U) {
        ExecStatus close_st = ws_close_buffer(ws, (BufferId){ .raw = affected.ids[i] }, false);
        if (close_st == STATUS_ERR_OOM) {
            return close_st;
        }
    }
    ExecStatus refresh_st = tree_refresh(ws, scratch);
    if (refresh_st != STATUS_OK) {
        return refresh_st;
    }
    if (st != STATUS_OK) {
        return soft_error(ws, st, "delete failed part way: refresh with R");
    }
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr("deleted "));
    uint64_t base = 0;
    for (uint64_t i = 0; i < abs_path.len; i += 1U) {
        base = abs_path.ptr[i] == '/' ? i + 1U : base;
    }
    append_clean(&msg, slice_drop(abs_path, base));
    if (kind == FS_KIND_DIR) {
        msgbuf_append(&msg, slice_from_cstr("/ ("));
        msgbuf_append_u64(&msg, removed);
        msgbuf_append(&msg, slice_from_cstr(" items)"));
    }
    msgbuf_publish(ws, &msg);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus tree_prompt_confirm(Workspace* ws, Arena* scratch) {
    assert(ws != nullptr);
    PromptKind kind = ws->prompt.kind;
    ByteSlice text = slice_empty();
    ExecStatus st = arena_copy_slice(
        scratch, slice_from_parts(ws->prompt.text.data, ws->prompt.text.len), &text
    );
    if (st != STATUS_OK) {
        return st;
    }
    ex_prompt_close(ws);
    switch (kind) {
    case PROMPT_TREE_ADD:
        return add_confirm(ws, scratch, text);
    case PROMPT_TREE_RENAME:
        return rename_confirm(ws, scratch, text);
    case PROMPT_TREE_DELETE:
    case PROMPT_COMMAND:
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
    case PROMPT_RENAME:
        return STATUS_OK;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus tree_delete_key(Workspace* ws, Arena* scratch, const InputEvent* ev) {
    assert(ws != nullptr);
    assert(ev->kind == INPUT_EVENT_KEY);
    KeyChord chord = keymap_chord_from_event(ev);
    ex_prompt_close(ws);
    if (is_char(&chord, 'y') || is_char(&chord, 'Y')) {
        return delete_confirm(ws, scratch);
    }
    ws_set_message(ws, "delete cancelled");
    return STATUS_OK;
}

ByteSlice tree_prompt_label(const Workspace* ws) {
    return slice_from_parts(ws->tree.op_label.data, ws->tree.op_label.len);
}

static ExecStatus handle_pending(Workspace* ws, TreePending pending, const KeyChord* chord) {
    if (pending == TREE_PENDING_SPACE && is_char(chord, 'e')) {
        tree_leave_focus(ws);
    } else if (pending == TREE_PENDING_G && is_char(chord, 'g')) {
        ftree_set_selected(ws->tree.model, 0U);
        tree_scroll_selected_into_view(ws);
    }
    ws->tree.count = 0;
    return STATUS_OK;
}

static bool take_count_digit(TreeState* tree, const KeyChord* chord) {
    bool digit = chord->code == KEY_CODEPOINT && chord->mods == 0 && chord->codepoint >= '0'
                 && chord->codepoint <= '9';
    if (!digit || (chord->codepoint == '0' && tree->count == 0)) {
        return false;
    }
    tree->count = min_u32(tree->count * 10U + (chord->codepoint - '0'), EDITOR_COUNT_MAX);
    return true;
}

static ExecStatus codepoint_key(Workspace* ws, Arena* scratch, uint32_t cp, uint32_t count) {
    FileTree* tree = ws->tree.model;
    switch (cp) {
    case 'j':
        move_selection(ws, count, true);
        return STATUS_OK;
    case 'k':
        move_selection(ws, count, false);
        return STATUS_OK;
    case 'l':
        return activate(ws, scratch, false);
    case 'h':
        go_left(ws);
        return STATUS_OK;
    case 'g':
        ws->tree.pending = TREE_PENDING_G;
        return STATUS_OK;
    case 'G':
        ftree_set_selected(tree, ftree_count(tree) > 0 ? ftree_count(tree) - 1U : 0U);
        tree_scroll_selected_into_view(ws);
        return STATUS_OK;
    case ':':
        return ex_prompt_open(ws, PROMPT_COMMAND);
    case ' ':
        ws->tree.pending = TREE_PENDING_SPACE;
        return STATUS_OK;
    case 'a':
        return add_prompt(ws, scratch);
    case 'r':
        return rename_prompt(ws, scratch);
    case 'd':
        return delete_prompt(ws, scratch);
    case 'R': {
        ws_set_message(ws, "");
        ExecStatus st = tree_refresh(ws, scratch);
        if (st == STATUS_OK && ws->message_len == 0) {
            ws_set_message(ws, "tree refreshed");
        }
        return st;
    }
    default:
        return STATUS_OK;
    }
}

[[nodiscard]] ExecStatus tree_handle_key(Workspace* ws, Arena* scratch, const InputEvent* ev) {
    assert(ws != nullptr);
    if (ev->kind != INPUT_EVENT_KEY) {
        return STATUS_OK;
    }
    TreeState* tree = &ws->tree;
    KeyChord chord = keymap_chord_from_event(ev);
    TreePending pending = tree->pending;
    tree->pending = TREE_PENDING_NONE;
    if (chord.code == KEY_ESC) {
        tree_leave_focus(ws);
        return STATUS_OK;
    }
    if (pending != TREE_PENDING_NONE) {
        return handle_pending(ws, pending, &chord);
    }
    if (take_count_digit(tree, &chord)) {
        return STATUS_OK;
    }
    uint32_t count = max_u32(tree->count, 1U);
    tree->count = 0;
    uint32_t page = max_u32(tree_list_rows(ws) / 2U, TREE_PAGE_MIN);
    switch (chord.code) {
    case KEY_DOWN:
        move_selection(ws, count, true);
        return STATUS_OK;
    case KEY_UP:
        move_selection(ws, count, false);
        return STATUS_OK;
    case KEY_PAGE_DOWN:
        move_selection(ws, page, true);
        return STATUS_OK;
    case KEY_PAGE_UP:
        move_selection(ws, page, false);
        return STATUS_OK;
    case KEY_HOME:
        ftree_set_selected(tree->model, 0U);
        tree_scroll_selected_into_view(ws);
        return STATUS_OK;
    case KEY_END:
        ftree_set_selected(
            tree->model, ftree_count(tree->model) > 0 ? ftree_count(tree->model) - 1U : 0U
        );
        tree_scroll_selected_into_view(ws);
        return STATUS_OK;
    case KEY_ENTER:
        return activate(ws, scratch, true);
    case KEY_RIGHT:
        return activate(ws, scratch, false);
    case KEY_LEFT:
        go_left(ws);
        return STATUS_OK;
    case KEY_CODEPOINT:
        if ((chord.mods & (KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER)) != 0) {
            return STATUS_OK;
        }
        return codepoint_key(ws, scratch, chord.codepoint, count);
    case KEY_ESC:
    case KEY_TAB:
    case KEY_BACKSPACE:
    case KEY_DELETE:
    case KEY_INSERT:
    case KEY_F1:
    case KEY_F2:
    case KEY_F3:
    case KEY_F4:
    case KEY_F5:
    case KEY_F6:
    case KEY_F7:
    case KEY_F8:
    case KEY_F9:
    case KEY_F10:
    case KEY_F11:
    case KEY_F12:
        return STATUS_OK;
    }
    return STATUS_OK;
}
