/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/input.h"
#include "ui/file_tree.h"

#include <stdint.h>

typedef struct Workspace Workspace;

constexpr uint16_t TREE_MIN_COLS = 12;
constexpr uint16_t TREE_AUTOHIDE_COLS = 60;
constexpr uint16_t TREE_MIN_ROWS = 5;
constexpr uint16_t TREE_WIDTH_MIN = 12;
constexpr uint16_t TREE_WIDTH_MAX = 80;

typedef enum : uint8_t {
    TREE_PENDING_NONE = 0,
    TREE_PENDING_G,
    TREE_PENDING_SPACE,
} TreePending;

/*
 * The sidebar. visible says the user wants it; the layout hides it anyway while the terminal is
 * too narrow (Workspace.tree_cols is zero then) and focus returns to the editor. focused routes
 * keys to the tree instead of the focused view; ws->focus never moves, so a file opened from
 * the tree lands in the view that was focused before. op_path is the unresolved absolute path
 * a rename or delete prompt acts on, and op_label the text its prompt shows. followed is the
 * buffer last revealed; stale asks for a refresh the next time the tree is looked at.
 */
typedef struct {
    FileTree* model;
    HeapBuf op_path;
    HeapBuf op_label;
    uint32_t count;
    uint32_t followed;
    TreePending pending;
    bool visible;
    bool focused;
    bool stale;
} TreeState;

[[nodiscard]] ExecStatus tree_state_init(TreeState* tree);
void tree_state_destroy(TreeState* tree);

/* Columns of the sidebar without its border; zero while it is hidden or the terminal is small. */
uint16_t tree_effective_cols(const Workspace* ws);

/* Rows of the entry list inside the sidebar, below its header and above its footer. */
uint32_t tree_list_rows(const Workspace* ws);

/* Keeps the selected entry inside the visible list rows. */
void tree_scroll_selected_into_view(Workspace* ws);

/* Shows the sidebar, loading the working directory the first time, and optionally focuses it. */
[[nodiscard]] ExecStatus tree_show(Workspace* ws, Arena* scratch, bool focus);
void tree_hide(Workspace* ws);

/* Space e: shows, focuses, or returns focus to the editor. */
[[nodiscard]] ExecStatus tree_space_e(Workspace* ws, Arena* scratch);
void tree_leave_focus(Workspace* ws);

[[nodiscard]] ExecStatus tree_set_root(Workspace* ws, Arena* scratch, ByteSlice dir);
[[nodiscard]] ExecStatus tree_refresh(Workspace* ws, Arena* scratch);

/* Keys while the tree has focus; a prompt it opened handles its own keys. */
[[nodiscard]] ExecStatus tree_handle_key(Workspace* ws, Arena* scratch, const InputEvent* ev);

/*
 * A click on entry index: focuses the tree, selects the entry and activates it like Enter, so a
 * file opens in the focused view and a directory expands or collapses.
 */
[[nodiscard]] ExecStatus tree_click(Workspace* ws, Arena* scratch, uint32_t index);

/* Scrolls the entry list by rows (negative scrolls up); the selection stays inside the list. */
void tree_scroll_rows(Workspace* ws, int32_t rows);

/* Reveals the focused buffer's file when the focused buffer changed; refreshes a stale tree. */
[[nodiscard]] ExecStatus tree_sync(Workspace* ws, Arena* scratch);

/* The Enter key of a PROMPT_TREE_* prompt; the prompt is closed before the action runs. */
[[nodiscard]] ExecStatus tree_prompt_confirm(Workspace* ws, Arena* scratch);

/* The y/N key of the delete prompt; any other key cancels. */
[[nodiscard]] ExecStatus tree_delete_key(Workspace* ws, Arena* scratch, const InputEvent* ev);

/* The text the delete prompt shows in front of the cursor. */
ByteSlice tree_prompt_label(const Workspace* ws);

/* :tree [dir], :tree-toggle, :tree-focus and :tree-refresh. */
[[nodiscard]] ExecStatus tree_command(
    Workspace* ws,
    Arena* scratch,
    ByteSlice cmd,
    const ByteSlice* args,
    uint32_t argc
);

bool tree_is_command(ByteSlice cmd);
