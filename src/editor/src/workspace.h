/*
 * author: Walter Linhares
 * created: 2026-10-24
 * modified: 2027-01-01
 */
#pragma once

#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "syntax/lex.h"
#include "term/layout.h"
#include "text/width.h"
#include "ui/ui_options.h"

constexpr u32 EDITOR_MESSAGE_CAP = 8192;
constexpr u32 EDITOR_MSG_HISTORY_CAP = 64;
constexpr u32 EDITOR_PENDING_CAP = 16;
constexpr u32 EDITOR_COUNT_MAX = 100000;
constexpr u64 EDITOR_IDLE_COMMIT_NS = 1000000000ULL;

constexpr u64 JOB_BYTES_UNLIMITED = UINT64_MAX;

constexpr u16 WS_MIN_VIEW_COLS = 4;
constexpr u16 WS_MIN_VIEW_ROWS = 2;
constexpr u32 WS_RATIO_DEN = 65536;
constexpr u16 WS_RATIO_HALF = 32768;

constexpr u32 PROMPT_HIST_CAP = 32;

typedef struct Workspace Workspace;
typedef struct WsBus WsBus;
typedef struct CommandRegistry CommandRegistry;
typedef struct OverlayStack OverlayStack;
typedef struct BufferSlot BufferSlot;
typedef struct View View;
typedef struct SplitNode SplitNode;
typedef struct SearchJob SearchJob;
typedef struct StructJob StructJob;
typedef struct CommandPrompt CommandPrompt;
typedef struct FilterTarget FilterTarget;
typedef struct Lsp Lsp;

typedef enum : u8 {
    MODE_NORMAL = 0,
    MODE_SELECT,
    MODE_INSERT,
    MODE_COMMAND,
    MODE_PICKER,
} EditorMode;

typedef enum : u8 {
    PENDING_NONE = 0,
    PENDING_GOTO,
    PENDING_MATCH,
    PENDING_SPACE,
    PENDING_WINDOW,
    PENDING_NEXT,
    PENDING_PREV,
    PENDING_GIT,
    PENDING_FIND_NEXT,
    PENDING_TILL_NEXT,
    PENDING_FIND_PREV,
    PENDING_TILL_PREV,
    PENDING_REPLACE,
    PENDING_REGISTER,
    PENDING_TEXTOBJ_INSIDE,
    PENDING_TEXTOBJ_AROUND,
    PENDING_SURROUND_ADD,
    PENDING_SURROUND_DELETE,
    PENDING_SURROUND_REPLACE_FROM,
    PENDING_SURROUND_REPLACE_TO,
} PendingKind;

typedef struct {
    u32 raw;
} BufferId;

typedef struct {
    u32 raw;
} ViewId;

typedef struct {
    u32 raw;
} SplitId;

constexpr BufferId BUFFER_NULL = { .raw = 0 };
constexpr ViewId VIEW_NULL = { .raw = 0 };
constexpr SplitId SPLIT_NULL = { .raw = 0 };

/**
 * compare two buffer identifiers for equality.
 *
 * @param left first buffer identifier.
 * @param right second buffer identifier.
 * @return true when both identifiers have the same raw value.
 */
static inline bool buffer_id_eq(BufferId left, BufferId right) {
    return left.raw == right.raw;
}

/**
 * compare two view identifiers for equality.
 *
 * @param left first view identifier.
 * @param right second view identifier.
 * @return true when both identifiers have the same raw value.
 */
static inline bool view_id_eq(ViewId left, ViewId right) {
    return left.raw == right.raw;
}

/**
 * compare two split identifiers for equality.
 *
 * @param left first split identifier.
 * @param right second split identifier.
 * @return true when both identifiers have the same raw value.
 */
static inline bool split_id_eq(SplitId left, SplitId right) {
    return left.raw == right.raw;
}

/**
 * report whether a buffer identifier is null.
 *
 * @param id buffer identifier to inspect.
 * @return true when the raw identifier is zero.
 */
static inline bool buffer_id_is_null(BufferId id) {
    return id.raw == 0;
}

/**
 * report whether a view identifier is null.
 *
 * @param id view identifier to inspect.
 * @return true when the raw identifier is zero.
 */
static inline bool view_id_is_null(ViewId id) {
    return id.raw == 0;
}

/**
 * report whether a split identifier is null.
 *
 * @param id split identifier to inspect.
 * @return true when the raw identifier is zero.
 */
static inline bool split_id_is_null(SplitId id) {
    return id.raw == 0;
}

typedef enum : u8 {
    SPLIT_LEAF = 0,
    SPLIT_VERTICAL,
    SPLIT_HORIZONTAL,
} SplitKind;

typedef enum : u8 {
    FOCUS_LEFT = 0,
    FOCUS_DOWN,
    FOCUS_UP,
    FOCUS_RIGHT,
} FocusDir;

typedef struct {
    LayoutConfig layout;
    UiOptions ui;
    u32 undo_limit;
    u32 filter_jobs;
    u32 completion_delay_ms;
    u32 completion_min_chars;
    bool expandtab;
    bool tabstop_overridden;
    bool expandtab_overridden;
    bool rc_loading;
    bool tabstop_from_rc;
    bool expandtab_from_rc;
    bool auto_pairs;
    bool auto_completion;
    bool width_mode_overridden;
} WsOptions;

typedef struct {
    const ByteSlice* paths;
    u32 count;
    u16 rows;
    u16 cols;
} WsOpenSpec;

typedef enum : u8 {
    PROMPT_COMMAND = 0,
    PROMPT_SEARCH_FWD,
    PROMPT_SEARCH_BWD,
    PROMPT_SELECT,
    PROMPT_SPLIT,
    PROMPT_KEEP,
    PROMPT_REMOVE,
    PROMPT_PIPE,
    PROMPT_INSERT_OUTPUT,
    PROMPT_APPEND_OUTPUT,
    PROMPT_RENAME,
    PROMPT_TREE_ADD,
    PROMPT_TREE_RENAME,
    PROMPT_TREE_DELETE,
} PromptKind;

/**
 * report whether a prompt kind executes a shell filter command.
 *
 * @param kind prompt kind to classify.
 * @return true for pipe, insert-output, and append-output prompts.
 */
static inline bool prompt_kind_is_filter(PromptKind kind) {
    switch (kind) {
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
        return true;
    case PROMPT_RENAME:
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
    case PROMPT_COMMAND:
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
        return false;
    }
    return false;
}

/**
 * report whether a prompt kind stores plain text without selection restore state.
 *
 * @param kind prompt kind to classify.
 * @return true for filter, rename, and file tree prompts.
 */
static inline bool prompt_kind_is_text(PromptKind kind) {
    switch (kind) {
    case PROMPT_RENAME:
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
        return true;
    case PROMPT_COMMAND:
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
        return false;
    }
    return false;
}

typedef enum : u8 {
    PROMPT_HIST_COMMAND = 0,
    PROMPT_HIST_SEARCH,
    PROMPT_HIST_FILTER,
    PROMPT_HIST_COUNT,
} PromptHistKind;

typedef enum : u8 {
    JOB_NONE = 0,
    JOB_SEARCH,
    JOB_STRUCTURAL,
} JobKind;

typedef enum : u8 {
    SEARCH_PREVIEW = 0,
    SEARCH_CONFIRM,
    SEARCH_REPEAT,
} SearchPurpose;

typedef enum : u8 {
    STRUCT_SELECT = 0,
    STRUCT_SPLIT,
    STRUCT_KEEP,
    STRUCT_REMOVE,
    STRUCT_SUBSTITUTE,
} StructOp;

typedef enum : u8 {
    STRUCT_PREVIEW = 0,
    STRUCT_CONFIRM,
} StructPurpose;

typedef enum : u8 {
    FILTER_IDLE = 0,
    FILTER_RUNNING,
    FILTER_READY,
} FilterPhase;

typedef enum : u8 {
    FILTER_PIPE = 0,
    FILTER_INSERT_OUTPUT,
    FILTER_APPEND_OUTPUT,
    FILTER_FORMAT,
} FilterKind;

typedef enum : u8 {
    FILTER_TARGET_QUEUED = 0,
    FILTER_TARGET_RUNNING,
    FILTER_TARGET_DONE,
    FILTER_TARGET_DROPPED,
} FilterTargetState;

/**
 * return the default options used by a fresh workspace and configuration reload.
 *
 * @return initialized workspace option values.
 */
WsOptions ws_options_default(void);

/**
 * return the allocator injected when initializing workspace.
 *
 * @param workspace non-null workspace handle.
 * @return allocator used for workspace-owned allocations.
 */
[[nodiscard]] Allocator ws_allocator(const Workspace* workspace);

/**
 * return the mutable lifecycle event bus owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return mutable event bus handle.
 */
[[nodiscard]] WsBus* ws_bus(Workspace* workspace);

/**
 * return the read-only lifecycle event bus owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return read-only event bus handle.
 */
[[nodiscard]] const WsBus* ws_bus_const(const Workspace* workspace);

/**
 * return the mutable command registry owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return mutable command registry handle.
 */
[[nodiscard]] CommandRegistry* ws_commands(Workspace* workspace);

/**
 * return the read-only command registry owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return read-only command registry handle.
 */
[[nodiscard]] const CommandRegistry* ws_commands_const(const Workspace* workspace);

/**
 * return the mutable overlay stack owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return mutable overlay stack handle.
 */
[[nodiscard]] OverlayStack* ws_overlays(Workspace* workspace);

/**
 * return the read-only overlay stack owned by workspace.
 *
 * @param workspace non-null workspace handle.
 * @return read-only overlay stack handle.
 */
[[nodiscard]] const OverlayStack* ws_overlays_const(const Workspace* workspace);

/**
 * allocate and initialize a workspace opening multiple files, deduplicating identical real paths.
 *
 * leaves nothing allocated and out_ws unchanged if initialization fails.
 *
 * @param allocator allocator used for all workspace-owned allocations.
 * @param scratch scratch arena for filesystem path resolution.
 * @param spec initial file path list and terminal dimensions.
 * @param out_ws non-null output receiving the allocated opaque workspace handle.
 * @return success status STATUS_OK, or an initialization or file error.
 */
[[nodiscard]] ExecStatus ws_create(
    Allocator allocator,
    Arena* scratch,
    WsOpenSpec spec,
    Workspace** out_ws
);

/**
 * release all resources owned by a workspace and free the workspace handle itself.
 *
 * detaches buffer observers before destroying any syntax cache, grammar parse state, or buffer.
 * safely ignores null pointers.
 *
 * @param workspace workspace to tear down, or null for a no-op.
 */
void ws_destroy(Workspace* workspace);

/**
 * return a read-only view of the active workspace options.
 *
 * @param workspace non-null workspace handle.
 * @return read-only pointer to workspace options.
 */
[[nodiscard]] const WsOptions* ws_options(const Workspace* workspace);

/**
 * report whether quit has been requested for the workspace.
 *
 * @param workspace non-null workspace handle.
 * @return true when the event loop should exit.
 */
[[nodiscard]] bool ws_quit_requested(const Workspace* workspace);

/**
 * return the last displayed local clock minute, or negative when unset.
 *
 * @param workspace non-null workspace handle.
 * @return cached local minute of day.
 */
[[nodiscard]] i32 ws_clock_minute(const Workspace* workspace);

/**
 * update the cached local clock minute shown in the status bar.
 *
 * @param workspace non-null workspace handle.
 * @param minute local minute of day.
 */
void ws_set_clock_minute(Workspace* workspace, i32 minute);

/**
 * return the workspace-owned LSP coordinator handle.
 *
 * @param workspace non-null workspace handle.
 * @return mutable LSP handle.
 */
[[nodiscard]] Lsp* ws_lsp(Workspace* workspace);

/**
 * report whether the format-on-save controller is currently idle.
 *
 * @param workspace non-null workspace handle.
 * @return true when no format-on-save run is active.
 */
[[nodiscard]] bool ws_format_idle(const Workspace* workspace);

/**
 * report whether the completion popup is currently open.
 *
 * @param workspace non-null workspace handle.
 * @return true when completion suggestions are open.
 */
[[nodiscard]] bool ws_comp_open(const Workspace* workspace);

/**
 * report whether the focused buffer currently has an open undo edit group.
 *
 * @param workspace non-null workspace handle.
 * @return true when an edit group is open on the focused buffer.
 */
[[nodiscard]] bool ws_focused_group_open(const Workspace* workspace);

/**
 * resize the terminal dimensions tracked by the workspace and relayout all views.
 *
 * @param workspace non-null workspace handle.
 * @param rows new terminal height in cells.
 * @param cols new terminal width in cells.
 */
void ws_resize(Workspace* workspace, u16 rows, u16 cols);

/**
 * reserve bottom terminal rows outside the split tree layout area.
 *
 * @param workspace non-null workspace handle.
 * @param reserved_rows number of bottom rows reserved for status or prompt UI.
 */
void ws_reserve_rows(Workspace* workspace, u16 reserved_rows);

/**
 * update the active character width mode across all views and invalidate layout caches.
 *
 * @param workspace non-null workspace handle.
 * @param mode character width calculation mode to apply.
 */
void ws_set_width(Workspace* workspace, WidthMode mode);

/**
 * override the width mode explicitly so later configuration reloads preserve it.
 *
 * @param workspace non-null workspace handle.
 * @param mode character width calculation mode to lock in.
 */
void ws_override_width(Workspace* workspace, WidthMode mode);

/**
 * recompute split-tree minimum sizes, divider borders, and view rectangles.
 *
 * @param workspace non-null workspace handle.
 */
void ws_relayout(Workspace* workspace);

/**
 * publish a non-error status message from a zero-terminated string.
 *
 * @param workspace non-null workspace handle.
 * @param text zero-terminated message text.
 */
void ws_set_message(Workspace* workspace, const char* text);

/**
 * publish a non-error status message from a byte slice.
 *
 * @param workspace non-null workspace handle.
 * @param text message bytes to copy and record in history.
 */
void ws_post_message(Workspace* workspace, ByteSlice text);

/**
 * publish an error status message from a zero-terminated string.
 *
 * @param workspace non-null workspace handle.
 * @param text zero-terminated error text.
 */
void ws_set_error(Workspace* workspace, const char* text);

/**
 * publish an error status message from a byte slice.
 *
 * @param workspace non-null workspace handle.
 * @param text error message bytes to copy and record in history.
 */
void ws_post_error(Workspace* workspace, ByteSlice text);

/**
 * clear pending operator prefix, numeric count, and register selection state.
 *
 * @param workspace non-null workspace handle.
 */
void ws_reset_command(Workspace* workspace);

/**
 * return the accumulated workspace output byte slice.
 *
 * @param workspace non-null workspace handle.
 * @return borrowed slice viewing current output bytes.
 */
[[nodiscard]] ByteSlice ws_output(const Workspace* workspace);

/**
 * clear the accumulated workspace output buffer.
 *
 * @param workspace non-null workspace handle.
 */
void ws_clear_output(Workspace* workspace);

/**
 * look up a mutable buffer slot by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return pointer to the buffer slot, valid until pool mutation.
 */
BufferSlot* ws_buffer(Workspace* workspace, BufferId id);

/**
 * look up an immutable buffer slot by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return read-only pointer to the buffer slot, valid until pool mutation.
 */
const BufferSlot* ws_buffer_const(const Workspace* workspace, BufferId id);

/**
 * look up a mutable view by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live view identifier.
 * @return pointer to the view, valid until pool mutation.
 */
View* ws_view(Workspace* workspace, ViewId id);

/**
 * look up an immutable view by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live view identifier.
 * @return read-only pointer to the view, valid until pool mutation.
 */
const View* ws_view_const(const Workspace* workspace, ViewId id);

/**
 * look up a mutable split node by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live split node identifier.
 * @return pointer to the split node, valid until pool mutation.
 */
SplitNode* ws_split_node(Workspace* workspace, SplitId id);

/**
 * look up an immutable split node by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live split node identifier.
 * @return read-only pointer to the split node, valid until pool mutation.
 */
const SplitNode* ws_split_node_const(const Workspace* workspace, SplitId id);

/**
 * return the currently focused mutable view.
 *
 * @param workspace non-null workspace handle.
 * @return pointer to the focused view.
 */
View* ws_focused_view(Workspace* workspace);

/**
 * return the currently focused immutable view.
 *
 * @param workspace non-null workspace handle.
 * @return read-only pointer to the focused view.
 */
const View* ws_focused_view_const(const Workspace* workspace);

/**
 * return the buffer slot displayed by the currently focused view.
 *
 * @param workspace non-null workspace handle.
 * @return pointer to the focused buffer slot.
 */
BufferSlot* ws_focused_buffer(Workspace* workspace);

/**
 * return the immutable buffer slot displayed by the currently focused view.
 *
 * @param workspace non-null workspace handle.
 * @return read-only pointer to the focused buffer slot.
 */
const BufferSlot* ws_focused_buffer_const(const Workspace* workspace);

/**
 * return the count of live buffers in the workspace.
 *
 * @param workspace non-null workspace handle.
 * @return number of open buffers.
 */
[[nodiscard]] u32 ws_buffer_count(const Workspace* workspace);

/**
 * walk live buffer identifiers in slot order.
 *
 * @param workspace non-null workspace handle.
 * @param after previous buffer identifier, or BUFFER_NULL for the first live buffer.
 * @return next live buffer identifier, or BUFFER_NULL at the end.
 */
[[nodiscard]] BufferId ws_next_buffer(const Workspace* workspace, BufferId after);

/**
 * cycle forward or backward through live buffers, wrapping around ends.
 *
 * @param workspace non-null workspace handle.
 * @param from starting buffer identifier.
 * @param forward true to move forward, false to move backward.
 * @return next buffer identifier in cycle order.
 */
[[nodiscard]] BufferId ws_buffer_cycle(const Workspace* workspace, BufferId from, bool forward);

/**
 * find a live buffer matching a resolved real path.
 *
 * @param workspace non-null workspace handle.
 * @param real_path symlink-resolved absolute path to match.
 * @return matching buffer identifier, or BUFFER_NULL when absent.
 */
[[nodiscard]] BufferId ws_find_path(const Workspace* workspace, ByteSlice real_path);

/**
 * report whether a buffer has unsaved edits or format changes.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return true when the buffer is dirty.
 */
[[nodiscard]] bool ws_buffer_dirty(const Workspace* workspace, BufferId id);

/**
 * report whether the focused view's buffer is dirty.
 *
 * @param workspace non-null workspace handle.
 * @return true when the focused buffer is dirty.
 */
[[nodiscard]] bool ws_focused_dirty(const Workspace* workspace);

/**
 * check that the focused buffer and its file hold the same text, or say why they do not.
 *
 * tools that report line numbers of the saved file need this before those numbers are used here.
 *
 * @param workspace non-null workspace handle.
 * @param scratch temporary arena for the path lookup, must not be null.
 * @return true when nothing is unsaved and the file is unchanged on disk.
 */
[[nodiscard]] bool ws_focus_saved(Workspace* workspace, Arena* scratch);

/**
 * count how many live buffers are currently dirty.
 *
 * @param workspace non-null workspace handle.
 * @return total number of dirty buffers.
 */
[[nodiscard]] u32 ws_dirty_count(const Workspace* workspace);

/**
 * open a file into a buffer, reusing an existing buffer with the same real path.
 *
 * attaches buffer observers for syntax caching and grammar parsing after creation.
 *
 * @param workspace non-null workspace handle.
 * @param scratch scratch arena for filesystem path resolution.
 * @param path non-empty file path slice.
 * @param out_id non-null output receiving the opened or reused buffer identifier.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_open_file(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice path,
    BufferId* out_id
);

/**
 * create a new unnamed empty scratch buffer with attached observers.
 *
 * @param workspace non-null workspace handle.
 * @param out_id non-null output receiving the new buffer identifier.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_new_scratch(Workspace* workspace, BufferId* out_id);

/**
 * display a newly opened buffer in a view, retiring an unused pristine scratch buffer.
 *
 * @param workspace non-null workspace handle.
 * @param view target view identifier.
 * @param buffer buffer identifier to display.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_show_opened(Workspace* workspace, ViewId view, BufferId buffer);

/**
 * replace the whole text of a report buffer, mark it saved, and show it in the focused view.
 *
 * other views of the report start over at its first byte, since their old selections may lie past
 * the end of the new text.
 *
 * @param workspace non-null workspace handle.
 * @param id live report buffer identifier.
 * @param text new contents of the report.
 * @return success status STATUS_OK, or an edit or allocation error.
 */
[[nodiscard]] ExecStatus ws_show_report(Workspace* workspace, BufferId id, ByteSlice text);

/**
 * update a buffer's stored path and language detection after a file rename or move.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param scratch scratch arena for filesystem path resolution.
 * @param new_path non-empty replacement file path slice.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_buffer_moved(
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    ByteSlice new_path
);

/** update a moved buffer using a preallocated resolved path and path storage. */
[[nodiscard]] ExecStatus ws_buffer_moved_prepared(
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    ByteSlice new_path,
    ByteSlice real_path
);

/**
 * close a buffer, switching views to another buffer or a fresh scratch buffer.
 *
 * detaches buffer observers before destroying the buffer or its highlighting state.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param force true to close even when the buffer has unsaved changes.
 * @return success status STATUS_OK, STATUS_ERR_BUSY when dirty without force, or an error status.
 */
[[nodiscard]] ExecStatus ws_close_buffer(Workspace* workspace, BufferId id, bool force);

/**
 * save a buffer to disk, optionally renaming it to override_path.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param scratch scratch arena for filesystem path resolution.
 * @param override_path non-empty destination path to rename on save, or empty to save in place.
 * @param force true to overwrite despite external disk conflicts.
 * @return success status STATUS_OK, STATUS_ERR_CONFLICT on disk conflict without force, or an
 * error.
 */
[[nodiscard]] ExecStatus ws_save_buffer(
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    ByteSlice override_path,
    bool force
);

/**
 * reload a buffer's contents from disk and reattach observers to the new buffer handle.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @param scratch scratch arena for filesystem path resolution.
 * @param force true to reload even when the buffer has unsaved changes.
 * @return success status STATUS_OK, STATUS_ERR_BUSY when dirty without force, or an error status.
 */
[[nodiscard]] ExecStatus ws_reload_buffer(
    Workspace* workspace,
    BufferId id,
    Arena* scratch,
    bool force
);

/**
 * return the count of live views in the workspace.
 *
 * @param workspace non-null workspace handle.
 * @return number of open views.
 */
[[nodiscard]] u32 ws_view_count(const Workspace* workspace);

/**
 * walk live view identifiers in creation slot order.
 *
 * @param workspace non-null workspace handle.
 * @param after previous view identifier, or VIEW_NULL for the first live view.
 * @return next live view identifier, or VIEW_NULL at the end.
 */
[[nodiscard]] ViewId ws_next_view(const Workspace* workspace, ViewId after);

/**
 * cycle forward or backward through views in split-tree order, wrapping around ends.
 *
 * @param workspace non-null workspace handle.
 * @param from starting view identifier.
 * @param forward true to move forward, false to move backward.
 * @return next view identifier in split-tree order.
 */
[[nodiscard]] ViewId ws_view_cycle(const Workspace* workspace, ViewId from, bool forward);

/**
 * report whether a view currently has a non-empty layout rectangle.
 *
 * @param view non-null view handle.
 * @return true when both width and height are positive.
 */
[[nodiscard]] bool ws_view_visible(const View* view);

/**
 * compute a view's editable text area excluding its bottom status row.
 *
 * @param view non-null view handle.
 * @return text rectangle for rendering buffer lines.
 */
[[nodiscard]] ViewRect ws_view_rect(const View* view);

/**
 * switch a view to show another buffer with a fresh selection at byte zero.
 *
 * @param workspace non-null workspace handle.
 * @param view live view identifier.
 * @param buffer live buffer identifier to display.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_bind_buffer(Workspace* workspace, ViewId view, BufferId buffer);

/**
 * split a view horizontally or vertically, focusing the newly created sibling view.
 *
 * @param workspace non-null workspace handle.
 * @param view existing view to split.
 * @param kind split orientation, must not be SPLIT_LEAF.
 * @param buffer buffer to show in the new view, or BUFFER_NULL to clone the source view.
 * @param out_view optional output receiving the created view identifier.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_split(
    Workspace* workspace,
    ViewId view,
    SplitKind kind,
    BufferId buffer,
    ViewId* out_view
);

/**
 * close a view and collapse its parent split node into the sibling subtree.
 *
 * @param workspace non-null workspace handle.
 * @param view live view identifier to close.
 * @return success status STATUS_OK, or STATUS_ERR_BUSY when attempting to close the last view.
 */
[[nodiscard]] ExecStatus ws_close_view(Workspace* workspace, ViewId view);

/**
 * close every view except keep and promote keep to be the sole root leaf.
 *
 * @param workspace non-null workspace handle.
 * @param keep live view identifier to preserve.
 * @return success status STATUS_OK.
 */
[[nodiscard]] ExecStatus ws_only(Workspace* workspace, ViewId keep);

/**
 * move focus to the specified live view and reset command prefix state.
 *
 * @param workspace non-null workspace handle.
 * @param view live view identifier to focus.
 */
void ws_focus_view(Workspace* workspace, ViewId view);

/**
 * move focus to the nearest visible view in the requested cardinal direction.
 *
 * @param workspace non-null workspace handle.
 * @param direction cardinal focus movement direction.
 * @return true when focus moved to another view.
 */
bool ws_focus_direction(Workspace* workspace, FocusDir direction);

/**
 * move focus forward or backward in split-tree order.
 *
 * @param workspace non-null workspace handle.
 * @param forward true to cycle forward, false to cycle backward.
 */
void ws_focus_cycle(Workspace* workspace, bool forward);

/**
 * request workspace quit when confirmed or when no buffers are dirty.
 *
 * @param workspace non-null workspace handle.
 * @param confirmed true to ignore dirty buffers.
 * @return true when quit was armed and accepted.
 */
bool ws_try_quit(Workspace* workspace, bool confirmed);

/**
 * re-run language detection on every buffer without an explicit syntax override.
 *
 * @param workspace non-null workspace handle.
 * @return success status STATUS_OK, or a grammar or LSP sync error.
 */
[[nodiscard]] ExecStatus ws_redetect_syntax(Workspace* workspace);

/**
 * configure highlighting on a buffer slot using a grammar identifier or built-in lexer.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null target buffer slot.
 * @param grammar grammar identifier to attach, or GRAMMAR_NULL for built-in lexing.
 * @param kind built-in lexer kind used when grammar is GRAMMAR_NULL.
 * @return success status STATUS_OK, or a grammar attach error.
 */
[[nodiscard]] ExecStatus ws_set_language(
    Workspace* workspace,
    BufferSlot* slot,
    GrammarId grammar,
    LexerKind kind
);

/**
 * resolve the configuration language name for a buffer slot when known.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot to inspect.
 * @param out_name non-null output receiving the borrowed language name slice.
 * @return true when a language name is resolved, false for plain text.
 */
[[nodiscard]] bool ws_buffer_language(
    const Workspace* workspace,
    const BufferSlot* slot,
    ByteSlice* out_name
);
/**
 * store an owned language identity on a buffer slot.
 *
 * @param slot target buffer slot.
 * @param name language name to copy, at most GRAMMAR_NAME_MAX bytes.
 */
void ws_set_buffer_language(BufferSlot* slot, ByteSlice name);

/**
 * name the language a file path would be highlighted as, using the same
 * declared grammars and built-in lexers as an open buffer without reading it.
 *
 * @param workspace active workspace, must not be null.
 * @param path file path, which need not exist.
 * @param out_name destination for a borrowed language name.
 * @return true when the path is recognised.
 */
[[nodiscard]] bool ws_path_language(
    const Workspace* workspace,
    ByteSlice path,
    ByteSlice* out_name
);

/**
 * refresh indentation and auto-pair options across all open buffers from language config.
 *
 * @param workspace non-null workspace handle.
 */
void ws_refresh_language(Workspace* workspace);

/**
 * compute the effective layout configuration for a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @return layout configuration incorporating per-language tab width overrides.
 */
[[nodiscard]] LayoutConfig ws_buffer_layout(const Workspace* workspace, const BufferSlot* slot);

/**
 * return whether a buffer slot expands tabs to spaces.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @return true when spaces should be inserted for indentation.
 */
[[nodiscard]] bool ws_buffer_expandtab(const Workspace* workspace, const BufferSlot* slot);

/**
 * return the effective indentation width in columns for a buffer slot.
 *
 * @param workspace non-null workspace handle.
 * @param slot non-null buffer slot.
 * @param tabstop fallback tabstop width when expandtab indentation is not overridden.
 * @return effective indentation width in columns.
 */
[[nodiscard]] u32 ws_indent_width(const Workspace* workspace, const BufferSlot* slot, u32 tabstop);

/**
 * fan out a forward change set to LSP, word index, jumps, jobs, filters, and sibling views.
 * every step runs even after an error, so no sibling view keeps a position outside the text.
 *
 * syntax cache and grammar parse updates are delivered via attached buffer observers on commit.
 *
 * @param workspace non-null workspace handle.
 * @param buffer modified buffer identifier.
 * @param skip view identifier already remapped by the caller, or VIEW_NULL.
 * @param changes non-null forward change set applied to the buffer.
 * @return success status STATUS_OK, or a remap error.
 */
[[nodiscard]] ExecStatus ws_remap_views(
    Workspace* workspace,
    BufferId buffer,
    ViewId skip,
    const ChangeSet* changes
);

/**
 * fan out undo or redo steps to LSP, word index, jumps, jobs, filters, and sibling views.
 * every step runs even after an error, so no sibling view keeps a position outside the text.
 *
 * syntax cache and grammar parse updates are delivered via attached buffer observers.
 *
 * @param workspace non-null workspace handle.
 * @param buffer modified buffer identifier.
 * @param skip view identifier already remapped by the caller, or VIEW_NULL.
 * @param steps undo step sequence applied to the buffer.
 * @param count number of entries in steps.
 * @return success status STATUS_OK, or a remap error.
 */
[[nodiscard]] ExecStatus ws_remap_steps(
    Workspace* workspace,
    BufferId buffer,
    ViewId skip,
    const UndoStep* steps,
    u64 count
);
