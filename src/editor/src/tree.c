/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-28
 */
#include "editor/tree.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/ex.h"
#include "editor/feedback.h"
#include "editor/keymap.h"
#include "editor/msgbuf.h"
#include "term/input.h"
#include "text/utf8.h"
#include "tree_internal.h"
#include "ui/file_tree.h"
#include "workspace_internal.h"

#include <assert.h>

constexpr u32 TREE_PAGE_MIN = 1;

/**
 * initializes an empty tree state and allocates its backing model.
 *
 * @param tree target tree state to initialize, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus tree_state_init(TreeState* tree, Allocator allocator) {
    assert(tree != nullptr);
    *tree = (TreeState){ 0 };
    return ftree_create(allocator, &tree->model);
}

/**
 * releases the tree model and heap buffers owned by the tree state.
 *
 * @param tree target tree state to destroy, must not be null.
 */
void tree_state_destroy(TreeState* tree) {
    assert(tree != nullptr);
    ftree_destroy(tree->model);
    tree->model = nullptr;
    byte_buffer_destroy(tree->op_path);
    byte_buffer_destroy(tree->op_label);
    tree->op_path = nullptr;
    tree->op_label = nullptr;
}

/**
 * returns the sidebar column width excluding its border, or zero when hidden
 * or when the terminal is too small.
 *
 * @param workspace active workspace, must not be null.
 * @return effective sidebar width in columns.
 */
u16 tree_effective_cols(const Workspace* workspace) {
    assert(workspace != nullptr);
    if (!workspace->tree.visible) {
        return 0;
    }
    if (workspace->view_dims.cols < TREE_AUTOHIDE_COLS) {
        return 0;
    }
    if (workspace->view_dims.rows < TREE_MIN_ROWS) {
        return 0;
    }
    u32 want = max_u32(workspace->options.ui.tree_width, TREE_MIN_COLS);
    return narrow_u16(min_u32(want, static_cast(u32, workspace->view_dims.cols) / 2U));
}

/**
 * computes the height available to panes after subtracting top and reserved
 * rows.
 *
 * @param workspace active workspace, must not be null.
 * @return pane row count, clamped to zero.
 */
static u32 pane_rows(const Workspace* workspace) {
    assert(workspace != nullptr);
    u32 taken =
        static_cast(u32, workspace->view_dims.reserved_rows) + workspace->view_dims.top_rows;
    if (workspace->view_dims.rows > taken) {
        return static_cast(u32, workspace->view_dims.rows) - taken;
    }
    return 0U;
}

/**
 * returns the number of entry rows visible between the sidebar header and
 * footer.
 *
 * @param workspace active workspace, must not be null.
 * @return visible entry row count, or zero when the sidebar is hidden.
 */
u32 tree_list_rows(const Workspace* workspace) {
    assert(workspace != nullptr);
    if (workspace->view_dims.tree_cols == 0) {
        return 0;
    }
    u32 rows = pane_rows(workspace);
    if (rows >= TREE_MIN_ROWS) {
        return rows - 2U;
    }
    return rows;
}

/**
 * adjusts scroll offset so the selected entry stays within the visible list
 * rows.
 *
 * @param workspace active workspace, must not be null.
 */
void tree_reveal_selected(Workspace* workspace) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    u32 count = ftree_count(tree);
    u32 rows = tree_list_rows(workspace);
    if (count == 0 || rows == 0) {
        ftree_set_selected(tree, 0U);
        ftree_set_scroll(tree, 0U);
        return;
    }
    u32 selected = min_u32(ftree_selected(tree), count - 1U);
    u32 scroll_top = ftree_scroll(tree);
    if (selected < scroll_top) {
        scroll_top = selected;
    } else if (selected >= scroll_top + rows) {
        scroll_top = selected + 1U - rows;
    }
    if (count > rows && scroll_top > count - rows) {
        scroll_top = count - rows;
    }
    ftree_set_selected(tree, selected);
    ftree_set_scroll(tree, scroll_top);
}

/**
 * tests whether a decoded UTF-8 token is printable and safe for status line
 * display.
 *
 * @param token decoded token from UTF-8 scanning.
 * @return true when the token represents a non-control scalar value.
 */
static bool is_printable_token(TextToken token) {
    if (token.is_raw_byte || token.codepoint < 0x20U) {
        return false;
    }
    if (token.codepoint >= 0x7FU && token.codepoint <= 0x9FU) {
        return false;
    }
    return true;
}

/**
 * appends text to a message buffer, replacing invalid or control sequences
 * with question marks.
 *
 * @param message destination message buffer, must not be null.
 * @param text source bytes to sanitize and append.
 */
void tree_append_clean(MsgBuf* message, ByteSlice text) {
    assert(message != nullptr);
    u64 offset = 0;
    while (offset < text.len) {
        TextToken token = { 0 };
        if (!utf8_decode_next(text, offset, &token)) {
            break;
        }
        if (is_printable_token(token)) {
            msgbuf_append(message, slice_sub(text, offset, offset + token.byte_len));
        } else {
            msgbuf_append(message, SLICE_LIT("?"));
        }
        offset += token.byte_len;
    }
}

/**
 * formats and publishes a status or error message containing a sanitized
 * filename or path fragment.
 *
 * @param workspace active workspace, must not be null.
 * @param head literal prefix text, must not be null.
 * @param name untrusted path or name bytes to sanitize.
 * @param tail literal suffix text, must not be null.
 * @param is_error true to publish as an error message.
 */
void tree_say(
    Workspace* workspace,
    const char* head,
    ByteSlice name,
    const char* tail,
    bool is_error
) {
    assert(workspace != nullptr);
    MsgBuf message = { 0 };
    msgbuf_append(&message, slice_from_cstr(head));
    tree_append_clean(&message, name);
    msgbuf_append(&message, slice_from_cstr(tail));
    if (is_error) {
        ws_post_error(workspace, slice_from_parts(message.data, message.len));
    } else {
        msgbuf_publish(workspace, &message);
    }
}

/**
 * reports non-OOM failures as workspace error messages while propagating OOM.
 *
 * @param workspace active workspace, must not be null.
 * @param status failing status to evaluate.
 * @param text human-readable error message for non-OOM failures.
 * @return out-of-memory status unchanged, or success for handled errors.
 */
[[nodiscard]] ExecStatus tree_soft_error(
    Workspace* workspace,
    ExecStatus status,
    const char* text
) {
    assert(workspace != nullptr);
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    ws_set_error(workspace, text);
    return STATUS_OK;
}

/**
 * loads a root directory into the tree model, falling back to the current
 * working directory when the requested path is empty.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param directory target root directory, or empty for cwd.
 * @return success on completion, or a filesystem or allocation error.
 */
static ExecStatus load_root(Workspace* workspace, Arena* scratch, ByteSlice directory) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    ArenaMark mark = arena_mark(scratch);
    ByteBuffer* cwd = nullptr;
    ExecStatus status = STATUS_OK;
    if (directory.len == 0) {
        status = byte_buffer_create(workspace->allocator, 0, &cwd);
        if (status == STATUS_OK) {
            status = fs_getcwd(cwd);
        }
        directory = byte_buffer_slice(cwd);
    }
    if (status == STATUS_OK) {
        status =
            ftree_set_root(workspace->tree.model, scratch, directory, tree_show_all(workspace));
    }
    byte_buffer_destroy(cwd);
    arena_rewind(scratch, mark);
    return status;
}

/**
 * recomputes workspace pane geometry using its current terminal dimensions.
 *
 * @param workspace active workspace, must not be null.
 */
static void relayout(Workspace* workspace) {
    assert(workspace != nullptr);
    ws_resize(workspace, workspace->view_dims.rows, workspace->view_dims.cols);
}

/**
 * returns keyboard focus from the sidebar to the editor and clears pending
 * key state and repeat count.
 *
 * @param workspace active workspace, must not be null.
 */
void tree_leave_focus(Workspace* workspace) {
    assert(workspace != nullptr);
    workspace->tree.focused = false;
    workspace->tree.pending = TREE_PENDING_NONE;
    workspace->tree.count = 0;
}

/**
 * refreshes the loaded tree model from disk while reporting non-OOM failures
 * as workspace errors.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_refresh(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    if (!ftree_has_root(workspace->tree.model)) {
        return STATUS_OK;
    }
    ExecStatus status = ftree_refresh(workspace->tree.model, scratch, tree_show_all(workspace));
    workspace->tree.stale = false;
    if (status != STATUS_OK) {
        return tree_soft_error(workspace, status, "tree refresh failed");
    }
    return STATUS_OK;
}

/**
 * shows the sidebar, loading the working directory on first open, and
 * optionally gives it keyboard focus.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param focus true to move keyboard focus to the sidebar.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_show(Workspace* workspace, Arena* scratch, bool focus) {
    assert(workspace != nullptr);
    bool loaded_now = false;
    if (!ftree_has_root(workspace->tree.model)) {
        ExecStatus status = load_root(workspace, scratch, slice_empty());
        if (status != STATUS_OK) {
            return tree_soft_error(workspace, status, "cannot read the working directory");
        }
        loaded_now = true;
    }
    bool was_visible = workspace->tree.visible;
    workspace->tree.visible = true;
    workspace->tree.followed = 0;
    if (!was_visible) {
        relayout(workspace);
    }
    if (workspace->view_dims.tree_cols == 0) {
        ws_set_error(workspace, "terminal too narrow for the file tree");
        return STATUS_OK;
    }
    if (focus) {
        workspace->tree.focused = true;
        workspace->tree.pending = TREE_PENDING_NONE;
        workspace->tree.count = 0;
    }
    const bool needs_refresh = focus || workspace->tree.stale;
    if (!loaded_now && needs_refresh) {
        TRY(tree_refresh(workspace, scratch));
    }
    return tree_sync(workspace, scratch);
}

/**
 * hides the sidebar, clears its focus, and relayouts the workspace.
 *
 * @param workspace active workspace, must not be null.
 */
void tree_hide(Workspace* workspace) {
    assert(workspace != nullptr);
    workspace->tree.visible = false;
    workspace->tree.focused = false;
    relayout(workspace);
}

/**
 * toggles tree focus for the space-e shortcut, showing and focusing the tree
 * when it is hidden or unfocused.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_space_e(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    if (workspace->tree.visible && workspace->tree.focused) {
        tree_leave_focus(workspace);
        return STATUS_OK;
    }
    return tree_show(workspace, scratch, true);
}

/**
 * switches the sidebar root directory, opens and focuses the sidebar when
 * space permits, and syncs the active buffer selection.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param directory target directory path, or empty for the working directory.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_set_root(Workspace* workspace, Arena* scratch, ByteSlice directory) {
    assert(workspace != nullptr);
    ExecStatus status = load_root(workspace, scratch, directory);
    if (status != STATUS_OK) {
        const char* text = "cannot read directory";
        if (status == STATUS_ERR_NOT_FOUND) {
            text = "directory not found";
        } else if (status == STATUS_ERR_INVALID) {
            text = "not a directory";
        }
        return tree_soft_error(workspace, status, text);
    }
    workspace->tree.followed = 0;
    workspace->tree.stale = false;
    if (!workspace->tree.visible) {
        workspace->tree.visible = true;
        relayout(workspace);
    }
    if (workspace->view_dims.tree_cols > 0) {
        workspace->tree.focused = true;
    }
    tree_say(workspace, "tree root ", ftree_root(workspace->tree.model), "", false);
    return tree_sync(workspace, scratch);
}

/**
 * reports whether an ex command name belongs to the file tree command set.
 *
 * @param command ex command name without leading colon.
 * @return true for tree, tree-toggle, tree-focus, or tree-refresh.
 */
bool tree_is_command(ByteSlice command) {
    if (slice_eq(command, SLICE_LIT("tree"))) {
        return true;
    }
    if (slice_eq(command, SLICE_LIT("tree-toggle"))) {
        return true;
    }
    if (slice_eq(command, SLICE_LIT("tree-focus"))) {
        return true;
    }
    return slice_eq(command, SLICE_LIT("tree-refresh"));
}

/**
 * dispatches the tree ex commands including root changes, toggle, focus, and
 * refresh.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param command ex command name without leading colon.
 * @param args array of command argument slices.
 * @param argc number of entries in args.
 * @return success on completion, invalid status on bad arguments, or OOM.
 */
[[nodiscard]] ExecStatus tree_command(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice command,
    const ByteSlice* args,
    u32 argc
) {
    assert(workspace != nullptr);
    bool plain = slice_eq(command, SLICE_LIT("tree"));
    if (plain && argc == 1U) {
        if (args[0].len == 0) {
            ws_set_error(workspace, "invalid directory");
            return STATUS_ERR_INVALID;
        }
        return tree_set_root(workspace, scratch, args[0]);
    }
    if (argc != 0) {
        ws_set_error(workspace, "usage: :tree [dir], :tree-toggle, :tree-focus, :tree-refresh");
        return STATUS_ERR_INVALID;
    }
    if (slice_eq(command, SLICE_LIT("tree-refresh"))) {
        if (!workspace->tree.visible) {
            ws_set_error(workspace, "the file tree is not shown");
            return STATUS_ERR_INVALID;
        }
        ExecStatus status = tree_refresh(workspace, scratch);
        if (status == STATUS_OK && workspace->msg_log->message_len == 0) {
            ws_set_message(workspace, "tree refreshed");
        }
        return status;
    }
    if (slice_eq(command, SLICE_LIT("tree-focus"))) {
        return tree_show(workspace, scratch, true);
    }
    if (workspace->tree.visible) {
        tree_hide(workspace);
        ws_set_message(workspace, "tree closed");
        return STATUS_OK;
    }
    return tree_show(workspace, scratch, plain);
}

/**
 * refreshes a stale sidebar and reveals the focused buffer path when the
 * focused buffer changes and follow mode is enabled.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_sync(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    TreeState* tree = &workspace->tree;
    if (!tree->visible || workspace->view_dims.tree_cols == 0) {
        return STATUS_OK;
    }
    if (!ftree_has_root(tree->model)) {
        return STATUS_OK;
    }
    if (tree->stale) {
        TRY(tree_refresh(workspace, scratch));
    }
    BufferId current = ws_focused_view_const(workspace)->buffer;
    if (!workspace->options.ui.tree_follow || current.raw == tree->followed) {
        return STATUS_OK;
    }
    tree->followed = current.raw;
    const BufferSlot* slot = ws_buffer_const(workspace, current);
    ByteSlice real_path = byte_buffer_slice(slot->real_path);
    if (real_path.len == 0) {
        return STATUS_OK;
    }
    u32 index = 0;
    ExecStatus status =
        ftree_reveal(tree->model, scratch, real_path, tree_show_all(workspace), &index);
    if (status == STATUS_OK) {
        ftree_set_selected(tree->model, index);
        tree_reveal_selected(workspace);
    }
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    return STATUS_OK;
}

/**
 * checks whether a key chord represents an unmodified codepoint match.
 *
 * @param chord normalized key chord to inspect, must not be null.
 * @param codepoint expected unicode codepoint.
 * @return true when chord matches the bare codepoint.
 */
static bool is_char(const KeyChord* chord, u32 codepoint) {
    assert(chord != nullptr);
    if (chord->code != KEY_CODEPOINT || chord->mods != 0) {
        return false;
    }
    return chord->codepoint == codepoint;
}

/**
 * moves the sidebar selection up or down by count rows and keeps it in view.
 *
 * @param workspace active workspace, must not be null.
 * @param count number of rows to move.
 * @param down true to move forward, false to move backward.
 */
static void move_selection(Workspace* workspace, u32 count, bool down) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    u32 total = ftree_count(tree);
    if (total == 0) {
        return;
    }
    u32 selected = ftree_selected(tree);
    if (down) {
        selected = min_u32(selected + min_u32(count, total), total - 1U);
    } else if (selected > count) {
        selected -= count;
    } else {
        selected = 0U;
    }
    ftree_set_selected(tree, selected);
    tree_reveal_selected(workspace);
}

/**
 * selects the final entry in the sidebar and scrolls it into view.
 *
 * @param workspace active workspace, must not be null.
 */
static void select_last(Workspace* workspace) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    u32 count = ftree_count(tree);
    u32 target = 0U;
    if (count > 0) {
        target = count - 1U;
    }
    ftree_set_selected(tree, target);
    tree_reveal_selected(workspace);
}

/**
 * expands the currently selected directory entry and reports non-OOM failures.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 */
static void expand_selected(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    ExecStatus status = ftree_expand(tree, scratch, ftree_selected(tree), tree_show_all(workspace));
    if (status == STATUS_ERR_OVERFLOW) {
        ws_set_error(workspace, "the tree is too large or too deep to expand");
    } else if (status != STATUS_OK && status != STATUS_ERR_OOM) {
        ws_set_error(workspace, "cannot read directory");
    }
    tree_reveal_selected(workspace);
}

/**
 * opens the selected file in the previously focused workspace view and leaves
 * sidebar focus.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus open_selected(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    ByteSlice path = slice_empty();
    ExecStatus status = ftree_path(tree, ftree_selected(tree), scratch, &path);
    if (status != STATUS_OK) {
        return tree_soft_error(workspace, status, "path too deep");
    }
    workspace->msg_log->message_len = 0;
    workspace->msg_log->message_is_error = false;
    BufferId id = BUFFER_NULL;
    status = ws_open_file(workspace, scratch, path, &id);
    if (status != STATUS_OK) {
        const char* message = "open failed";
        if (status == STATUS_ERR_INVALID) {
            message = "not a regular file";
        }
        return tree_soft_error(workspace, status, message);
    }
    if (!buffer_id_eq(ws_focused_view_const(workspace)->buffer, id)) {
        TRY(ws_show_opened(workspace, session_focus(workspace->session), id));
    }
    tree_leave_focus(workspace);
    const bool no_message = workspace->msg_log->message_len == 0;
    if (no_message && buffer_has_stat(ws_buffer_const(workspace, id)->buf)) {
        feedback_file(workspace, id, "opened");
    }
    return STATUS_OK;
}

/**
 * activates the selected entry, opening files or expanding and navigating
 * directories.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param enter true when triggered by enter or click rather than right arrow.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus activate(Workspace* workspace, Arena* scratch, bool enter) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    if (ftree_count(tree) == 0) {
        return STATUS_OK;
    }
    u32 selected = ftree_selected(tree);
    const TreeEntry* entry = ftree_entry(tree, selected);
    if (!entry->is_dir) {
        return open_selected(workspace, scratch);
    }
    if (!entry->expanded) {
        expand_selected(workspace, scratch);
    } else if (enter) {
        ftree_collapse(tree, selected);
    } else if (ftree_subtree_end(tree, selected) > selected + 1U) {
        ftree_set_selected(tree, selected + 1U);
    }
    tree_reveal_selected(workspace);
    return STATUS_OK;
}

/**
 * focuses the tree, selects the clicked entry, and activates it like enter so
 * files open and directories toggle expansion.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param index visible entry index that was clicked.
 * @return success on completion, or an out-of-memory or open error.
 */
[[nodiscard]] ExecStatus tree_click(Workspace* workspace, Arena* scratch, u32 index) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    if (index >= ftree_count(tree)) {
        return STATUS_OK;
    }
    workspace->tree.focused = true;
    workspace->tree.pending = TREE_PENDING_NONE;
    workspace->tree.count = 0;
    ftree_set_selected(tree, index);
    return activate(workspace, scratch, true);
}

/**
 * scrolls the entry list by the signed row delta while keeping selection
 * inside the visible range.
 *
 * @param workspace active workspace, must not be null.
 * @param rows signed row delta where negative values scroll up.
 */
void tree_scroll_rows(Workspace* workspace, i32 rows) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    u32 count = ftree_count(tree);
    u32 visible = tree_list_rows(workspace);
    u32 max_top = 0U;
    if (count > visible) {
        max_top = count - visible;
    }
    i64 top = static_cast(i64, ftree_scroll(tree)) + rows;
    if (top < 0) {
        top = 0;
    }
    u32 scroll_top = min_u32(narrow_u32(static_cast(u64, top)), max_top);
    ftree_set_scroll(tree, scroll_top);
    if (visible > 0 && count > 0) {
        u32 selected = max_u32(ftree_selected(tree), scroll_top);
        selected = min_u32(selected, scroll_top + visible - 1U);
        ftree_set_selected(tree, selected);
    }
}

/**
 * collapses the selected expanded directory or moves selection to its parent.
 *
 * @param workspace active workspace, must not be null.
 */
static void go_left(Workspace* workspace) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    if (ftree_count(tree) == 0) {
        return;
    }
    u32 selected = ftree_selected(tree);
    const TreeEntry* entry = ftree_entry(tree, selected);
    if (entry->is_dir && entry->expanded) {
        ftree_collapse(tree, selected);
    } else {
        u32 parent = ftree_parent(tree, selected);
        if (parent != FTREE_NONE) {
            ftree_set_selected(tree, parent);
        }
    }
    tree_reveal_selected(workspace);
}

/**
 * resolves a pending multi-key prefix sequence in the sidebar.
 *
 * @param workspace active workspace, must not be null.
 * @param pending prefix key waiting for completion.
 * @param chord follow-up key chord, must not be null.
 * @return success status.
 */
static ExecStatus handle_pending(Workspace* workspace, TreePending pending, const KeyChord* chord) {
    assert(workspace != nullptr);
    assert(chord != nullptr);
    if (pending == TREE_PENDING_SPACE && is_char(chord, 'e')) {
        tree_leave_focus(workspace);
    } else if (pending == TREE_PENDING_G && is_char(chord, 'g')) {
        ftree_set_selected(workspace->tree.model, 0U);
        tree_reveal_selected(workspace);
    }
    workspace->tree.count = 0;
    return STATUS_OK;
}

/**
 * accumulates a numeric repeat count digit when valid in the current state.
 *
 * @param tree sidebar state storing the accumulated count, must not be null.
 * @param chord incoming key chord, must not be null.
 * @return true when the key was consumed as part of a count prefix.
 */
static bool take_count_digit(TreeState* tree, const KeyChord* chord) {
    assert(tree != nullptr);
    assert(chord != nullptr);
    if (chord->code != KEY_CODEPOINT || chord->mods != 0) {
        return false;
    }
    if (chord->codepoint < '0' || chord->codepoint > '9') {
        return false;
    }
    if (chord->codepoint == '0' && tree->count == 0) {
        return false;
    }
    tree->count = min_u32(tree->count * 10U + (chord->codepoint - '0'), EDITOR_COUNT_MAX);
    return true;
}

/**
 * handles unmodified printable keybindings while the sidebar has focus.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param codepoint pressed unicode codepoint.
 * @param count resolved repeat count, at least one.
 * @return success on completion, or an out-of-memory or open error.
 */
static ExecStatus codepoint_key(Workspace* workspace, Arena* scratch, u32 codepoint, u32 count) {
    assert(workspace != nullptr);
    switch (codepoint) {
    case 'j':
        move_selection(workspace, count, true);
        return STATUS_OK;
    case 'k':
        move_selection(workspace, count, false);
        return STATUS_OK;
    case 'l':
        return activate(workspace, scratch, false);
    case 'h':
        go_left(workspace);
        return STATUS_OK;
    case 'g':
        workspace->tree.pending = TREE_PENDING_G;
        return STATUS_OK;
    case 'G':
        select_last(workspace);
        return STATUS_OK;
    case ':':
        return ex_prompt_open(workspace, PROMPT_COMMAND);
    case ' ':
        workspace->tree.pending = TREE_PENDING_SPACE;
        return STATUS_OK;
    case 'a':
        return tree_add_prompt(workspace, scratch);
    case 'r':
        return tree_rename_prompt(workspace, scratch);
    case 'd':
        return tree_delete_prompt(workspace, scratch);
    case 'R': {
        ws_set_message(workspace, "");
        ExecStatus status = tree_refresh(workspace, scratch);
        if (status == STATUS_OK && workspace->msg_log->message_len == 0) {
            ws_set_message(workspace, "tree refreshed");
        }
        return status;
    }
    default:
        return STATUS_OK;
    }
}

/**
 * dispatches a normalized key chord after escape, pending prefix, and count
 * handling have already run.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param chord normalized key chord to execute, must not be null.
 * @param count resolved repeat count, at least one.
 * @return success on completion, or an out-of-memory or open error.
 */
static ExecStatus dispatch_key_code(
    Workspace* workspace,
    Arena* scratch,
    const KeyChord* chord,
    u32 count
) {
    assert(workspace != nullptr);
    assert(chord != nullptr);
    u32 page = max_u32(tree_list_rows(workspace) / 2U, TREE_PAGE_MIN);
    switch (chord->code) {
    case KEY_DOWN:
        move_selection(workspace, count, true);
        return STATUS_OK;
    case KEY_UP:
        move_selection(workspace, count, false);
        return STATUS_OK;
    case KEY_PAGE_DOWN:
        move_selection(workspace, page, true);
        return STATUS_OK;
    case KEY_PAGE_UP:
        move_selection(workspace, page, false);
        return STATUS_OK;
    case KEY_HOME:
        ftree_set_selected(workspace->tree.model, 0U);
        tree_reveal_selected(workspace);
        return STATUS_OK;
    case KEY_END:
        select_last(workspace);
        return STATUS_OK;
    case KEY_ENTER:
        return activate(workspace, scratch, true);
    case KEY_RIGHT:
        return activate(workspace, scratch, false);
    case KEY_LEFT:
        go_left(workspace);
        return STATUS_OK;
    case KEY_CODEPOINT:
        if ((chord->mods & (KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER)) != 0) {
            return STATUS_OK;
        }
        return codepoint_key(workspace, scratch, chord->codepoint, count);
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

/**
 * handles an input event while the sidebar has keyboard focus.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param event input event to handle, must not be null.
 * @return success on completion, or an out-of-memory or open error.
 */
[[nodiscard]] ExecStatus tree_handle_key(
    Workspace* workspace,
    Arena* scratch,
    const InputEvent* event
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    if (event->kind != INPUT_EVENT_KEY) {
        return STATUS_OK;
    }
    TreeState* tree = &workspace->tree;
    KeyChord chord = keymap_chord_from_event(event);
    TreePending pending = tree->pending;
    tree->pending = TREE_PENDING_NONE;
    if (chord.code == KEY_ESC) {
        tree_leave_focus(workspace);
        return STATUS_OK;
    }
    if (pending != TREE_PENDING_NONE) {
        return handle_pending(workspace, pending, &chord);
    }
    if (take_count_digit(tree, &chord)) {
        return STATUS_OK;
    }
    u32 count = max_u32(tree->count, 1U);
    tree->count = 0;
    return dispatch_key_code(workspace, scratch, &chord, count);
}
