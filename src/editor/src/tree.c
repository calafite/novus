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
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/ex.h"
#include "editor/feedback.h"
#include "editor/keymap.h"
#include "editor/msgbuf.h"
#include "workspace_internal.h"
#include "term/input.h"
#include "text/utf8.h"
#include "ui/file_tree.h"

#include <assert.h>

constexpr u32 TREE_DIR_MODE = 0755;
constexpr u32 TREE_FILE_MODE = 0644;
constexpr u32 TREE_DELETE_MAX_DIRS = 1U << 20;
constexpr u32 TREE_LABEL_NAME_COLS = 28;
constexpr u32 TREE_PAGE_MIN = 1;

typedef struct {
    ByteSlice comps[FTREE_MAX_DEPTH];
    u32 count;
    bool trailing_slash;
} TypedPath;

typedef struct {
    u32* ids;
    u32 count;
    BufferId dirty;
} Affected;

typedef struct {
    Allocator allocator;
    ByteBuffer* blob;
    ByteBuffer* spans;
    u32 count;
} DirList;

/**
 * lazily allocate a ByteBuffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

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
    if (workspace->cols < TREE_AUTOHIDE_COLS) {
        return 0;
    }
    if (workspace->rows < TREE_MIN_ROWS) {
        return 0;
    }
    u32 want = max_u32(workspace->options.ui.tree_width, TREE_MIN_COLS);
    return narrow_u16(min_u32(want, static_cast(u32, workspace->cols) / 2U));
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
    u32 taken = static_cast(u32, workspace->reserved_rows) + workspace->top_rows;
    if (workspace->rows > taken) {
        return static_cast(u32, workspace->rows) - taken;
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
    if (workspace->tree_cols == 0) {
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
 * returns whether dotfiles are configured to appear in the file tree.
 *
 * @param workspace active workspace, must not be null.
 * @return true when hidden entries should be listed.
 */
static bool show_all(const Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->options.ui.tree_hidden;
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
static void append_clean(MsgBuf* message, ByteSlice text) {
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
static void say(
    Workspace* workspace,
    const char* head,
    ByteSlice name,
    const char* tail,
    bool is_error
) {
    assert(workspace != nullptr);
    MsgBuf message = { 0 };
    msgbuf_append(&message, slice_from_cstr(head));
    append_clean(&message, name);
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
static ExecStatus soft_error(Workspace* workspace, ExecStatus status, const char* text) {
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
        status = ftree_set_root(workspace->tree.model, scratch, directory, show_all(workspace));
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
    ws_resize(workspace, workspace->rows, workspace->cols);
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
    ExecStatus status = ftree_refresh(workspace->tree.model, scratch, show_all(workspace));
    workspace->tree.stale = false;
    if (status != STATUS_OK) {
        return soft_error(workspace, status, "tree refresh failed");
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
            return soft_error(workspace, status, "cannot read the working directory");
        }
        loaded_now = true;
    }
    bool was_visible = workspace->tree.visible;
    workspace->tree.visible = true;
    workspace->tree.followed = 0;
    if (!was_visible) {
        relayout(workspace);
    }
    if (workspace->tree_cols == 0) {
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
        return soft_error(workspace, status, text);
    }
    workspace->tree.followed = 0;
    workspace->tree.stale = false;
    if (!workspace->tree.visible) {
        workspace->tree.visible = true;
        relayout(workspace);
    }
    if (workspace->tree_cols > 0) {
        workspace->tree.focused = true;
    }
    say(workspace, "tree root ", ftree_root(workspace->tree.model), "", false);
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
        if (status == STATUS_OK && workspace->message_len == 0) {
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
    if (!tree->visible || workspace->tree_cols == 0) {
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
    ExecStatus status = ftree_reveal(tree->model, scratch, real_path, show_all(workspace), &index);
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
    ExecStatus status = ftree_expand(tree, scratch, ftree_selected(tree), show_all(workspace));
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
        return soft_error(workspace, status, "path too deep");
    }
    workspace->message_len = 0;
    workspace->message_is_error = false;
    BufferId id = BUFFER_NULL;
    status = ws_open_file(workspace, scratch, path, &id);
    if (status != STATUS_OK) {
        const char* message = "open failed";
        if (status == STATUS_ERR_INVALID) {
            message = "not a regular file";
        }
        return soft_error(workspace, status, message);
    }
    if (!buffer_id_eq(ws_focused_view_const(workspace)->buffer, id)) {
        TRY(ws_show_opened(workspace, workspace->focus, id));
    }
    tree_leave_focus(workspace);
    if (workspace->message_len == 0 && buffer_has_stat(ws_buffer_const(workspace, id)->buf)) {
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
 * opens a tree prompt and seeds its input buffer with initial text.
 *
 * @param workspace active workspace, must not be null.
 * @param kind prompt kind to open.
 * @param text initial text to copy into the prompt.
 * @return success on completion, or an allocation error.
 */
static ExecStatus prefill_prompt(Workspace* workspace, PromptKind kind, ByteSlice text) {
    assert(workspace != nullptr);
    ExecStatus status = ex_prompt_open(workspace, kind);
    if (status == STATUS_OK && text.len > 0) {
        TRY(ensure_buf(&workspace->prompt.text, workspace->allocator));
        status = byte_buffer_append(workspace->prompt.text, text);
        workspace->prompt.cursor = narrow_u32(byte_buffer_length(workspace->prompt.text));
    }
    return status;
}

/**
 * opens the add-entry prompt prefilled with the selected directory prefix.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path construction, must not be null.
 * @return success on completion, or an allocation error.
 */
static ExecStatus add_prompt(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    ByteSlice directory = slice_empty();
    u32 selected = ftree_selected(tree);
    if (ftree_count(tree) > 0) {
        const TreeEntry* entry = ftree_entry(tree, selected);
        u32 target = selected;
        if (!entry->is_dir) {
            target = ftree_parent(tree, selected);
        }
        if (target != FTREE_NONE) {
            ExecStatus status = ftree_rel_path(tree, target, scratch, &directory);
            if (status != STATUS_OK) {
                return soft_error(workspace, status, "path too deep");
            }
        }
    }
    ByteBuffer* text = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &text));
    ExecStatus status = byte_buffer_append(text, directory);
    if (status == STATUS_OK && directory.len > 0) {
        status = byte_buffer_append(text, SLICE_LIT("/"));
    }
    if (status == STATUS_OK) {
        status = prefill_prompt(workspace, PROMPT_TREE_ADD, byte_buffer_slice(text));
    }
    byte_buffer_destroy(text);
    return status;
}

/**
 * splits a relative typed path into plain components and validates depth.
 *
 * @param text user-entered relative path text.
 * @param out parsed path components output, must not be null.
 * @return static error message on failure, or null when valid.
 */
static const char* typed_path_parse(ByteSlice text, TypedPath* out) {
    assert(out != nullptr);
    *out = (TypedPath){ 0 };
    if (text.len == 0) {
        return "empty name";
    }
    if (text.ptr[0] == '/') {
        return "the path is relative to the tree root";
    }
    out->trailing_slash = text.ptr[text.len - 1U] == '/';
    u64 offset = 0;
    while (offset < text.len) {
        u64 end = offset;
        while (end < text.len && text.ptr[end] != '/') {
            end += 1U;
        }
        if (end > offset) {
            ByteSlice component = slice_sub(text, offset, end);
            if (!ftree_name_plain(component)) {
                return "invalid name";
            }
            if (out->count + 1U >= FTREE_MAX_DEPTH) {
                return "path too deep";
            }
            out->comps[out->count] = component;
            out->count += 1U;
        }
        offset = end + 1U;
    }
    if (out->count == 0) {
        return "empty name";
    }
    return nullptr;
}

/**
 * joins the root slice with the first upto components of a parsed relative
 * path inside scratch memory.
 *
 * @param scratch scratch arena for path bytes, must not be null.
 * @param root absolute root path slice.
 * @param path parsed relative path components, must not be null.
 * @param upto number of path components to append.
 * @param out resulting joined path slice, must not be null.
 * @return success on completion, or an allocation error.
 */
static ExecStatus join_typed(
    Arena* scratch,
    ByteSlice root,
    const TypedPath* path,
    u32 upto,
    ByteSlice* out
) {
    assert(scratch != nullptr);
    assert(path != nullptr);
    assert(out != nullptr);
    ByteSlice current = root;
    for (u32 index = 0; index < upto; index += 1U) {
        u64 total = current.len + 1U + path->comps[index].len;
        void* raw = nullptr;
        TRY(arena_alloc(scratch, total, 1, &raw));
        u8* dest = raw;
        core_memcpy(dest, current.ptr, current.len);
        u64 offset = current.len;
        if (offset == 0 || dest[offset - 1U] != '/') {
            dest[offset] = '/';
            offset += 1U;
        }
        core_memcpy(dest + offset, path->comps[index].ptr, path->comps[index].len);
        current = slice_from_parts(dest, offset + path->comps[index].len);
    }
    *out = current;
    return STATUS_OK;
}

/**
 * creates any missing parent directories needed for a typed relative path.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @param path parsed relative path whose parents are ensured, must not be null.
 * @param out_ok set to true when all parents exist as directories.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus make_parents(
    Workspace* workspace,
    Arena* scratch,
    const TypedPath* path,
    bool* out_ok
) {
    assert(workspace != nullptr);
    assert(path != nullptr);
    assert(out_ok != nullptr);
    ByteSlice root = ftree_root(workspace->tree.model);
    *out_ok = false;
    for (u32 index = 1; index < path->count; index += 1U) {
        ByteSlice directory = slice_empty();
        ExecStatus status = join_typed(scratch, root, path, index, &directory);
        FsKind kind = FS_KIND_NONE;
        if (status == STATUS_OK) {
            status = fs_path_kind(scratch, directory, &kind);
        }
        if (status != STATUS_OK) {
            return soft_error(workspace, status, "cannot inspect path");
        }
        if (kind == FS_KIND_NONE) {
            status = fs_mkdir(scratch, directory, TREE_DIR_MODE);
            if (status != STATUS_OK) {
                return soft_error(workspace, status, "cannot create directory");
            }
        } else if (kind == FS_KIND_FILE || kind == FS_KIND_OTHER) {
            say(workspace, "not a directory: ", path->comps[index - 1U], "", true);
            return STATUS_OK;
        }
    }
    *out_ok = true;
    return STATUS_OK;
}

/**
 * reveals an absolute path inside the tree model and scrolls it into view.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param abs_path absolute path to select.
 */
static void reselect(Workspace* workspace, Arena* scratch, ByteSlice abs_path) {
    assert(workspace != nullptr);
    u32 index = 0;
    ExecStatus status =
        ftree_reveal(workspace->tree.model, scratch, abs_path, show_all(workspace), &index);
    if (status == STATUS_OK) {
        ftree_set_selected(workspace->tree.model, index);
        tree_reveal_selected(workspace);
    }
}

/**
 * creates the requested file or directory after validating the typed path and
 * ensuring parent directories exist.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @param text relative path submitted from the add prompt.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus add_confirm(Workspace* workspace, Arena* scratch, ByteSlice text) {
    assert(workspace != nullptr);
    TypedPath path = { 0 };
    const char* error = typed_path_parse(text, &path);
    if (error != nullptr) {
        ws_set_error(workspace, error);
        return STATUS_OK;
    }
    bool parents_ok = false;
    TRY(make_parents(workspace, scratch, &path, &parents_ok));
    if (!parents_ok) {
        return STATUS_OK;
    }
    ByteSlice abs_path = slice_empty();
    TRY(join_typed(scratch, ftree_root(workspace->tree.model), &path, path.count, &abs_path));
    ExecStatus status = STATUS_OK;
    if (path.trailing_slash) {
        status = fs_mkdir(scratch, abs_path, TREE_DIR_MODE);
    } else {
        status = fs_create_file(scratch, abs_path, TREE_FILE_MODE);
    }
    if (status != STATUS_OK) {
        if (status == STATUS_ERR_CONFLICT) {
            say(workspace, "already exists: ", path.comps[path.count - 1U], "", true);
            return STATUS_OK;
        }
        return soft_error(workspace, status, "cannot create it");
    }
    status = tree_refresh(workspace, scratch);
    if (status == STATUS_OK) {
        reselect(workspace, scratch, abs_path);
        const char* prefix = "created ";
        if (path.trailing_slash) {
            prefix = "created directory ";
        }
        say(workspace, prefix, text, "", false);
    }
    return status;
}

/**
 * tests whether candidate lies strictly beneath parent on a slash boundary.
 *
 * @param candidate path slice to test.
 * @param parent directory path slice acting as ancestor.
 * @return true when candidate is nested inside parent.
 */
static bool is_subdir_of(ByteSlice candidate, ByteSlice parent) {
    if (candidate.len <= parent.len) {
        return false;
    }
    if (!slice_starts_with(candidate, parent)) {
        return false;
    }
    return candidate.ptr[parent.len] == '/';
}

/**
 * resolves an entry path by canonicalizing its parent directory while keeping
 * the entry basename unchanged.
 *
 * @param allocator allocator used for temporary path resolution buffer.
 * @param scratch scratch arena for the joined output, must not be null.
 * @param abs_path absolute path whose parent should be resolved.
 * @param out resolved path output slice, must not be null.
 * @return success on completion, or a filesystem or allocation error.
 */
static ExecStatus entry_real_path(
    Allocator allocator,
    Arena* scratch,
    ByteSlice abs_path,
    ByteSlice* out
) {
    assert(scratch != nullptr);
    assert(out != nullptr);
    u64 slash = 0;
    for (u64 index = 0; index < abs_path.len; index += 1U) {
        if (abs_path.ptr[index] == '/') {
            slash = index;
        }
    }
    ByteSlice parent = SLICE_LIT("/");
    if (slash != 0) {
        parent = slice_take(abs_path, slash);
    }
    ByteSlice name = slice_drop(abs_path, slash + 1U);
    ByteBuffer* real = nullptr;
    TRY(byte_buffer_create(allocator, 0, &real));
    ExecStatus status = fs_resolve_path(scratch, parent, real);
    if (status == STATUS_OK) {
        ByteSlice real_slice = byte_buffer_slice(real);
        u64 extra_slash = 0U;
        if (real_slice.len > 0 && real_slice.ptr[real_slice.len - 1U] != '/') {
            extra_slash = 1U;
        }
        u64 total = real_slice.len + extra_slash + name.len;
        void* raw = nullptr;
        status = arena_alloc(scratch, total, 1, &raw);
        if (status == STATUS_OK) {
            u8* dest = raw;
            core_memcpy(dest, real_slice.ptr, real_slice.len);
            if (extra_slash != 0U) {
                dest[real_slice.len] = '/';
            }
            core_memcpy(dest + real_slice.len + extra_slash, name.ptr, name.len);
            *out = slice_from_parts(dest, total);
        }
    }
    byte_buffer_destroy(real);
    return status;
}

/**
 * tests whether an open buffer maps to the target file or lies inside the
 * target directory.
 *
 * @param slot buffer slot to check, must not be null.
 * @param real resolved target path.
 * @param is_dir true when the target is a directory.
 * @return true when the buffer is affected by operations on the target.
 */
static bool buffer_covered(const BufferSlot* slot, ByteSlice real, bool is_dir) {
    assert(slot != nullptr);
    ByteSlice have = byte_buffer_slice(slot->real_path);
    if (have.len == 0) {
        return false;
    }
    if (!is_dir) {
        return slice_eq(have, real);
    }
    return is_subdir_of(have, real);
}

/**
 * gathers IDs of all open buffers covered by a target path and notes whether
 * any covered buffer has unsaved state.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for the ID array, must not be null.
 * @param real resolved path of the file or directory target.
 * @param is_dir true when the target is a directory.
 * @param out affected buffer summary output, must not be null.
 * @return success on completion, or an allocation error.
 */
static ExecStatus collect_affected(
    const Workspace* workspace,
    Arena* scratch,
    ByteSlice real,
    bool is_dir,
    Affected* out
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    assert(out != nullptr);
    *out = (Affected){ 0 };
    u32 total = ws_buffer_count(workspace);
    void* raw = nullptr;
    TRY(arena_alloc(scratch, static_cast(u64, total) * 4U + 4U, 4, &raw));
    out->ids = raw;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        if (!buffer_covered(slot, real, is_dir)) {
            continue;
        }
        out->ids[out->count] = id.raw;
        out->count += 1U;
        if (slot->group_open || ws_buffer_dirty(workspace, id)) {
            out->dirty = id;
        }
    }
    return STATUS_OK;
}

/**
 * reports an error naming the buffer that blocks a rename or delete because
 * it has unsaved changes.
 *
 * @param workspace active workspace, must not be null.
 * @param id buffer identifier with unsaved changes.
 */
static void say_unsaved(Workspace* workspace, BufferId id) {
    assert(workspace != nullptr);
    const BufferSlot* slot = ws_buffer_const(workspace, id);
    say(workspace, "unsaved changes in ", buffer_file_path(slot->buf), ": save or close it first",
        true);
}

/**
 * resolves both absolute and tree-relative paths for an entry index.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path strings, must not be null.
 * @param index entry index within the tree model.
 * @param out_abs absolute path output, must not be null.
 * @param out_rel root-relative path output, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus entry_target(
    Workspace* workspace,
    Arena* scratch,
    u32 index,
    ByteSlice* out_abs,
    ByteSlice* out_rel
) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    ExecStatus status = ftree_path(tree, index, scratch, out_abs);
    if (status == STATUS_OK) {
        status = ftree_rel_path(tree, index, scratch, out_rel);
    }
    if (status == STATUS_OK) {
        return status;
    }
    return soft_error(workspace, status, "path too deep");
}

/**
 * verifies that every slash-delimited segment of a relative path is a plain
 * name safe to prefill in the rename prompt.
 *
 * @param rel tree-relative path slice.
 * @return true when all path components are plain names.
 */
static bool rel_is_plain(ByteSlice rel) {
    u64 offset = 0;
    while (offset < rel.len) {
        u64 end = offset;
        while (end < rel.len && rel.ptr[end] != '/') {
            end += 1U;
        }
        if (!ftree_name_plain(slice_sub(rel, offset, end))) {
            return false;
        }
        offset = end + 1U;
    }
    return true;
}

/**
 * stores the absolute target path used by a pending rename or delete prompt.
 *
 * @param workspace active workspace, must not be null.
 * @param abs_path unresolved absolute target path.
 * @return success on completion, or an allocation error.
 */
static ExecStatus remember_target(Workspace* workspace, ByteSlice abs_path) {
    assert(workspace != nullptr);
    TRY(ensure_buf(&workspace->tree.op_path, workspace->allocator));
    byte_buffer_clear(workspace->tree.op_path);
    return byte_buffer_append(workspace->tree.op_path, abs_path);
}

/**
 * validates the selected entry and opens the rename prompt prefilled with its
 * relative path.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus rename_prompt(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    if (ftree_count(tree) == 0) {
        return STATUS_OK;
    }
    u32 selected = ftree_selected(tree);
    ByteSlice abs_path = slice_empty();
    ByteSlice rel = slice_empty();
    TRY(entry_target(workspace, scratch, selected, &abs_path, &rel));
    if (rel.len == 0) {
        return STATUS_OK;
    }
    if (!rel_is_plain(rel)) {
        ws_set_error(workspace, "this name cannot be edited here");
        return STATUS_OK;
    }
    bool is_dir = ftree_entry(tree, selected)->is_dir;
    ByteSlice real = slice_empty();
    Affected affected = { 0 };
    ExecStatus status = entry_real_path(workspace->allocator, scratch, abs_path, &real);
    if (status == STATUS_OK) {
        status = collect_affected(workspace, scratch, real, is_dir, &affected);
    }
    if (status != STATUS_OK) {
        return soft_error(workspace, status, "cannot inspect path");
    }
    if (!buffer_id_is_null(affected.dirty)) {
        say_unsaved(workspace, affected.dirty);
        return STATUS_OK;
    }
    status = remember_target(workspace, abs_path);
    if (status == STATUS_OK) {
        status = prefill_prompt(workspace, PROMPT_TREE_RENAME, rel);
    }
    return status;
}

/**
 * updates paths of open buffers affected by a rename from old_real to new_abs.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for rewritten buffer paths, must not be null.
 * @param affected open buffers covered by the renamed path, must not be null.
 * @param old_real resolved path before the rename.
 * @param new_abs target absolute path after the rename.
 * @return success on completion, or an allocation error.
 */
static ExecStatus rename_update_buffers(
    Workspace* workspace,
    Arena* scratch,
    const Affected* affected,
    ByteSlice old_real,
    ByteSlice new_abs
) {
    assert(workspace != nullptr);
    assert(affected != nullptr);
    for (u32 index = 0; index < affected->count; index += 1U) {
        BufferId id = { .raw = affected->ids[index] };
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        ByteSlice have = byte_buffer_slice(slot->real_path);
        ByteSlice suffix = slice_drop(have, old_real.len);
        u64 total = new_abs.len + suffix.len;
        void* raw = nullptr;
        TRY(arena_alloc(scratch, total + 1U, 1, &raw));
        u8* dest = raw;
        core_memcpy(dest, new_abs.ptr, new_abs.len);
        core_memcpy(dest + new_abs.len, suffix.ptr, suffix.len);
        ByteSlice moved = slice_from_parts(dest, total);
        TRY(ws_buffer_moved(workspace, id, scratch, moved));
    }
    return STATUS_OK;
}

/**
 * performs a confirmed rename after revalidating the source path, affected
 * buffers, and destination parent directories.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @param text new relative path submitted from the rename prompt.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus rename_confirm(Workspace* workspace, Arena* scratch, ByteSlice text) {
    assert(workspace != nullptr);
    ByteSlice old_abs = slice_empty();
    TRY(arena_copy_slice(scratch, byte_buffer_slice(workspace->tree.op_path), &old_abs));
    TypedPath path = { 0 };
    const char* error = typed_path_parse(text, &path);
    if (error != nullptr) {
        ws_set_error(workspace, error);
        return STATUS_OK;
    }
    ByteSlice new_abs = slice_empty();
    TRY(join_typed(scratch, ftree_root(workspace->tree.model), &path, path.count, &new_abs));
    if (slice_eq(new_abs, old_abs)) {
        ws_set_message(workspace, "name unchanged");
        return STATUS_OK;
    }
    if (is_subdir_of(new_abs, old_abs)) {
        ws_set_error(workspace, "cannot move a directory into itself");
        return STATUS_OK;
    }
    FsKind kind = FS_KIND_NONE;
    ExecStatus status = fs_path_kind(scratch, old_abs, &kind);
    if (status != STATUS_OK || kind == FS_KIND_NONE) {
        return soft_error(workspace, status, "it no longer exists: refresh the tree with R");
    }
    ByteSlice old_real = slice_empty();
    Affected affected = { 0 };
    status = entry_real_path(workspace->allocator, scratch, old_abs, &old_real);
    if (status == STATUS_OK) {
        status = collect_affected(workspace, scratch, old_real, kind == FS_KIND_DIR, &affected);
    }
    if (status != STATUS_OK) {
        return soft_error(workspace, status, "cannot inspect path");
    }
    if (!buffer_id_is_null(affected.dirty)) {
        say_unsaved(workspace, affected.dirty);
        return STATUS_OK;
    }
    bool parents_ok = false;
    TRY(make_parents(workspace, scratch, &path, &parents_ok));
    if (!parents_ok) {
        return STATUS_OK;
    }
    status = fs_rename(scratch, old_abs, new_abs);
    if (status != STATUS_OK) {
        if (status == STATUS_ERR_CONFLICT) {
            say(workspace, "already exists: ", path.comps[path.count - 1U], "", true);
            return STATUS_OK;
        }
        return soft_error(workspace, status, "rename failed");
    }
    TRY(rename_update_buffers(workspace, scratch, &affected, old_real, new_abs));
    status = tree_refresh(workspace, scratch);
    if (status == STATUS_OK) {
        reselect(workspace, scratch, new_abs);
        say(workspace, "renamed to ", text, "", false);
    }
    return status;
}

/**
 * appends a truncated, ASCII-sanitized entry name to the delete confirmation
 * prompt label.
 *
 * @param label destination prompt label buffer, must not be null.
 * @param name raw entry name bytes.
 */
static void append_label_name(MsgBuf* label, ByteSlice name) {
    assert(label != nullptr);
    u64 shown = min_u64(name.len, TREE_LABEL_NAME_COLS);
    for (u64 index = 0; index < shown; index += 1U) {
        u8 byte = name.ptr[index];
        u8 plain = static_cast(u8, '?');
        if (byte >= 0x20U && byte < 0x7FU) {
            plain = byte;
        }
        msgbuf_append(label, slice_from_parts(&plain, 1));
    }
    if (shown < name.len) {
        msgbuf_append(label, SLICE_LIT("..."));
    }
}

/**
 * validates the selected entry, builds its confirmation label, and opens the
 * delete prompt.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus delete_prompt(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    if (ftree_count(tree) == 0) {
        return STATUS_OK;
    }
    u32 selected = ftree_selected(tree);
    ByteSlice abs_path = slice_empty();
    ByteSlice rel = slice_empty();
    TRY(entry_target(workspace, scratch, selected, &abs_path, &rel));
    if (rel.len == 0) {
        return STATUS_OK;
    }
    const TreeEntry* entry = ftree_entry(tree, selected);
    ByteSlice real = slice_empty();
    Affected affected = { 0 };
    ExecStatus status = entry_real_path(workspace->allocator, scratch, abs_path, &real);
    if (status == STATUS_OK) {
        status = collect_affected(workspace, scratch, real, entry->is_dir, &affected);
    }
    if (status != STATUS_OK) {
        return soft_error(workspace, status, "cannot inspect path");
    }
    if (!buffer_id_is_null(affected.dirty)) {
        say_unsaved(workspace, affected.dirty);
        return STATUS_OK;
    }
    ByteSlice name = ftree_name(tree, entry);
    TRY(ensure_buf(&workspace->tree.op_label, workspace->allocator));
    byte_buffer_clear(workspace->tree.op_label);
    MsgBuf label = { 0 };
    ByteSlice verb = SLICE_LIT("delete ");
    if (entry->is_dir) {
        verb = SLICE_LIT("delete dir ");
    }
    msgbuf_append(&label, verb);
    append_label_name(&label, name);
    msgbuf_append(&label, SLICE_LIT("? [y/N]:"));
    status = byte_buffer_append(workspace->tree.op_label, slice_from_parts(label.data, label.len));
    if (status == STATUS_OK) {
        status = remember_target(workspace, abs_path);
    }
    if (status == STATUS_OK) {
        status = ex_prompt_open(workspace, PROMPT_TREE_DELETE);
    }
    return status;
}

/**
 * appends a directory path to the breadth-first deletion queue.
 *
 * @param list directory queue to append to, must not be null.
 * @param path absolute directory path slice.
 * @return success on completion, overflow past limit, or allocation error.
 */
static ExecStatus dir_list_push(DirList* list, ByteSlice path) {
    assert(list != nullptr);
    if (list->count >= TREE_DELETE_MAX_DIRS) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(ensure_buf(&list->blob, list->allocator));
    TRY(ensure_buf(&list->spans, list->allocator));
    ByteSpan span = { .off = byte_buffer_length(list->blob), .len = path.len };
    ExecStatus status = byte_buffer_append(list->blob, path);
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            list->spans, slice_from_parts(reinterpret_cast(const u8*, &span), sizeof(span))
        );
    }
    if (status == STATUS_OK) {
        list->count += 1U;
    }
    return status;
}

/**
 * returns the stored directory path at the given queue index.
 *
 * @param list directory queue to inspect, must not be null.
 * @param index zero-based index within list.
 * @return byte slice referencing the stored path.
 */
static ByteSlice dir_list_at(const DirList* list, u32 index) {
    assert(list != nullptr);
    ByteSpan span = { 0 };
    u64 offset = static_cast(u64, index) * static_cast(u64, sizeof(span));
    core_memcpy(&span, byte_buffer_data(list->spans) + offset, static_cast(u64, sizeof(span)));
    if (span.len == 0) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(list->blob) + span.off, span.len);
}

/**
 * scans one queued directory, unlinking non-directory entries and queueing
 * subdirectories for traversal.
 *
 * @param dirs directory queue holding pending directories, must not be null.
 * @param index index of the directory to scan.
 * @param scratch scratch arena for temporary path joins, must not be null.
 * @param removed incremented for each removed item, must not be null.
 * @return success on completion, or a filesystem or allocation error.
 */
static ExecStatus remove_children(DirList* dirs, u32 index, Arena* scratch, u64* removed) {
    assert(dirs != nullptr);
    assert(scratch != nullptr);
    assert(removed != nullptr);
    ByteSlice directory = dir_list_at(dirs, index);
    ByteBuffer* names = nullptr;
    ByteBuffer* entries = nullptr;
    ByteSlice dir_copy = slice_empty();
    ExecStatus status = byte_buffer_create(dirs->allocator, 0, &names);
    if (status == STATUS_OK) {
        status = byte_buffer_create(dirs->allocator, 0, &entries);
    }
    if (status == STATUS_OK) {
        status = arena_copy_slice(scratch, directory, &dir_copy);
    }
    if (status == STATUS_OK) {
        status = fs_list_dir(scratch, dir_copy, names, entries);
    }
    u64 found = byte_buffer_length(entries) / static_cast(u64, sizeof(FsDirEntry));
    const FsDirEntry* ents = reinterpret_cast(
        const FsDirEntry*, reinterpret_cast(const void*, byte_buffer_data(entries))
    );
    const u8* name_bytes = byte_buffer_data(names);
    for (u64 entry_idx = 0; status == STATUS_OK && entry_idx < found; entry_idx += 1U) {
        ArenaMark mark = arena_mark(scratch);
        ByteSlice name =
            slice_from_parts(name_bytes + ents[entry_idx].name_off, ents[entry_idx].name_len);
        u64 total = dir_copy.len + 1U + name.len;
        void* raw = nullptr;
        status = arena_alloc(scratch, total, 1, &raw);
        FsKind kind = FS_KIND_NONE;
        ByteSlice child = slice_empty();
        if (status == STATUS_OK) {
            u8* dest = raw;
            core_memcpy(dest, dir_copy.ptr, dir_copy.len);
            dest[dir_copy.len] = '/';
            core_memcpy(dest + dir_copy.len + 1U, name.ptr, name.len);
            child = slice_from_parts(dest, total);
            status = fs_path_kind(scratch, child, &kind);
        }
        if (status == STATUS_OK && kind == FS_KIND_DIR) {
            status = dir_list_push(dirs, child);
        } else if (status == STATUS_OK && kind != FS_KIND_NONE) {
            status = fs_unlink(scratch, child);
            if (status == STATUS_OK) {
                *removed += 1U;
            }
        }
        arena_rewind(scratch, mark);
    }
    byte_buffer_destroy(names);
    byte_buffer_destroy(entries);
    return status;
}

/**
 * recursively deletes a directory tree by listing directories breadth-first
 * and removing them in reverse order so children go before parents.
 *
 * @param scratch scratch arena for traversal work, must not be null.
 * @param root absolute directory path to delete.
 * @param removed incremented for each removed item, must not be null.
 * @return success on completion, or a filesystem or allocation error.
 */
static ExecStatus remove_tree(Allocator allocator, Arena* scratch, ByteSlice root, u64* removed) {
    assert(scratch != nullptr);
    assert(removed != nullptr);
    DirList dirs = { .allocator = allocator };
    ExecStatus status = dir_list_push(&dirs, root);
    for (u32 next = 0; status == STATUS_OK && next < dirs.count; next += 1U) {
        status = remove_children(&dirs, next, scratch, removed);
    }
    for (u32 index = dirs.count; status == STATUS_OK && index > 0; index -= 1U) {
        ArenaMark mark = arena_mark(scratch);
        ByteSlice directory = slice_empty();
        status = arena_copy_slice(scratch, dir_list_at(&dirs, index - 1U), &directory);
        if (status == STATUS_OK) {
            status = fs_rmdir(scratch, directory);
        }
        if (status == STATUS_OK) {
            *removed += 1U;
        }
        arena_rewind(scratch, mark);
    }
    byte_buffer_destroy(dirs.blob);
    byte_buffer_destroy(dirs.spans);
    return status;
}

/**
 * publishes the summary message after deleting a file or directory tree.
 *
 * @param workspace active workspace, must not be null.
 * @param abs_path absolute path of the deleted item.
 * @param is_dir true when a directory tree was removed.
 * @param removed number of files and directories deleted.
 */
static void publish_deleted_message(
    Workspace* workspace,
    ByteSlice abs_path,
    bool is_dir,
    u64 removed
) {
    assert(workspace != nullptr);
    MsgBuf message = { 0 };
    msgbuf_append(&message, SLICE_LIT("deleted "));
    u64 base = 0;
    for (u64 index = 0; index < abs_path.len; index += 1U) {
        if (abs_path.ptr[index] == '/') {
            base = index + 1U;
        }
    }
    append_clean(&message, slice_drop(abs_path, base));
    if (is_dir) {
        msgbuf_append(&message, SLICE_LIT("/ ("));
        msgbuf_append_u64(&message, removed);
        msgbuf_append(&message, SLICE_LIT(" items)"));
    }
    msgbuf_publish(workspace, &message);
}

/**
 * deletes the remembered target path, closes any affected clean buffers, and
 * refreshes the tree model.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for traversal and refresh, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus delete_confirm(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    ByteSlice abs_path = slice_empty();
    TRY(arena_copy_slice(scratch, byte_buffer_slice(workspace->tree.op_path), &abs_path));
    FsKind kind = FS_KIND_NONE;
    ExecStatus status = fs_path_kind(scratch, abs_path, &kind);
    if (status != STATUS_OK || kind == FS_KIND_NONE) {
        return soft_error(workspace, status, "it no longer exists: refresh the tree with R");
    }
    ByteSlice real = slice_empty();
    Affected affected = { 0 };
    status = entry_real_path(workspace->allocator, scratch, abs_path, &real);
    if (status == STATUS_OK) {
        status = collect_affected(workspace, scratch, real, kind == FS_KIND_DIR, &affected);
    }
    if (status != STATUS_OK) {
        return soft_error(workspace, status, "cannot inspect path");
    }
    if (!buffer_id_is_null(affected.dirty)) {
        say_unsaved(workspace, affected.dirty);
        return STATUS_OK;
    }
    u64 removed = 0;
    if (kind == FS_KIND_DIR) {
        status = remove_tree(workspace->allocator, scratch, abs_path, &removed);
    } else {
        status = fs_unlink(scratch, abs_path);
        if (status == STATUS_OK) {
            removed += 1U;
        }
    }
    for (u32 index = 0; index < affected.count; index += 1U) {
        ExecStatus close_status =
            ws_close_buffer(workspace, (BufferId){ .raw = affected.ids[index] }, false);
        if (close_status == STATUS_ERR_OOM) {
            return close_status;
        }
    }
    TRY(tree_refresh(workspace, scratch));
    if (status != STATUS_OK) {
        return soft_error(workspace, status, "delete failed part way: refresh with R");
    }
    publish_deleted_message(workspace, abs_path, kind == FS_KIND_DIR, removed);
    return STATUS_OK;
}

/**
 * executes the confirmed add or rename prompt action after closing the prompt.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_prompt_confirm(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    PromptKind kind = workspace->prompt.kind;
    ByteSlice text = slice_empty();
    TRY(arena_copy_slice(scratch, byte_buffer_slice(workspace->prompt.text), &text));
    ex_prompt_close(workspace);
    switch (kind) {
    case PROMPT_TREE_ADD:
        return add_confirm(workspace, scratch, text);
    case PROMPT_TREE_RENAME:
        return rename_confirm(workspace, scratch, text);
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

/**
 * handles the confirmation key for the delete prompt, deleting on y or Y and
 * cancelling on any other key.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param event key event received while the delete prompt is open.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_delete_key(
    Workspace* workspace,
    Arena* scratch,
    const InputEvent* event
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(event->kind == INPUT_EVENT_KEY);
    KeyChord chord = keymap_chord_from_event(event);
    ex_prompt_close(workspace);
    if (is_char(&chord, 'y') || is_char(&chord, 'Y')) {
        return delete_confirm(workspace, scratch);
    }
    ws_set_message(workspace, "delete cancelled");
    return STATUS_OK;
}

/**
 * returns the prompt label shown ahead of the cursor for delete confirmation.
 *
 * @param workspace active workspace, must not be null.
 * @return byte slice viewing the stored prompt label.
 */
ByteSlice tree_prompt_label(const Workspace* workspace) {
    assert(workspace != nullptr);
    return byte_buffer_slice(workspace->tree.op_label);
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
        return add_prompt(workspace, scratch);
    case 'r':
        return rename_prompt(workspace, scratch);
    case 'd':
        return delete_prompt(workspace, scratch);
    case 'R': {
        ws_set_message(workspace, "");
        ExecStatus status = tree_refresh(workspace, scratch);
        if (status == STATUS_OK && workspace->message_len == 0) {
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
