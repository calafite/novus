/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/input.h"
#include "ui/file_tree.h"

typedef struct Workspace Workspace;

constexpr u16 TREE_MIN_COLS = 12;
constexpr u16 TREE_AUTOHIDE_COLS = 60;
constexpr u16 TREE_MIN_ROWS = 5;
constexpr u16 TREE_WIDTH_MIN = 12;
constexpr u16 TREE_WIDTH_MAX = 80;

typedef enum : u8 {
    TREE_PENDING_NONE = 0,
    TREE_PENDING_G,
    TREE_PENDING_SPACE,
} TreePending;

/**
 * sidebar state for the file tree panel.
 *
 * visible records user intent while layout still hides the panel when the
 * terminal is too narrow. focused routes keys to the tree without moving
 * workspace focus so opened files land in the previously focused view.
 */
typedef struct {
    FileTree* model;
    ByteBuffer* op_path;
    ByteBuffer* op_label;
    u32 count;
    u32 followed;
    TreePending pending;
    bool visible;
    bool focused;
    bool stale;
} TreeState;

/**
 * initializes an empty tree state and allocates its backing model.
 *
 * @param tree target tree state to initialize, must not be null.
 * @param allocator allocator used for tree model storage.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus tree_state_init(TreeState* tree, Allocator allocator);

/**
 * releases the tree model and heap buffers owned by the tree state.
 *
 * @param tree target tree state to destroy, must not be null.
 */
void tree_state_destroy(TreeState* tree);

/**
 * returns the sidebar column width excluding its border, or zero when hidden
 * or when the terminal is too small.
 *
 * @param workspace active workspace, must not be null.
 * @return effective sidebar width in columns.
 */
u16 tree_effective_cols(const Workspace* workspace);

/**
 * returns the number of entry rows visible between the sidebar header and
 * footer.
 *
 * @param workspace active workspace, must not be null.
 * @return visible entry row count, or zero when the sidebar is hidden.
 */
u32 tree_list_rows(const Workspace* workspace);

/**
 * adjusts scroll offset so the selected entry stays within the visible list
 * rows.
 *
 * @param workspace active workspace, must not be null.
 */
void tree_reveal_selected(Workspace* workspace);

/**
 * shows the sidebar, loading the working directory on first open, and
 * optionally gives it keyboard focus.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param focus true to move keyboard focus to the sidebar.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_show(Workspace* workspace, Arena* scratch, bool focus);

/**
 * hides the sidebar, clears its focus, and relayouts the workspace.
 *
 * @param workspace active workspace, must not be null.
 */
void tree_hide(Workspace* workspace);

/**
 * toggles tree focus for the space-e shortcut, showing and focusing the tree
 * when it is hidden or unfocused.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_space_e(Workspace* workspace, Arena* scratch);

/**
 * returns keyboard focus from the sidebar to the editor and clears pending
 * key state and repeat count.
 *
 * @param workspace active workspace, must not be null.
 */
void tree_leave_focus(Workspace* workspace);

/**
 * switches the sidebar root directory, opens and focuses the sidebar when
 * space permits, and syncs the active buffer selection.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param directory target directory path, or empty for the working directory.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_set_root(Workspace* workspace, Arena* scratch, ByteSlice directory);

/**
 * refreshes the loaded tree model from disk while reporting non-OOM failures
 * as workspace errors.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_refresh(Workspace* workspace, Arena* scratch);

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
);

/**
 * focuses the tree, selects the clicked entry, and activates it like enter so
 * files open and directories toggle expansion.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param index visible entry index that was clicked.
 * @return success on completion, or an out-of-memory or open error.
 */
[[nodiscard]] ExecStatus tree_click(Workspace* workspace, Arena* scratch, u32 index);

/**
 * scrolls the entry list by the signed row delta while keeping selection
 * inside the visible range.
 *
 * @param workspace active workspace, must not be null.
 * @param rows signed row delta where negative values scroll up.
 */
void tree_scroll_rows(Workspace* workspace, i32 rows);

/**
 * refreshes a stale sidebar and reveals the focused buffer path when the
 * focused buffer changes and follow mode is enabled.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_sync(Workspace* workspace, Arena* scratch);

/**
 * executes the confirmed add or rename prompt action after closing the prompt.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_prompt_confirm(Workspace* workspace, Arena* scratch);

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
);

/**
 * returns the prompt label shown ahead of the cursor for delete confirmation.
 *
 * @param workspace active workspace, must not be null.
 * @return byte slice viewing the stored prompt label.
 */
ByteSlice tree_prompt_label(const Workspace* workspace);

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
);

/**
 * reports whether an ex command name belongs to the file tree command set.
 *
 * @param command ex command name without leading colon.
 * @return true for tree, tree-toggle, tree-focus, or tree-refresh.
 */
bool tree_is_command(ByteSlice command);
