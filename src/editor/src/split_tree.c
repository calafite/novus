/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "workspace_internal.h"

#include "core/slab.h"
#include "tree.h"
#include "term/layout.h"

#include <assert.h>

typedef struct {
    bool beyond;
    u32 distance;
    u32 overlap;
    u32 position;
} FocusCandidate;

/**
 * look up a mutable split node by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live split node identifier.
 * @return pointer to the split node.
 */
SplitNode* ws_split_node(Workspace* workspace, SplitId id) {
    assert(workspace != nullptr);
    return ws_node_mut(workspace, id);
}

/**
 * look up an immutable split node by identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id live split node identifier.
 * @return read-only pointer to the split node.
 */
const SplitNode* ws_split_node_const(const Workspace* workspace, SplitId id) {
    assert(workspace != nullptr);
    return ws_node_ref(workspace, id);
}

/**
 * clamp a 32-bit dimension value into the unsigned 16-bit range.
 *
 * @param value dimension value to saturate.
 * @return value saturated to UINT16_MAX.
 */
static u16 clamp_u16(u32 value) {
    return u16_from_u32(min_u32(value, UINT16_MAX));
}

/**
 * return a zero-sized rectangle anchored at the origin of rect.
 *
 * @param rect source rectangle providing origin coordinates.
 * @return collapsed rectangle at the same origin.
 */
static ViewRect rect_zero(ViewRect rect) {
    return (ViewRect){ .x = rect.x, .y = rect.y, .w = 0, .h = 0 };
}

/**
 * descend left pointers to the first leaf in the subtree rooted at id.
 *
 * @param workspace non-null workspace handle.
 * @param id root split node of the subtree.
 * @return leftmost leaf split identifier.
 */
static SplitId first_leaf(const Workspace* workspace, SplitId id) {
    SplitId current = id;
    while (ws_node_ref(workspace, current)->kind != SPLIT_LEAF) {
        current = ws_node_ref(workspace, current)->first;
    }
    return current;
}

/**
 * descend right pointers to the last leaf in the subtree rooted at id.
 *
 * @param workspace non-null workspace handle.
 * @param id root split node of the subtree.
 * @return rightmost leaf split identifier.
 */
static SplitId last_leaf(const Workspace* workspace, SplitId id) {
    SplitId current = id;
    while (ws_node_ref(workspace, current)->kind != SPLIT_LEAF) {
        current = ws_node_ref(workspace, current)->second;
    }
    return current;
}

/**
 * advance one step in preorder traversal across the split tree.
 *
 * @param workspace non-null workspace handle.
 * @param id current split node identifier.
 * @return next preorder node identifier, or SPLIT_NULL at the end.
 */
static SplitId preorder_next(const Workspace* workspace, SplitId id) {
    const SplitNode* node = ws_node_ref(workspace, id);
    if (node->kind != SPLIT_LEAF) {
        return node->first;
    }
    SplitId current = id;
    while (!split_id_eq(current, session_root(workspace->session))) {
        SplitId parent = ws_node_ref(workspace, current)->parent;
        if (split_id_eq(ws_node_ref(workspace, parent)->first, current)) {
            return ws_node_ref(workspace, parent)->second;
        }
        current = parent;
    }
    return SPLIT_NULL;
}

/**
 * find the next leaf split node following id in left-to-right preorder.
 *
 * @param workspace non-null workspace handle.
 * @param id starting split node identifier.
 * @return next leaf split identifier, or SPLIT_NULL at the end.
 */
static SplitId next_leaf(const Workspace* workspace, SplitId id) {
    SplitId current = preorder_next(workspace, id);
    while (!split_id_is_null(current)) {
        if (ws_node_ref(workspace, current)->kind == SPLIT_LEAF) {
            break;
        }
        current = preorder_next(workspace, current);
    }
    return current;
}

/**
 * find the previous leaf split node preceding id in left-to-right preorder.
 *
 * @param workspace non-null workspace handle.
 * @param id starting split node identifier.
 * @return previous leaf split identifier, or SPLIT_NULL at the beginning.
 */
static SplitId prev_leaf(const Workspace* workspace, SplitId id) {
    SplitId current = id;
    while (!split_id_eq(current, session_root(workspace->session))) {
        SplitId parent = ws_node_ref(workspace, current)->parent;
        if (split_id_eq(ws_node_ref(workspace, parent)->second, current)) {
            return last_leaf(workspace, ws_node_ref(workspace, parent)->first);
        }
        current = parent;
    }
    return SPLIT_NULL;
}

/**
 * compute minimum dimensions and focus propagation flag for one split node.
 *
 * @param workspace non-null workspace handle.
 * @param node non-null split node whose children are already measured.
 */
static void measure_node(Workspace* workspace, SplitNode* node) {
    if (node->kind == SPLIT_LEAF) {
        node->min_w = WS_MIN_VIEW_COLS;
        node->min_h = WS_MIN_VIEW_ROWS;
        node->has_focus = view_id_eq(node->view, session_focus(workspace->session));
        return;
    }
    const SplitNode* first = ws_node_ref(workspace, node->first);
    const SplitNode* second = ws_node_ref(workspace, node->second);
    node->has_focus = first->has_focus || second->has_focus;
    if (node->kind == SPLIT_VERTICAL) {
        node->min_w = clamp_u16(static_cast(u32, first->min_w) + 1U + second->min_w);
        node->min_h = u16_from_u32(max_u32(first->min_h, second->min_h));
        return;
    }
    node->min_w = u16_from_u32(max_u32(first->min_w, second->min_w));
    node->min_h = clamp_u16(static_cast(u32, first->min_h) + second->min_h);
}

/**
 * perform an iterative postorder measurement pass across the split tree.
 *
 * @param workspace non-null workspace handle.
 */
static void measure_tree(Workspace* workspace) {
    SplitId current = first_leaf(workspace, session_root(workspace->session));
    for (;;) {
        SplitNode* node = ws_node_mut(workspace, current);
        measure_node(workspace, node);
        if (split_id_eq(current, session_root(workspace->session))) {
            return;
        }
        SplitId parent = node->parent;
        if (split_id_eq(ws_node_ref(workspace, parent)->first, current)) {
            current = first_leaf(workspace, ws_node_ref(workspace, parent)->second);
        } else {
            current = parent;
        }
    }
}

/**
 * collapse a tight split so whichever child holds focus receives the full rect.
 *
 * @param rect available parent rectangle.
 * @param first first child node to assign.
 * @param second second child node to assign.
 */
static void collapse_split(ViewRect rect, SplitNode* first, SplitNode* second) {
    bool second_wins = second->has_focus && !first->has_focus;
    if (second_wins) {
        first->rect = rect_zero(rect);
        second->rect = rect;
        return;
    }
    first->rect = rect;
    second->rect = rect_zero(rect);
}

/**
 * place two children side by side with a one-column vertical divider when wide enough.
 *
 * @param node parent vertical split node.
 * @param first left child node.
 * @param second right child node.
 */
static void place_vertical(SplitNode* node, SplitNode* first, SplitNode* second) {
    ViewRect rect = node->rect;
    node->has_border = false;
    u32 needed = static_cast(u32, first->min_w) + 1U + second->min_w;
    if (static_cast(u32, rect.w) >= needed) {
        u32 avail = static_cast(u32, rect.w) - 1U;
        u32 first_w = (avail * node->ratio) / WS_RATIO_DEN;
        first_w = max_u32(first_w, first->min_w);
        first_w = min_u32(first_w, avail - second->min_w);
        first->rect = (ViewRect){
            .x = rect.x,
            .y = rect.y,
            .w = u16_from_u32(first_w),
            .h = rect.h,
        };
        second->rect = (ViewRect){
            .x = u16_from_u32(static_cast(u32, rect.x) + first_w + 1U),
            .y = rect.y,
            .w = u16_from_u32(avail - first_w),
            .h = rect.h,
        };
        node->has_border = true;
        node->border_x = u16_from_u32(static_cast(u32, rect.x) + first_w);
        return;
    }
    collapse_split(rect, first, second);
}

/**
 * stack two children vertically without an extra divider row when tall enough.
 *
 * @param node parent horizontal split node.
 * @param first upper child node.
 * @param second lower child node.
 */
static void place_horizontal(SplitNode* node, SplitNode* first, SplitNode* second) {
    ViewRect rect = node->rect;
    node->has_border = false;
    u32 needed = static_cast(u32, first->min_h) + second->min_h;
    if (static_cast(u32, rect.h) >= needed) {
        u32 first_h = (static_cast(u32, rect.h) * node->ratio) / WS_RATIO_DEN;
        first_h = max_u32(first_h, first->min_h);
        first_h = min_u32(first_h, static_cast(u32, rect.h) - second->min_h);
        first->rect = (ViewRect){
            .x = rect.x,
            .y = rect.y,
            .w = rect.w,
            .h = u16_from_u32(first_h),
        };
        second->rect = (ViewRect){
            .x = rect.x,
            .y = u16_from_u32(static_cast(u32, rect.y) + first_h),
            .w = rect.w,
            .h = u16_from_u32(static_cast(u32, rect.h) - first_h),
        };
        return;
    }
    collapse_split(rect, first, second);
}

/**
 * propagate a split node's assigned rectangle into its leaf view or child nodes.
 *
 * @param workspace non-null workspace handle.
 * @param node non-null split node to place.
 */
static void place_node(Workspace* workspace, SplitNode* node) {
    if (node->kind == SPLIT_LEAF) {
        ws_view(workspace, node->view)->rect = node->rect;
        return;
    }
    SplitNode* first = ws_node_mut(workspace, node->first);
    SplitNode* second = ws_node_mut(workspace, node->second);
    if (node->rect.w == 0 || node->rect.h == 0) {
        node->has_border = false;
        first->rect = rect_zero(node->rect);
        second->rect = rect_zero(node->rect);
        return;
    }
    if (node->kind == SPLIT_VERTICAL) {
        place_vertical(node, first, second);
    } else {
        place_horizontal(node, first, second);
    }
}

/**
 * compute the number of top rows consumed by the tabline.
 *
 * @param workspace non-null workspace handle.
 * @return zero or one tabline row.
 */
static u16 tabline_rows(const Workspace* workspace) {
    u32 fixed = static_cast(u32, workspace->view_dims.reserved_rows) + 1U + WS_MIN_VIEW_ROWS;
    if (workspace->view_dims.rows < fixed) {
        return 0;
    }
    switch (workspace->options.ui.tabline) {
    case TABLINE_ALWAYS:
        return 1;
    case TABLINE_NEVER:
        return 0;
    case TABLINE_MULTIPLE:
        if (ws_buffer_count(workspace) > 1U) {
            return 1;
        }
        return 0;
    }
    return 0;
}

/**
 * recompute split-tree minimum sizes, divider borders, and view rectangles.
 *
 * @param workspace non-null workspace handle.
 */
void ws_relayout(Workspace* workspace) {
    assert(workspace != nullptr);
    measure_tree(workspace);
    workspace->view_dims.top_rows = tabline_rows(workspace);
    u32 taken =
        static_cast(u32, workspace->view_dims.reserved_rows) + workspace->view_dims.top_rows;
    u16 area_h = 0;
    if (workspace->view_dims.rows > taken) {
        area_h = u16_from_u32(static_cast(u32, workspace->view_dims.rows) - taken);
    }
    workspace->view_dims.tree_cols = tree_effective_cols(workspace);
    if (workspace->view_dims.tree_cols == 0) {
        workspace->tree.focused = false;
    }
    u16 left = 0;
    if (workspace->view_dims.tree_cols > 0) {
        left = u16_from_u32(static_cast(u32, workspace->view_dims.tree_cols) + 1U);
    }
    ws_node_mut(workspace, session_root(workspace->session))->rect = (ViewRect){
        .x = left,
        .y = workspace->view_dims.top_rows,
        .w = u16_from_u32(static_cast(u32, workspace->view_dims.cols) - left),
        .h = area_h,
    };
    SplitId current = session_root(workspace->session);
    while (!split_id_is_null(current)) {
        place_node(workspace, ws_node_mut(workspace, current));
        current = preorder_next(workspace, current);
    }
}

/**
 * recompute layout if the tabline row visibility changed after buffer pool mutations.
 *
 * @param workspace non-null workspace handle.
 */
void ws_sync_tabline(Workspace* workspace) {
    if (split_id_is_null(session_root(workspace->session))) {
        return;
    }
    if (tabline_rows(workspace) != workspace->view_dims.top_rows) {
        ws_relayout(workspace);
    }
}

/**
 * compute a view's editable text area excluding its bottom status row.
 *
 * @param view non-null view handle.
 * @return text rectangle for rendering buffer lines.
 */
ViewRect ws_view_rect(const View* view) {
    assert(view != nullptr);
    u16 height = 0;
    if (view->rect.h > 0) {
        height = u16_from_u32(static_cast(u32, view->rect.h) - 1U);
    }
    return (ViewRect){
        .x = view->rect.x,
        .y = view->rect.y,
        .w = view->rect.w,
        .h = height,
    };
}

/**
 * report whether a view currently has a non-empty layout rectangle.
 *
 * @param view non-null view handle.
 * @return true when both width and height are positive.
 */
bool ws_view_visible(const View* view) {
    assert(view != nullptr);
    return view->rect.w > 0 && view->rect.h > 0;
}

/**
 * cycle forward or backward through views in split-tree order, wrapping around ends.
 *
 * @param workspace non-null workspace handle.
 * @param from starting view identifier.
 * @param forward true to move forward, false to move backward.
 * @return next view identifier in split-tree order.
 */
ViewId ws_view_cycle(const Workspace* workspace, ViewId from, bool forward) {
    assert(workspace != nullptr);
    SplitId leaf = ws_view_const(workspace, from)->leaf;
    SplitId next = SPLIT_NULL;
    if (forward) {
        next = next_leaf(workspace, leaf);
    } else {
        next = prev_leaf(workspace, leaf);
    }
    if (split_id_is_null(next)) {
        if (forward) {
            next = first_leaf(workspace, session_root(workspace->session));
        } else {
            next = last_leaf(workspace, session_root(workspace->session));
        }
    }
    return ws_node_ref(workspace, next)->view;
}

/**
 * allocate a split node slot from the workspace slab pool.
 *
 * @param workspace non-null workspace handle.
 * @param out_id non-null output receiving the allocated split identifier.
 * @return success status STATUS_OK, or an allocation error.
 */
static ExecStatus alloc_node(Workspace* workspace, SplitId* out_id) {
    return session_alloc_split(workspace->session, out_id);
}

typedef struct {
    SplitId old_child;
    SplitId new_child;
} ChildSwap;

/**
 * replace one child edge on a parent split node, or update the root when parent is null.
 *
 * @param workspace non-null workspace handle.
 * @param parent parent split node identifier, or SPLIT_NULL for root replacement.
 * @param swap previous and replacement child split identifiers.
 */
static void replace_child(Workspace* workspace, SplitId parent, ChildSwap swap) {
    if (split_id_is_null(parent)) {
        session_set_root(workspace->session, swap.new_child);
        return;
    }
    SplitNode* node = ws_node_mut(workspace, parent);
    if (split_id_eq(node->first, swap.old_child)) {
        node->first = swap.new_child;
    } else {
        node->second = swap.new_child;
    }
}

/**
 * allocate the initial root leaf and focused view when opening a workspace.
 *
 * @param workspace non-null workspace handle.
 * @param buffer live initial buffer identifier.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_first_view(Workspace* workspace, BufferId buffer) {
    ViewId id = VIEW_NULL;
    SplitId leaf = SPLIT_NULL;
    TRY(session_alloc_view(workspace->session, &id));
    ExecStatus status = alloc_node(workspace, &leaf);
    if (status != STATUS_OK) {
        session_free_view(workspace->session, id);
        return status;
    }
    LayoutConfig layout = ws_buffer_layout(workspace, ws_slot_mut(workspace, buffer));
    status = session_view_fresh(workspace->session, ws_view(workspace, id), buffer, layout);
    if (status != STATUS_OK) {
        session_free_view(workspace->session, id);
        session_free_split(workspace->session, leaf);
        return status;
    }
    ws_view(workspace, id)->leaf = leaf;
    *ws_node_mut(workspace, leaf) = (SplitNode){
        .kind = SPLIT_LEAF,
        .view = id,
        .ratio = WS_RATIO_HALF,
    };
    session_set_root(workspace->session, leaf);
    session_set_focus(workspace->session, id);
    return STATUS_OK;
}

/**
 * allocate one view slot and two split node slots for a new split.
 *
 * @param workspace non-null workspace handle.
 * @param out_view non-null output receiving the new view slab index.
 * @param out_inner non-null output receiving the new inner split identifier.
 * @param out_leaf non-null output receiving the new leaf split identifier.
 * @return success status STATUS_OK, or an allocation error with rolled back slots.
 */
static ExecStatus alloc_split(
    Workspace* workspace,
    ViewId* out_view,
    SplitId* out_inner,
    SplitId* out_leaf
) {
    TRY(session_alloc_view(workspace->session, out_view));
    ExecStatus status = alloc_node(workspace, out_inner);
    if (status != STATUS_OK) {
        session_free_view(workspace->session, *out_view);
        return status;
    }
    status = alloc_node(workspace, out_leaf);
    if (status != STATUS_OK) {
        session_free_split(workspace->session, *out_inner);
        session_free_view(workspace->session, *out_view);
    }
    return status;
}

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
) {
    assert(workspace != nullptr);
    assert(kind != SPLIT_LEAF);
    ViewId new_id = VIEW_NULL;
    SplitId inner = SPLIT_NULL;
    SplitId leaf = SPLIT_NULL;
    TRY(alloc_split(workspace, &new_id, &inner, &leaf));
    View* source = ws_view(workspace, view);
    View* target = ws_view(workspace, new_id);
    ExecStatus status = STATUS_OK;
    if (buffer_id_is_null(buffer) || buffer_id_eq(buffer, source->buffer)) {
        status = session_view_copy(workspace->session, target, source);
    } else {
        LayoutConfig saved_cfg = source->cfg;
        LayoutConfig layout = ws_buffer_layout(workspace, ws_slot_mut(workspace, buffer));
        status = session_view_fresh(workspace->session, target, buffer, layout);
        if (status == STATUS_OK) {
            target->cfg = saved_cfg;
            target->cfg.tabstop = layout.tabstop;
        }
    }
    if (status != STATUS_OK) {
        session_free_view(workspace->session, new_id);
        session_free_split(workspace->session, inner);
        session_free_split(workspace->session, leaf);
        return status;
    }
    SplitId old_leaf = source->leaf;
    SplitId parent = ws_node_mut(workspace, old_leaf)->parent;
    *ws_node_mut(workspace, inner) = (SplitNode){
        .kind = kind,
        .ratio = WS_RATIO_HALF,
        .parent = parent,
        .first = old_leaf,
        .second = leaf,
    };
    *ws_node_mut(workspace, leaf) = (SplitNode){
        .kind = SPLIT_LEAF,
        .parent = inner,
        .view = new_id,
    };
    ChildSwap swap = { .old_child = old_leaf, .new_child = inner };
    replace_child(workspace, parent, swap);
    ws_node_mut(workspace, old_leaf)->parent = inner;
    target->leaf = leaf;
    if (out_view != nullptr) {
        *out_view = new_id;
    }
    session_set_focus(workspace->session, new_id);
    WsEvent focus_evt = {
        .kind = WS_EVT_FOCUS_CHANGED,
        .buffer = target->buffer,
        .view = new_id,
        .path = slice_empty(),
    };
    ws_bus_emit(workspace->bus, &focus_evt);
    ws_reset_command(workspace);
    ws_relayout(workspace);
    return STATUS_OK;
}

/**
 * close a view and collapse its parent split node into the sibling subtree.
 *
 * @param workspace non-null workspace handle.
 * @param view live view identifier to close.
 * @return success status STATUS_OK, or STATUS_ERR_BUSY when attempting to close the last view.
 */
[[nodiscard]] ExecStatus ws_close_view(Workspace* workspace, ViewId view) {
    assert(workspace != nullptr);
    assert(!ws_slot_mut(workspace, ws_view(workspace, view)->buffer)->group_open);
    SplitId leaf = ws_view(workspace, view)->leaf;
    SplitId parent = ws_node_mut(workspace, leaf)->parent;
    if (split_id_is_null(parent)) {
        return STATUS_ERR_BUSY;
    }
    const SplitNode* node = ws_node_ref(workspace, parent);
    SplitId sibling = node->first;
    if (split_id_eq(node->first, leaf)) {
        sibling = node->second;
    }
    SplitId grand = node->parent;
    ChildSwap swap = { .old_child = parent, .new_child = sibling };
    replace_child(workspace, grand, swap);
    ws_node_mut(workspace, sibling)->parent = grand;
    session_free_split(workspace->session, (SplitId){ .raw = leaf.raw });
    session_free_split(workspace->session, (SplitId){ .raw = parent.raw });
    ws_drop_view(workspace, view);
    if (view_id_eq(session_focus(workspace->session), view)) {
        ViewId next_focus = ws_node_ref(workspace, first_leaf(workspace, sibling))->view;
        session_set_focus(workspace->session, next_focus);
        WsEvent focus_evt = {
            .kind = WS_EVT_FOCUS_CHANGED,
            .buffer = ws_view_const(workspace, next_focus)->buffer,
            .view = next_focus,
            .path = slice_empty(),
        };
        ws_bus_emit(workspace->bus, &focus_evt);
        ws_reset_command(workspace);
    }
    ws_relayout(workspace);
    return STATUS_OK;
}

/**
 * close every view except keep and promote keep to be the sole root leaf.
 *
 * @param workspace non-null workspace handle.
 * @param keep live view identifier to preserve.
 * @return success status STATUS_OK.
 */
[[nodiscard]] ExecStatus ws_only(Workspace* workspace, ViewId keep) {
    assert(workspace != nullptr);
    assert(!ws_slot_mut(workspace, ws_focused_view(workspace)->buffer)->group_open);
    SplitId keep_leaf = ws_view(workspace, keep)->leaf;
    for (u32 slot = session_next_view(workspace->session, VIEW_NULL).raw; slot != 0;
         slot = session_next_view(workspace->session, (ViewId){ .raw = slot }).raw) {
        if (slot != keep.raw) {
            ws_drop_view(workspace, (ViewId){ .raw = slot });
        }
    }
    for (u32 slot = session_next_split(workspace->session, SPLIT_NULL).raw; slot != 0;
         slot = session_next_split(workspace->session, (SplitId){ .raw = slot }).raw) {
        if (slot != keep_leaf.raw) {
            session_free_split(workspace->session, (SplitId){ .raw = slot });
        }
    }
    ws_node_mut(workspace, keep_leaf)->parent = SPLIT_NULL;
    session_set_root(workspace->session, keep_leaf);
    if (!view_id_eq(session_focus(workspace->session), keep)) {
        session_set_focus(workspace->session, keep);
        WsEvent focus_evt = {
            .kind = WS_EVT_FOCUS_CHANGED,
            .buffer = ws_view_const(workspace, keep)->buffer,
            .view = keep,
            .path = slice_empty(),
        };
        ws_bus_emit(workspace->bus, &focus_evt);
        ws_reset_command(workspace);
    }
    ws_relayout(workspace);
    return STATUS_OK;
}

/**
 * move focus to the specified live view and reset command prefix state.
 *
 * @param workspace non-null workspace handle.
 * @param view live view identifier to focus.
 */
void ws_focus_view(Workspace* workspace, ViewId view) {
    assert(workspace != nullptr);
    assert(session_view_live(workspace->session, view.raw));
    assert(!ws_slot_mut(workspace, ws_focused_view(workspace)->buffer)->group_open);
    session_set_focus(workspace->session, view);
    WsEvent focus_evt = {
        .kind = WS_EVT_FOCUS_CHANGED,
        .buffer = ws_view_const(workspace, view)->buffer,
        .view = view,
        .path = slice_empty(),
    };
    ws_bus_emit(workspace->bus, &focus_evt);
    ws_reset_command(workspace);
    ws_relayout(workspace);
}

/**
 * move focus forward or backward in split-tree order.
 *
 * @param workspace non-null workspace handle.
 * @param forward true to cycle forward, false to cycle backward.
 */
void ws_focus_cycle(Workspace* workspace, bool forward) {
    ws_focus_view(workspace, ws_view_cycle(workspace, session_focus(workspace->session), forward));
}

/**
 * compute the overlap length between two half-open one-dimensional spans.
 *
 * @param first_start inclusive start of the first span.
 * @param first_len length of the first span.
 * @param second_start inclusive start of the second span.
 * @param second_len length of the second span.
 * @return overlapping length, or zero when disjoint.
 */
static u32 span_overlap(u32 first_start, u32 first_len, u32 second_start, u32 second_len) {
    u32 low = max_u32(first_start, second_start);
    u32 high = min_u32(first_start + first_len, second_start + second_len);
    if (high > low) {
        return high - low;
    }
    return 0;
}

/**
 * evaluate a candidate view rectangle for directional focus movement.
 *
 * @param direction requested cardinal focus direction.
 * @param from focused view rectangle.
 * @param target candidate view rectangle.
 * @return directional eligibility, gap distance, axis overlap, and tie-break coordinate.
 */
static FocusCandidate candidate_for(FocusDir direction, ViewRect from, ViewRect target) {
    u32 from_end_x = static_cast(u32, from.x) + from.w;
    u32 from_end_y = static_cast(u32, from.y) + from.h;
    u32 target_end_x = static_cast(u32, target.x) + target.w;
    u32 target_end_y = static_cast(u32, target.y) + target.h;
    FocusCandidate candidate = { 0 };
    switch (direction) {
    case FOCUS_LEFT:
        candidate.beyond = target_end_x <= from.x;
        if (candidate.beyond) {
            candidate.distance = from.x - target_end_x;
        }
        candidate.overlap = span_overlap(from.y, from.h, target.y, target.h);
        candidate.position = target.y;
        return candidate;
    case FOCUS_RIGHT:
        candidate.beyond = target.x >= from_end_x;
        if (candidate.beyond) {
            candidate.distance = target.x - from_end_x;
        }
        candidate.overlap = span_overlap(from.y, from.h, target.y, target.h);
        candidate.position = target.y;
        return candidate;
    case FOCUS_UP:
        candidate.beyond = target_end_y <= from.y;
        if (candidate.beyond) {
            candidate.distance = from.y - target_end_y;
        }
        candidate.overlap = span_overlap(from.x, from.w, target.x, target.w);
        candidate.position = target.x;
        return candidate;
    case FOCUS_DOWN:
        candidate.beyond = target.y >= from_end_y;
        if (candidate.beyond) {
            candidate.distance = target.y - from_end_y;
        }
        candidate.overlap = span_overlap(from.x, from.w, target.x, target.w);
        candidate.position = target.x;
        return candidate;
    }
    return candidate;
}

/**
 * compare two directional focus candidates preferring closest gap, overlap, then coordinate.
 *
 * @param left first candidate.
 * @param right second candidate.
 * @return true when left ranks strictly ahead of right.
 */
static bool candidate_better(FocusCandidate left, FocusCandidate right) {
    if (left.distance != right.distance) {
        return left.distance < right.distance;
    }
    if (left.overlap != right.overlap) {
        return left.overlap > right.overlap;
    }
    return left.position < right.position;
}

/**
 * move focus to the nearest visible view in the requested cardinal direction.
 *
 * @param workspace non-null workspace handle.
 * @param direction cardinal focus movement direction.
 * @return true when focus moved to another view.
 */
bool ws_focus_direction(Workspace* workspace, FocusDir direction) {
    assert(workspace != nullptr);
    ViewRect from = ws_focused_view_const(workspace)->rect;
    ViewId best = VIEW_NULL;
    FocusCandidate best_cand = { 0 };
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        const View* view = ws_view_const(workspace, id);
        if (view_id_eq(id, session_focus(workspace->session)) || !ws_view_visible(view)) {
            continue;
        }
        FocusCandidate candidate = candidate_for(direction, from, view->rect);
        if (!candidate.beyond || candidate.overlap == 0) {
            continue;
        }
        if (view_id_is_null(best) || candidate_better(candidate, best_cand)) {
            best = id;
            best_cand = candidate;
        }
    }
    if (view_id_is_null(best)) {
        return false;
    }
    ws_focus_view(workspace, best);
    return true;
}
