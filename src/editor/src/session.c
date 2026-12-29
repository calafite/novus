/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "session.h"

#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/slab.h"
#include "core/types.h"
#include "selection/geometry.h"

#include <assert.h>

static constexpr u32 SESSION_INITIAL_POOL_CAP = 8;

struct Session {
    Allocator allocator;
    u64 next_buffer_identity;
    SlabPool* buffers;
    SlabPool* views;
    SlabPool* splits;
    SplitId root;
    ViewId focus;
    JumpList jumps;
    ChangeSet* changes;
    ByteBuffer* undo_steps;
};

/**
 * find the next live slot index strictly greater than after.
 *
 * @param pool non-null slab pool to scan.
 * @param after starting slot index, or zero to find the first live slot.
 * @return next live slot index, or zero when none exists.
 */
static u32 pool_next(const SlabPool* pool, u32 after) {
    u32 limit = slab_capacity(pool);
    for (u32 slot = after + 1U; slot < limit; slot += 1U) {
        if (slab_is_live(pool, slot)) {
            return slot;
        }
    }
    return 0;
}

/**
 * find the previous live slot index strictly smaller than before.
 *
 * @param pool non-null slab pool to scan.
 * @param before exclusive upper slot index bound.
 * @return previous live slot index, or zero when none exists.
 */
static u32 pool_prev(const SlabPool* pool, u32 before) {
    for (u32 slot = before; slot > 1U; slot -= 1U) {
        if (slab_is_live(pool, slot - 1U)) {
            return slot - 1U;
        }
    }
    return 0;
}

/**
 * allocate the buffer, view, and split-node slab pools.
 *
 * @param session non-null session handle.
 * @return success status STATUS_OK, or an allocation error with pools cleaned up.
 */
[[nodiscard]] static ExecStatus init_pools(Session* session) {
    SlabSpec buf_spec = {
        .elem_size = static_cast(u32, sizeof(BufferSlot)),
        .elem_align = static_cast(u32, alignof(BufferSlot)),
        .initial_cap = SESSION_INITIAL_POOL_CAP,
    };
    ExecStatus status = slab_create(session->allocator, buf_spec, &session->buffers);
    if (status == STATUS_OK) {
        SlabSpec view_spec = {
            .elem_size = static_cast(u32, sizeof(View)),
            .elem_align = static_cast(u32, alignof(View)),
            .initial_cap = SESSION_INITIAL_POOL_CAP,
        };
        status = slab_create(session->allocator, view_spec, &session->views);
    }
    if (status == STATUS_OK) {
        SlabSpec split_spec = {
            .elem_size = static_cast(u32, sizeof(SplitNode)),
            .elem_align = static_cast(u32, alignof(SplitNode)),
            .initial_cap = SESSION_INITIAL_POOL_CAP,
        };
        status = slab_create(session->allocator, split_spec, &session->splits);
    }
    if (status != STATUS_OK) {
        slab_destroy(session->views);
        session->views = nullptr;
        slab_destroy(session->buffers);
        session->buffers = nullptr;
        slab_destroy(session->splits);
        session->splits = nullptr;
    }
    return status;
}

/**
 * release all live views and buffers, detaching observers before slot teardown.
 *
 * @param session non-null session handle.
 */
static void destroy_pools(Session* session) {
    if (session->views != nullptr) {
        for (u32 slot = pool_next(session->views, 0); slot != 0;
             slot = pool_next(session->views, slot)) {
            session_view_teardown(slab_get(session->views, slot));
        }
    }
    if (session->buffers != nullptr) {
        for (u32 slot = pool_next(session->buffers, 0); slot != 0;
             slot = pool_next(session->buffers, slot)) {
            session_clear_slot(slab_get(session->buffers, slot));
        }
    }
    slab_destroy(session->views);
    session->views = nullptr;
    slab_destroy(session->buffers);
    session->buffers = nullptr;
    slab_destroy(session->splits);
    session->splits = nullptr;
}

/**
 * allocate and initialize an empty session owning slab pools, jump list, and edit scratch.
 *
 * leaves out_session unchanged on error.
 *
 * @param allocator allocator used for all session-owned allocations.
 * @param out_session non-null output receiving the created session handle.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_create(Allocator allocator, Session** out_session) {
    assert(out_session != nullptr);
    Session* session = nullptr;
    TRY(allocator_new(allocator, Session, &session));
    session->allocator = allocator;
    session->next_buffer_identity = 1U;
    jumps_init(&session->jumps, allocator);
    ExecStatus status = change_set_create(allocator, &session->changes);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &session->undo_steps);
    }
    if (status == STATUS_OK) {
        status = init_pools(session);
    }
    if (status != STATUS_OK) {
        session_destroy(session);
        return status;
    }
    *out_session = session;
    return STATUS_OK;
}

/**
 * destroy all pools, observers, jump history, change set, undo scratch, and session storage.
 *
 * safely ignores null pointers.
 *
 * @param session session handle to tear down, or null for a no-op.
 */
void session_destroy(Session* session) {
    if (session == nullptr) {
        return;
    }
    Allocator allocator = session->allocator;
    destroy_pools(session);
    jumps_destroy(&session->jumps);
    change_set_destroy(session->changes);
    session->changes = nullptr;
    byte_buffer_destroy(session->undo_steps);
    session->undo_steps = nullptr;
    allocator_delete(allocator, Session, session);
}

/**
 * detach and unbind any attached syntax and grammar observers from a buffer slot.
 *
 * @param slot non-null buffer slot whose observers should be detached.
 */
void session_detach_obs(BufferSlot* slot) {
    assert(slot != nullptr);
    if (slot->syntax_attached) {
        if (slot->buf != nullptr) {
            buffer_detach_observer(slot->buf, slot->syntax_obs);
        }
        if (slot->syntax != nullptr) {
            syntax_cache_bind_buffer(slot->syntax, nullptr);
        }
        slot->syntax_obs = (BufferObserver){ 0 };
        slot->syntax_attached = false;
    }
    if (slot->grammar_attached) {
        if (slot->buf != nullptr) {
            buffer_detach_observer(slot->buf, slot->grammar_obs);
        }
        if (slot->gparse != nullptr) {
            grammar_parse_bind(slot->gparse, nullptr, nullptr);
        }
        slot->grammar_obs = (BufferObserver){ 0 };
        slot->grammar_attached = false;
    }
}

/**
 * bind and attach syntax cache and grammar parse observers onto a buffer slot.
 *
 * rolls back both registrations and clears bindings on error.
 *
 * @param slot non-null buffer slot with valid buffer, syntax, and grammar parse handles.
 * @param grammars non-null grammar registry bound to the grammar observer.
 * @return success status STATUS_OK, or an observer registration error.
 */
[[nodiscard]] ExecStatus session_attach_obs(BufferSlot* slot, GrammarRegistry* grammars) {
    assert(slot != nullptr);
    assert(grammars != nullptr);
    assert(slot->buf != nullptr);
    assert(slot->syntax != nullptr);
    assert(slot->gparse != nullptr);
    assert(!slot->syntax_attached);
    assert(!slot->grammar_attached);

    BufferObserver syntax_obs = syntax_cache_as_observer(slot->syntax, slot->buf);
    ExecStatus status = buffer_attach_observer(slot->buf, syntax_obs);
    if (status != STATUS_OK) {
        syntax_cache_bind_buffer(slot->syntax, nullptr);
        return status;
    }
    slot->syntax_obs = syntax_obs;
    slot->syntax_attached = true;

    grammar_parse_bind(slot->gparse, grammars, slot->buf);
    BufferObserver grammar_obs = grammar_parse_as_observer(slot->gparse);
    status = buffer_attach_observer(slot->buf, grammar_obs);
    if (status != STATUS_OK) {
        session_detach_obs(slot);
        return status;
    }
    slot->grammar_obs = grammar_obs;
    slot->grammar_attached = true;
    return STATUS_OK;
}

/**
 * allocate a buffer slot and initialize its syntax cache, grammar parse, and LSP doc state.
 *
 * @param session non-null session handle.
 * @param out_id non-null output receiving the allocated buffer identifier.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_alloc_slot(Session* session, BufferId* out_id) {
    assert(session != nullptr);
    assert(out_id != nullptr);
    if (session->next_buffer_identity == UINT64_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 slot_idx = 0;
    TRY(slab_alloc(session->buffers, &slot_idx));
    BufferSlot* slot = slab_get(session->buffers, slot_idx);
    ExecStatus status = syntax_cache_create(session->allocator, LEXER_PLAIN, &slot->syntax);
    if (status != STATUS_OK) {
        slab_free(session->buffers, slot_idx);
        return status;
    }
    status = grammar_parse_create(session->allocator, &slot->gparse);
    if (status != STATUS_OK) {
        syntax_cache_destroy(slot->syntax);
        slot->syntax = nullptr;
        slab_free(session->buffers, slot_idx);
        return status;
    }
    status = lsp_doc_create(session->allocator, &slot->lsp);
    if (status != STATUS_OK) {
        grammar_parse_destroy(slot->gparse);
        slot->gparse = nullptr;
        syntax_cache_destroy(slot->syntax);
        slot->syntax = nullptr;
        slab_free(session->buffers, slot_idx);
        return status;
    }
    slot->real_path = nullptr;
    slot->identity = session->next_buffer_identity;
    session->next_buffer_identity += 1U;
    words_init(&slot->words, session->allocator);
    gsign_slot_init(&slot->signs);
    *out_id = (BufferId){ .raw = slot_idx };
    return STATUS_OK;
}

/**
 * assign a fresh identity to a live buffer slot after its buffer is replaced.
 *
 * @param session owner of the buffer slab.
 * @param buffer live buffer identifier.
 * @return success or overflow when identities are exhausted.
 */
[[nodiscard]] ExecStatus session_refresh_identity(Session* session, BufferId buffer) {
    assert(session != nullptr);
    assert(session_buffer_live(session, buffer.raw));
    if (session->next_buffer_identity == UINT64_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    BufferSlot* slot = slab_get(session->buffers, buffer.raw);
    slot->identity = session->next_buffer_identity;
    session->next_buffer_identity += 1U;
    return STATUS_OK;
}

/**
 * release all fields of a buffer slot in safe observer-first teardown order.
 *
 * @param slot non-null buffer slot to clear.
 */
void session_clear_slot(BufferSlot* slot) {
    assert(slot != nullptr);
    session_detach_obs(slot);
    buffer_destroy(slot->buf);
    slot->buf = nullptr;
    byte_buffer_destroy(slot->real_path);
    slot->real_path = nullptr;
    syntax_cache_destroy(slot->syntax);
    slot->syntax = nullptr;
    grammar_parse_destroy(slot->gparse);
    slot->gparse = nullptr;
    lsp_doc_destroy(slot->lsp);
    slot->lsp = nullptr;
    words_destroy(&slot->words);
    gsign_slot_destroy(&slot->signs);
}

/**
 * release a buffer slot back to the slab pool after clearing its owned fields.
 *
 * @param session non-null session handle.
 * @param id buffer identifier to release.
 */
void session_free_slot(Session* session, BufferId id) {
    assert(session != nullptr);
    session_clear_slot(slab_get(session->buffers, id.raw));
    slab_free(session->buffers, id.raw);
}

/**
 * return a mutable buffer slot pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live buffer identifier.
 * @return pointer to the buffer slot, valid until pool mutation.
 */
BufferSlot* session_buffer_mut(Session* session, BufferId id) {
    assert(session != nullptr);
    return slab_get(session->buffers, id.raw);
}

/**
 * return an immutable buffer slot pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live buffer identifier.
 * @return read-only pointer to the buffer slot, valid until pool mutation.
 */
const BufferSlot* session_buffer_ref(const Session* session, BufferId id) {
    assert(session != nullptr);
    return slab_get_const(session->buffers, id.raw);
}

/**
 * report whether raw_id names a live buffer slot.
 *
 * @param session non-null session handle.
 * @param raw_id raw buffer slot index to check.
 * @return true when the slot is live.
 */
[[nodiscard]] bool session_buffer_live(const Session* session, u32 raw_id) {
    assert(session != nullptr);
    return slab_is_live(session->buffers, raw_id);
}

/**
 * return the current slot capacity bound for the buffer slab pool.
 *
 * @param session non-null session handle.
 * @return exclusive upper bound for buffer slot indices.
 */
[[nodiscard]] u32 session_buffer_cap(const Session* session) {
    assert(session != nullptr);
    return slab_capacity(session->buffers);
}

/**
 * return the count of live buffers in the session.
 *
 * @param session non-null session handle.
 * @return number of open buffers.
 */
[[nodiscard]] u32 session_buffer_count(const Session* session) {
    assert(session != nullptr);
    return slab_live_count(session->buffers);
}

/**
 * walk live buffer identifiers in slot order.
 *
 * @param session non-null session handle.
 * @param after previous buffer identifier, or BUFFER_NULL for the first live buffer.
 * @return next live buffer identifier, or BUFFER_NULL at the end.
 */
[[nodiscard]] BufferId session_next_buffer(const Session* session, BufferId after) {
    assert(session != nullptr);
    return (BufferId){ .raw = pool_next(session->buffers, after.raw) };
}

/**
 * cycle forward or backward through live buffers, wrapping around ends.
 *
 * @param session non-null session handle.
 * @param from starting buffer identifier.
 * @param forward true to move forward, false to move backward.
 * @return next buffer identifier in cycle order.
 */
[[nodiscard]] BufferId session_buffer_cycle(const Session* session, BufferId from, bool forward) {
    assert(session != nullptr);
    u32 next = 0;
    if (forward) {
        next = pool_next(session->buffers, from.raw);
    } else {
        next = pool_prev(session->buffers, from.raw);
    }
    if (next == 0) {
        if (forward) {
            next = pool_next(session->buffers, 0);
        } else {
            next = pool_prev(session->buffers, slab_capacity(session->buffers));
        }
    }
    return (BufferId){ .raw = next };
}

/**
 * find a live buffer matching a resolved real path.
 *
 * @param session non-null session handle.
 * @param real_path symlink-resolved absolute path to match.
 * @return matching buffer identifier, or BUFFER_NULL when absent.
 */
[[nodiscard]] BufferId session_find_path(const Session* session, ByteSlice real_path) {
    assert(session != nullptr);
    for (BufferId id = session_next_buffer(session, BUFFER_NULL); !buffer_id_is_null(id);
         id = session_next_buffer(session, id)) {
        ByteSlice have = byte_buffer_slice(session_buffer_ref(session, id)->real_path);
        if (have.len > 0 && slice_eq(have, real_path)) {
            return id;
        }
    }
    return BUFFER_NULL;
}

/**
 * report whether a buffer has unsaved edits or format changes.
 *
 * @param session non-null session handle.
 * @param id live buffer identifier.
 * @return true when the buffer is dirty.
 */
[[nodiscard]] bool session_buffer_dirty(const Session* session, BufferId id) {
    assert(session != nullptr);
    const BufferSlot* slot = session_buffer_ref(session, id);
    if (slot->group_open && change_set_count(buffer_open_changes(slot->buf)) > 0) {
        return true;
    }
    if (buffer_format_dirty(slot->buf)) {
        return true;
    }
    UndoId current = undo_tree_current(buffer_undo_tree(slot->buf));
    return !undo_id_eq(current, buffer_saved_undo(slot->buf));
}

/**
 * release selection, goal column, and layout cache resources owned by a view.
 *
 * @param view non-null view to tear down.
 */
void session_view_teardown(View* view) {
    assert(view != nullptr);
    sel_set_destroy(view->sel);
    view->sel = nullptr;
    goal_cols_destroy(&view->goals);
    layout_cache_destroy(view->cache);
    view->cache = nullptr;
}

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
) {
    assert(buffer != nullptr);
    assert(out_set != nullptr);
    SelectionSet* set = nullptr;
    ExecStatus status = sel_set_create(allocator, &set);
    if (status == STATUS_OK) {
        status = sel_set_push(set, sel_point(0));
    }
    if (status == STATUS_OK) {
        status = sel_collapse_cursor(buffer, set);
    }
    if (status != STATUS_OK) {
        sel_set_destroy(set);
        return status;
    }
    *out_set = set;
    return STATUS_OK;
}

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
) {
    assert(session != nullptr);
    assert(view != nullptr);
    *view = (View){
        .buffer = buffer,
        .cfg = layout,
    };
    goal_cols_init(&view->goals, session->allocator);
    ExecStatus status = layout_cache_create(session->allocator, &view->cache);
    if (status == STATUS_OK) {
        status = session_fresh_sel(
            session->allocator, session_buffer_ref(session, buffer)->buf, &view->sel
        );
    }
    if (status == STATUS_OK) {
        status = goal_cols_reset(&view->goals, 1);
    }
    if (status != STATUS_OK) {
        session_view_teardown(view);
    }
    return status;
}

/**
 * initialize a view by cloning buffer, config, anchor, and selections from source.
 *
 * @param session non-null session handle.
 * @param view non-null destination view storage.
 * @param source non-null source view to clone.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_view_copy(Session* session, View* view, const View* source) {
    assert(session != nullptr);
    assert(view != nullptr);
    assert(source != nullptr);
    *view = (View){
        .buffer = source->buffer,
        .cfg = source->cfg,
        .anchor = source->anchor,
    };
    goal_cols_init(&view->goals, session->allocator);
    ExecStatus status = layout_cache_create(session->allocator, &view->cache);
    if (status == STATUS_OK) {
        status = sel_set_clone(session->allocator, source->sel, &view->sel);
    }
    if (status == STATUS_OK) {
        status = goal_cols_reset(&view->goals, sel_set_count(view->sel));
    }
    if (status != STATUS_OK) {
        session_view_teardown(view);
    }
    return status;
}

/**
 * allocate a view slot from the session slab pool.
 *
 * @param session non-null session handle.
 * @param out_id non-null output receiving the allocated view identifier.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_alloc_view(Session* session, ViewId* out_id) {
    assert(session != nullptr);
    assert(out_id != nullptr);
    u32 slot = 0;
    ExecStatus status = slab_alloc(session->views, &slot);
    if (status == STATUS_OK) {
        *out_id = (ViewId){ .raw = slot };
    }
    return status;
}

/**
 * return a view slot to the session slab pool without tearing down view fields.
 *
 * @param session non-null session handle.
 * @param id view identifier to return.
 */
void session_free_view(Session* session, ViewId id) {
    assert(session != nullptr);
    slab_free(session->views, id.raw);
}

/**
 * return a mutable view pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live view identifier.
 * @return pointer to the view, valid until pool mutation.
 */
View* session_view_mut(Session* session, ViewId id) {
    assert(session != nullptr);
    return slab_get(session->views, id.raw);
}

/**
 * return an immutable view pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live view identifier.
 * @return read-only pointer to the view, valid until pool mutation.
 */
const View* session_view_ref(const Session* session, ViewId id) {
    assert(session != nullptr);
    return slab_get_const(session->views, id.raw);
}

/**
 * report whether raw_id names a live view slot.
 *
 * @param session non-null session handle.
 * @param raw_id raw view slot index to check.
 * @return true when the slot is live.
 */
[[nodiscard]] bool session_view_live(const Session* session, u32 raw_id) {
    assert(session != nullptr);
    return slab_is_live(session->views, raw_id);
}

/**
 * return the count of live views in the session.
 *
 * @param session non-null session handle.
 * @return number of open views.
 */
[[nodiscard]] u32 session_view_count(const Session* session) {
    assert(session != nullptr);
    return slab_live_count(session->views);
}

/**
 * walk live view identifiers in creation slot order.
 *
 * @param session non-null session handle.
 * @param after previous view identifier, or VIEW_NULL for the first live view.
 * @return next live view identifier, or VIEW_NULL at the end.
 */
[[nodiscard]] ViewId session_next_view(const Session* session, ViewId after) {
    assert(session != nullptr);
    return (ViewId){ .raw = pool_next(session->views, after.raw) };
}

/**
 * return the currently focused view identifier.
 *
 * @param session non-null session handle.
 * @return focused view identifier, or VIEW_NULL before first view creation.
 */
[[nodiscard]] ViewId session_focus(const Session* session) {
    assert(session != nullptr);
    return session->focus;
}

/**
 * update the currently focused view identifier.
 *
 * @param session non-null session handle.
 * @param view live view identifier to focus.
 */
void session_set_focus(Session* session, ViewId view) {
    assert(session != nullptr);
    if (!view_id_eq(session->focus, view)) {
        if (session_view_live(session, session->focus.raw)) {
            session_view_mut(session, session->focus)->ast_hist.len = 0U;
        }
        if (session_view_live(session, view.raw)) {
            session_view_mut(session, view)->ast_hist.len = 0U;
        }
    }
    session->focus = view;
}

/**
 * return the currently focused mutable view.
 *
 * @param session non-null session handle.
 * @return pointer to the focused view.
 */
View* session_focused_view(Session* session) {
    assert(session != nullptr);
    return session_view_mut(session, session->focus);
}

/**
 * return the currently focused immutable view.
 *
 * @param session non-null session handle.
 * @return read-only pointer to the focused view.
 */
const View* session_focused_view_ref(const Session* session) {
    assert(session != nullptr);
    return session_view_ref(session, session->focus);
}

/**
 * return the buffer slot displayed by the currently focused view.
 *
 * @param session non-null session handle.
 * @return pointer to the focused buffer slot.
 */
BufferSlot* session_focused_buffer(Session* session) {
    assert(session != nullptr);
    return session_buffer_mut(session, session_focused_view(session)->buffer);
}

/**
 * return the immutable buffer slot displayed by the currently focused view.
 *
 * @param session non-null session handle.
 * @return read-only pointer to the focused buffer slot.
 */
const BufferSlot* session_focused_buffer_ref(const Session* session) {
    assert(session != nullptr);
    return session_buffer_ref(session, session_focused_view_ref(session)->buffer);
}

/**
 * invalidate layout caches on every live view in the session.
 *
 * @param session non-null session handle.
 */
void session_clear_caches(Session* session) {
    assert(session != nullptr);
    for (u32 slot = pool_next(session->views, 0); slot != 0;
         slot = pool_next(session->views, slot)) {
        View* view = slab_get(session->views, slot);
        layout_cache_invalidate_all(view->cache);
    }
}

/**
 * update character width mode across all live views and invalidate layout caches.
 *
 * @param session non-null session handle.
 * @param mode character width calculation mode to apply.
 */
void session_set_width(Session* session, WidthMode mode) {
    assert(session != nullptr);
    for (u32 slot = pool_next(session->views, 0); slot != 0;
         slot = pool_next(session->views, slot)) {
        View* view = slab_get(session->views, slot);
        view->cfg.width_mode = mode;
        layout_cache_invalidate_all(view->cache);
    }
}

/**
 * propagate an updated tabstop setting to all views displaying slot.
 *
 * @param session non-null session handle.
 * @param slot non-null buffer slot whose tabstop changed.
 * @param tabstop updated tabstop width in columns.
 */
void session_sync_tabstop(Session* session, const BufferSlot* slot, u8 tabstop) {
    assert(session != nullptr);
    assert(slot != nullptr);
    for (u32 view_slot = pool_next(session->views, 0); view_slot != 0;
         view_slot = pool_next(session->views, view_slot)) {
        View* view = slab_get(session->views, view_slot);
        if (session_buffer_ref(session, view->buffer) == slot) {
            view->cfg.tabstop = tabstop;
            layout_cache_invalidate_all(view->cache);
        }
    }
}

/**
 * allocate a split node slot from the session slab pool.
 *
 * @param session non-null session handle.
 * @param out_id non-null output receiving the allocated split identifier.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus session_alloc_split(Session* session, SplitId* out_id) {
    assert(session != nullptr);
    assert(out_id != nullptr);
    u32 slot = 0;
    ExecStatus status = slab_alloc(session->splits, &slot);
    if (status == STATUS_OK) {
        *out_id = (SplitId){ .raw = slot };
    }
    return status;
}

/**
 * return a split node slot to the session slab pool.
 *
 * @param session non-null session handle.
 * @param id split node identifier to release.
 */
void session_free_split(Session* session, SplitId id) {
    assert(session != nullptr);
    slab_free(session->splits, id.raw);
}

/**
 * return a mutable split node pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live split node identifier.
 * @return pointer to the split node, valid until pool mutation.
 */
SplitNode* session_split_mut(Session* session, SplitId id) {
    assert(session != nullptr);
    return slab_get(session->splits, id.raw);
}

/**
 * return an immutable split node pointer by identifier.
 *
 * @param session non-null session handle.
 * @param id live split node identifier.
 * @return read-only pointer to the split node, valid until pool mutation.
 */
const SplitNode* session_split_ref(const Session* session, SplitId id) {
    assert(session != nullptr);
    return slab_get_const(session->splits, id.raw);
}

/**
 * report whether raw_id names a live split node slot.
 *
 * @param session non-null session handle.
 * @param raw_id raw split slot index to check.
 * @return true when the slot is live.
 */
[[nodiscard]] bool session_split_live(const Session* session, u32 raw_id) {
    assert(session != nullptr);
    return slab_is_live(session->splits, raw_id);
}

/**
 * return the current slot capacity bound for the split slab pool.
 *
 * @param session non-null session handle.
 * @return exclusive upper bound for split slot indices.
 */
[[nodiscard]] u32 session_split_cap(const Session* session) {
    assert(session != nullptr);
    return slab_capacity(session->splits);
}

/**
 * return the count of live split nodes in the session.
 *
 * @param session non-null session handle.
 * @return number of live split nodes.
 */
[[nodiscard]] u32 session_split_count(const Session* session) {
    assert(session != nullptr);
    return slab_live_count(session->splits);
}

/**
 * walk live split node identifiers in slot order.
 *
 * @param session non-null session handle.
 * @param after previous split identifier, or SPLIT_NULL for the first live split node.
 * @return next live split identifier, or SPLIT_NULL at the end.
 */
[[nodiscard]] SplitId session_next_split(const Session* session, SplitId after) {
    assert(session != nullptr);
    return (SplitId){ .raw = pool_next(session->splits, after.raw) };
}

/**
 * return the current root split node identifier.
 *
 * @param session non-null session handle.
 * @return root split identifier, or SPLIT_NULL before first view creation.
 */
[[nodiscard]] SplitId session_root(const Session* session) {
    assert(session != nullptr);
    return session->root;
}

/**
 * update the root split node identifier.
 *
 * @param session non-null session handle.
 * @param root new root split node identifier.
 */
void session_set_root(Session* session, SplitId root) {
    assert(session != nullptr);
    session->root = root;
}

/**
 * return the mutable jump list owned by the session.
 *
 * @param session non-null session handle.
 * @return pointer to the jump list.
 */
JumpList* session_jumps(Session* session) {
    assert(session != nullptr);
    return &session->jumps;
}

/**
 * return the mutable reusable change set owned by the session.
 *
 * @param session non-null session handle.
 * @return pointer to the change set.
 */
ChangeSet* session_changes(Session* session) {
    assert(session != nullptr);
    return session->changes;
}

/**
 * return the immutable reusable change set owned by the session.
 *
 * @param session non-null session handle.
 * @return read-only pointer to the change set.
 */
const ChangeSet* session_changes_ref(const Session* session) {
    assert(session != nullptr);
    return session->changes;
}

/**
 * replace the session-owned change set, destroying the previous instance.
 *
 * @param session non-null session handle.
 * @param replacement newly allocated change set transferred to session ownership.
 */
void session_replace_changes(Session* session, ChangeSet* replacement) {
    assert(session != nullptr);
    change_set_destroy(session->changes);
    session->changes = replacement;
}

/**
 * return the reusable undo step scratch buffer owned by the session.
 *
 * @param session non-null session handle.
 * @return pointer to the undo step byte buffer.
 */
ByteBuffer* session_undo_steps(Session* session) {
    assert(session != nullptr);
    return session->undo_steps;
}
