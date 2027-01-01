/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-30
 */
#pragma once

#include "buffer/change.h"
#include "buffer/observer.h"
#include "config/langconf.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "gitsigns.h"
#include "jump.h"
#include "words.h"
#include "workspace.h"
#include "grammar/grammar.h"
#include "grammar/parse.h"
#include "lsp/lsp.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "syntax/syntax.h"
#include "term/layout.h"
#include "text/width.h"
#include "ui/githead.h"

typedef struct Session Session;

/**
 * per-buffer state owned by the session slab pool.
 *
 * observers are attached when the buffer is created or reloaded and must be detached
 * before destroying the buffer, syntax cache, or grammar parse state. group_dirty holds
 * whether the buffer was dirty when its edit group opened.
 */
struct BufferSlot {
    u64 identity;
    Buffer* buf;
    ByteBuffer* real_path;
    SyntaxCache* syntax;
    GrammarParse* gparse;
    u8 language_name[GRAMMAR_NAME_MAX];
    u8 language_name_len;
    BufferObserver syntax_obs;
    BufferObserver grammar_obs;
    bool syntax_attached;
    bool grammar_attached;
    LspDoc* lsp;
    LangIndent indent;
    LangPairs pairs;
    WordIndex words;
    GitHead git;
    bool git_fresh;
    GitSignSlot signs;
    bool syntax_overridden;
    bool group_open;
    bool group_dirty;
};

constexpr u32 AST_HIST_CAP = 32;

/**
 * records one structural AST selection expansion step for Alt-o / Alt-i undo.
 */
typedef struct {
    Selection prev;
    ByteRange after;
} AstHistEntry;

/**
 * bounded per-view stack of prior structural AST selections.
 */
typedef struct {
    AstHistEntry items[AST_HIST_CAP];
    u32 len;
} AstHist;

/**
 * per-view selection, scroll, and layout state; rect includes the status row.
 */
struct View {
    BufferId buffer;
    SelectionSet* sel;
    GoalCols goals;
    LayoutCache* cache;
    LayoutConfig cfg;
    ScrollAnchor anchor;
    ViewRect rect;
    SplitId leaf;
    AstHist ast_hist;
};

/**
 * binary split-tree node storing either a leaf view or two child subtrees.
 *
 * SPLIT_VERTICAL separates children with a one-column border; SPLIT_HORIZONTAL
 * stacks them without an extra divider row because the upper status row divides them.
 */
struct SplitNode {
    SplitKind kind;
    bool has_focus;
    bool has_border;
    u16 ratio;
    u16 min_w;
    u16 min_h;
    u16 border_x;
    ViewRect rect;
    SplitId parent;
    SplitId first;
    SplitId second;
    ViewId view;
};

/**
 * allocate and initialize an empty session owning slab pools, jump list, and edit scratch.
 *
 * leaves out_session unchanged on error.
 *
 * @param allocator allocator used for all session-owned allocations.
 * @param out_session non-null output receiving the created session handle.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_create(Allocator allocator, Session** out_session);

/**
 * destroy all pools, observers, jump history, change set, undo scratch, and session storage.
 *
 * safely ignores null pointers.
 *
 * @param session session handle to tear down, or null for a no-op.
 */
void session_destroy(Session* session);

/**
 * detach and unbind any attached syntax and grammar observers from a buffer slot.
 *
 * @param slot non-null buffer slot whose observers should be detached.
 */
void session_detach_obs(BufferSlot* slot);

/**
 * bind and attach syntax cache and grammar parse observers onto a buffer slot.
 *
 * rolls back both registrations and clears bindings on error.
 *
 * @param slot non-null buffer slot with valid buffer, syntax, and grammar parse handles.
 * @param grammars non-null grammar registry bound to the grammar observer.
 * @return success status STATUS_OK, or an observer registration error.
 */
[[nodiscard]] ExecStatus session_attach_obs(BufferSlot* slot, GrammarRegistry* grammars);

/**
 * allocate a buffer slot and initialize its syntax cache, grammar parse, and LSP doc state.
 *
 * @param session non-null session handle.
 * @param out_id non-null output receiving the allocated buffer identifier.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_alloc_slot(Session* session, BufferId* out_id);

/**
 * assign a fresh identity to a live buffer slot after its buffer is replaced.
 *
 * @param session owner of the buffer slab.
 * @param buffer live buffer identifier.
 * @return success or overflow when identities are exhausted.
 */
[[nodiscard]] ExecStatus session_refresh_identity(Session* session, BufferId buffer);

/**
 * release all fields of a buffer slot in safe observer-first teardown order.
 *
 * @param slot non-null buffer slot to clear.
 */
void session_clear_slot(BufferSlot* slot);

/**
 * release a buffer slot back to the slab pool after clearing its owned fields.
 *
 * @param session non-null session handle.
 * @param id buffer identifier to release.
 */
void session_free_slot(Session* session, BufferId id);

/**
 * return a mutable buffer slot pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live buffer identifier.
 * @return pointer to the buffer slot, valid until pool mutation.
 */
BufferSlot* session_buffer_mut(Session* session, BufferId id);

/**
 * return an immutable buffer slot pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live buffer identifier.
 * @return read-only pointer to the buffer slot, valid until pool mutation.
 */
const BufferSlot* session_buffer_ref(const Session* session, BufferId id);

/**
 * report whether raw_id names a live buffer slot.
 *
 * @param session non-null session handle.
 * @param raw_id raw buffer slot index to check.
 * @return true when the slot is live.
 */
[[nodiscard]] bool session_buffer_live(const Session* session, u32 raw_id);

/**
 * return the current slot capacity bound for the buffer slab pool.
 *
 * @param session non-null session handle.
 * @return exclusive upper bound for buffer slot indices.
 */
[[nodiscard]] u32 session_buffer_cap(const Session* session);

/**
 * return the count of live buffers in the session.
 *
 * @param session non-null session handle.
 * @return number of open buffers.
 */
[[nodiscard]] u32 session_buffer_count(const Session* session);

/**
 * walk live buffer identifiers in slot order.
 *
 * @param session non-null session handle.
 * @param after previous buffer identifier, or BUFFER_NULL for the first live buffer.
 * @return next live buffer identifier, or BUFFER_NULL at the end.
 */
[[nodiscard]] BufferId session_next_buffer(const Session* session, BufferId after);

/**
 * cycle forward or backward through live buffers, wrapping around ends.
 *
 * @param session non-null session handle.
 * @param from starting buffer identifier.
 * @param forward true to move forward, false to move backward.
 * @return next buffer identifier in cycle order.
 */
[[nodiscard]] BufferId session_buffer_cycle(const Session* session, BufferId from, bool forward);

/**
 * find a live buffer matching a resolved real path.
 *
 * @param session non-null session handle.
 * @param real_path symlink-resolved absolute path to match.
 * @return matching buffer identifier, or BUFFER_NULL when absent.
 */
[[nodiscard]] BufferId session_find_path(const Session* session, ByteSlice real_path);

/**
 * report whether a buffer has unsaved edits or format changes.
 *
 * @param session non-null session handle.
 * @param id live buffer identifier.
 * @return true when the buffer is dirty.
 */
[[nodiscard]] bool session_buffer_dirty(const Session* session, BufferId id);

/**
 * release selection, goal column, and layout cache resources owned by a view.
 *
 * @param view non-null view to tear down.
 */
void session_view_teardown(View* view);

/**
 * allocate a fresh single collapsed selection at byte zero for buffer.
 *
 * @param allocator allocator used for the selection set.
 * @param buffer non-null buffer defining selection bounds.
 * @param out_set non-null output receiving the created selection set.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_fresh_sel(
    Allocator allocator,
    const Buffer* buffer,
    SelectionSet** out_set
);

/**
 * initialize a view displaying buffer with a fresh collapsed selection at byte zero.
 *
 * @param session non-null session handle.
 * @param view non-null view storage to initialize.
 * @param buffer live buffer identifier to display.
 * @param layout initial layout configuration for the view.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_view_fresh(
    Session* session,
    View* view,
    BufferId buffer,
    LayoutConfig layout
);

/**
 * initialize a view by cloning buffer, config, anchor, and selections from source.
 *
 * @param session non-null session handle.
 * @param view non-null destination view storage.
 * @param source non-null source view to clone.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_view_copy(Session* session, View* view, const View* source);

/**
 * allocate a view slot from the session slab pool.
 *
 * @param session non-null session handle.
 * @param out_id non-null output receiving the allocated view identifier.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_alloc_view(Session* session, ViewId* out_id);

/**
 * return a view slot to the session slab pool without tearing down view fields.
 *
 * @param session non-null session handle.
 * @param id view identifier to return.
 */
void session_free_view(Session* session, ViewId id);

/**
 * return a mutable view pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live view identifier.
 * @return pointer to the view, valid until pool mutation.
 */
View* session_view_mut(Session* session, ViewId id);

/**
 * return an immutable view pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live view identifier.
 * @return read-only pointer to the view, valid until pool mutation.
 */
const View* session_view_ref(const Session* session, ViewId id);

/**
 * report whether raw_id names a live view slot.
 *
 * @param session non-null session handle.
 * @param raw_id raw view slot index to check.
 * @return true when the slot is live.
 */
[[nodiscard]] bool session_view_live(const Session* session, u32 raw_id);

/**
 * return the count of live views in the session.
 *
 * @param session non-null session handle.
 * @return number of open views.
 */
[[nodiscard]] u32 session_view_count(const Session* session);

/**
 * walk live view identifiers in creation slot order.
 *
 * @param session non-null session handle.
 * @param after previous view identifier, or VIEW_NULL for the first live view.
 * @return next live view identifier, or VIEW_NULL at the end.
 */
[[nodiscard]] ViewId session_next_view(const Session* session, ViewId after);

/**
 * return the currently focused view identifier.
 *
 * @param session non-null session handle.
 * @return focused view identifier, or VIEW_NULL before first view creation.
 */
[[nodiscard]] ViewId session_focus(const Session* session);

/**
 * update the currently focused view identifier.
 *
 * @param session non-null session handle.
 * @param view live view identifier to focus.
 */
void session_set_focus(Session* session, ViewId view);

/**
 * return the currently focused mutable view.
 *
 * @param session non-null session handle.
 * @return pointer to the focused view.
 */
View* session_focused_view(Session* session);

/**
 * return the currently focused immutable view.
 *
 * @param session non-null session handle.
 * @return read-only pointer to the focused view.
 */
const View* session_focused_view_ref(const Session* session);

/**
 * return the buffer slot displayed by the currently focused view.
 *
 * @param session non-null session handle.
 * @return pointer to the focused buffer slot.
 */
BufferSlot* session_focused_buffer(Session* session);

/**
 * return the immutable buffer slot displayed by the currently focused view.
 *
 * @param session non-null session handle.
 * @return read-only pointer to the focused buffer slot.
 */
const BufferSlot* session_focused_buffer_ref(const Session* session);

/**
 * invalidate layout caches on every live view in the session.
 *
 * @param session non-null session handle.
 */
void session_clear_caches(Session* session);

/**
 * update character width mode across all live views and invalidate layout caches.
 *
 * @param session non-null session handle.
 * @param mode character width calculation mode to apply.
 */
void session_set_width(Session* session, WidthMode mode);

/**
 * propagate an updated tabstop setting to all views displaying slot.
 *
 * @param session non-null session handle.
 * @param slot non-null buffer slot whose tabstop changed.
 * @param tabstop updated tabstop width in columns.
 */
void session_sync_tabstop(Session* session, const BufferSlot* slot, u8 tabstop);

/**
 * allocate a split node slot from the session slab pool.
 *
 * @param session non-null session handle.
 * @param out_id non-null output receiving the allocated split identifier.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_alloc_split(Session* session, SplitId* out_id);

/**
 * return a split node slot to the session slab pool.
 *
 * @param session non-null session handle.
 * @param id split node identifier to release.
 */
void session_free_split(Session* session, SplitId id);

/**
 * return a mutable split node pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live split node identifier.
 * @return pointer to the split node, valid until pool mutation.
 */
SplitNode* session_split_mut(Session* session, SplitId id);

/**
 * return an immutable split node pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live split node identifier.
 * @return read-only pointer to the split node, valid until pool mutation.
 */
const SplitNode* session_split_ref(const Session* session, SplitId id);

/**
 * report whether raw_id names a live split node slot.
 *
 * @param session non-null session handle.
 * @param raw_id raw split slot index to check.
 * @return true when the slot is live.
 */
[[nodiscard]] bool session_split_live(const Session* session, u32 raw_id);

/**
 * return the current slot capacity bound for the split slab pool.
 *
 * @param session non-null session handle.
 * @return exclusive upper bound for split slot indices.
 */
[[nodiscard]] u32 session_split_cap(const Session* session);

/**
 * return the count of live split nodes in the session.
 *
 * @param session non-null session handle.
 * @return number of live split nodes.
 */
[[nodiscard]] u32 session_split_count(const Session* session);

/**
 * walk live split node identifiers in slot order.
 *
 * @param session non-null session handle.
 * @param after previous split identifier, or SPLIT_NULL for the first live split node.
 * @return next live split identifier, or SPLIT_NULL at the end.
 */
[[nodiscard]] SplitId session_next_split(const Session* session, SplitId after);

/**
 * return the current root split node identifier.
 *
 * @param session non-null session handle.
 * @return root split identifier, or SPLIT_NULL before first view creation.
 */
[[nodiscard]] SplitId session_root(const Session* session);

/**
 * update the root split node identifier.
 *
 * @param session non-null session handle.
 * @param root new root split node identifier.
 */
void session_set_root(Session* session, SplitId root);

/**
 * return the mutable jump list owned by the session.
 *
 * @param session non-null session handle.
 * @return pointer to the jump list.
 */
JumpList* session_jumps(Session* session);

/**
 * return the mutable reusable change set owned by the session.
 *
 * @param session non-null session handle.
 * @return pointer to the change set.
 */
ChangeSet* session_changes(Session* session);

/**
 * return the immutable reusable change set owned by the session.
 *
 * @param session non-null session handle.
 * @return read-only pointer to the change set.
 */
const ChangeSet* session_changes_ref(const Session* session);

/**
 * replace the session-owned change set, destroying the previous instance.
 *
 * @param session non-null session handle.
 * @param replacement newly allocated change set transferred to session ownership.
 */
void session_replace_changes(Session* session, ChangeSet* replacement);

/**
 * return the reusable undo step scratch buffer owned by the session.
 *
 * @param session non-null session handle.
 * @return pointer to the undo step byte buffer.
 */
ByteBuffer* session_undo_steps(Session* session);
