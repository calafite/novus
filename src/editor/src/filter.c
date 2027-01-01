/*
 * author: Walter Linhares
 * created: 2026-11-19
 * modified: 2026-12-31
 */
#include "filter.h"
#include "filter_internal.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "edit_ops.h"
#include "editor.h"
#include "ex.h"
#include "job.h"
#include "msgbuf.h"
#include "search.h"
#include "selection/edit.h"
#include "selection/selection.h"
#include "workspace_internal.h"

#include <assert.h>

typedef struct {
    Allocator allocator;
    SelectionSet* edits;
    ByteBuffer* text;
    ByteBuffer* spans;
    ByteBuffer* slices;
    u64 kept;
    u64 primary;
} ApplyPlan;

/**
 * copies each selection's bytes from the buffer into the contiguous batch input
 * snapshot and records per-target input slices.
 *
 * @param buffer source text buffer, must not be null.
 * @param set selection set describing spans to snapshot, must not be null.
 * @param input destination contiguous snapshot buffer, must not be null.
 * @param batch active filter batch owning target entries, must not be null.
 * @return success on completion, or an allocation or buffer read error.
 */
[[nodiscard]] static ExecStatus byte_range_snapshot(
    const Buffer* buffer,
    const SelectionSet* set,
    ByteBuffer* input,
    FilterBatch* batch
) {
    assert(buffer != nullptr);
    assert(set != nullptr);
    assert(input != nullptr);
    assert(batch != nullptr);

    const u64 count = sel_set_count(set);
    const Selection* items = sel_set_items(set);
    for (u64 index = 0; index < count; index += 1U) {
        FilterTarget* target = filter_target_at(batch, index);
        const u64 length = sel_len(items[index]);
        const u64 offset = byte_buffer_length(input);
        target->input_off = offset;
        target->input_len = length;
        if (length == 0) {
            continue;
        }

        TRY(byte_buffer_resize(input, offset + length));
        TRY(buffer_read(
            buffer, sel_start(items[index]), length, byte_buffer_mutable_data(input) + offset
        ));
    }
    return STATUS_OK;
}

/**
 * maps a filter mode to the selection sweep edit operation used when applying
 * batch output to the buffer.
 *
 * @param kind filter mode of the batch.
 * @return selection edit kind corresponding to the filter mode.
 */
[[nodiscard]] static SelEditKind edit_kind_for(FilterKind kind) {
    switch (kind) {
    case FILTER_PIPE:
    case FILTER_FORMAT:
        return SEL_EDIT_REPLACE;
    case FILTER_INSERT_OUTPUT:
        return SEL_EDIT_INSERT_BEFORE;
    case FILTER_APPEND_OUTPUT:
        return SEL_EDIT_INSERT_AFTER;
    }
    return SEL_EDIT_REPLACE;
}

/**
 * initializes an empty edit application plan.
 *
 * @param plan plan storage to initialize, must not be null.
 */
static void plan_init(ApplyPlan* plan, Allocator allocator) {
    assert(plan != nullptr);

    *plan = (ApplyPlan){ .allocator = allocator };
}

/**
 * releases all selection and heap buffers owned by an edit application plan.
 *
 * @param plan plan storage to destroy, must not be null.
 */
static void plan_destroy(ApplyPlan* plan) {
    assert(plan != nullptr);

    sel_set_destroy(plan->edits);
    plan->edits = nullptr;
    byte_buffer_destroy(plan->text);
    plan->text = nullptr;
    byte_buffer_destroy(plan->spans);
    plan->spans = nullptr;
    byte_buffer_destroy(plan->slices);
    plan->slices = nullptr;
}

/**
 * reports whether a remapped target span overlaps or duplicates the preceding
 * kept target span in the same batch.
 *
 * @param target candidate target to test, must not be null.
 * @param previous last kept target before this one, or null for the first target.
 * @return true when the target overlaps the previous kept span.
 */
[[nodiscard]] static bool overlaps_previous(
    const FilterTarget* target,
    const FilterTarget* previous
) {
    assert(target != nullptr);

    if (previous == nullptr) {
        return false;
    }
    if (target->start < previous->end) {
        return true;
    }
    if (target->start != target->end) {
        return false;
    }
    if (previous->start != previous->end) {
        return false;
    }
    return target->start == previous->start;
}

/**
 * flattens one completed target's output pages into the plan text buffer and
 * appends its span and target selection to the plan.
 *
 * @param plan edit application plan to append into, must not be null.
 * @param target completed filter target to incorporate, must not be null.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus append_plan_target(ApplyPlan* plan, FilterTarget* target) {
    assert(plan != nullptr);
    assert(target != nullptr);

    TRY(filter_ensure_buf(&plan->text, plan->allocator));
    const ByteSpan span = {
        .off = byte_buffer_length(plan->text),
        .len = page_list_length(target->out),
    };
    TRY(page_list_flatten(target->out, plan->text));
    TRY(filter_ensure_buf(&plan->spans, plan->allocator));
    TRY(byte_buffer_append(
        plan->spans,
        slice_from_parts(reinterpret_cast(const u8*, &span), static_cast(u64, sizeof(span)))
    ));
    if (plan->edits == nullptr) {
        TRY(sel_set_create(plan->allocator, &plan->edits));
    }
    TRY(sel_set_push(plan->edits, sel_from_range(target->start, target->end, true)));
    page_list_clear(target->out);
    return STATUS_OK;
}

/**
 * populates the slice array inside a built plan to point into the contiguous
 * flattened output text buffer.
 *
 * @param plan populated edit application plan, must not be null.
 * @return success on allocation, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus materialize_plan_slices(ApplyPlan* plan) {
    assert(plan != nullptr);

    if (plan->kept == 0) {
        return STATUS_OK;
    }
    TRY(filter_ensure_buf(&plan->slices, plan->allocator));
    TRY(byte_buffer_resize(plan->slices, plan->kept * static_cast(u64, sizeof(ByteSlice))));

    ByteSlice* slices = reinterpret_cast(
        ByteSlice*, reinterpret_cast(void*, byte_buffer_mutable_data(plan->slices))
    );
    const ByteSpan* spans = reinterpret_cast(
        const ByteSpan*, reinterpret_cast(const void*, byte_buffer_data(plan->spans))
    );
    for (u64 index = 0; index < plan->kept; index += 1U) {
        if (spans[index].len == 0) {
            slices[index] = slice_empty();
        } else {
            slices[index] =
                slice_from_parts(byte_buffer_data(plan->text) + spans[index].off, spans[index].len);
        }
    }
    return STATUS_OK;
}

/**
 * collects surviving non-overlapping batch targets into an ordered edit plan,
 * tracking dropped targets and mapping the primary selection index.
 *
 * @param batch completed filter batch, must not be null.
 * @param plan initialized output plan, must not be null.
 * @param out_dropped counter incremented for overlapping targets dropped here, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus plan_build(FilterBatch* batch, ApplyPlan* plan, u64* out_dropped) {
    assert(batch != nullptr);
    assert(plan != nullptr);
    assert(out_dropped != nullptr);

    const u64 count = filter_target_count(batch);
    const FilterTarget* previous = nullptr;
    bool primary_set = false;
    for (u64 index = 0; index < count; index += 1U) {
        FilterTarget* target = filter_target_at(batch, index);
        if (target->state == FILTER_TARGET_DROPPED) {
            continue;
        }
        if (overlaps_previous(target, previous)) {
            *out_dropped += 1U;
            continue;
        }
        previous = target;
        TRY(append_plan_target(plan, target));
        if (!primary_set && index >= batch->primary) {
            plan->primary = plan->kept;
            primary_set = true;
        }
        plan->kept += 1U;
    }
    if (!primary_set && plan->kept > 0) {
        plan->primary = plan->kept - 1U;
    }
    return materialize_plan_slices(plan);
}

/**
 * chooses the view through which a completed batch applies its edits, preferring
 * the issuing view when it still displays the target buffer.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer target buffer identifier.
 * @param preferred issuing view identifier, or null if closed.
 * @return matching view identifier, or null when no view shows the buffer.
 */
[[nodiscard]] static ViewId pick_view(
    const Workspace* workspace,
    BufferId buffer,
    ViewId preferred
) {
    assert(workspace != nullptr);

    const bool preferred_valid =
        !view_id_is_null(preferred)
        && buffer_id_eq(ws_view_const(workspace, preferred)->buffer, buffer);
    if (preferred_valid) {
        return preferred;
    }
    for (ViewId id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(id);
         id = ws_next_view(workspace, id)) {
        if (buffer_id_eq(ws_view_const(workspace, id)->buffer, buffer)) {
            return id;
        }
    }
    return VIEW_NULL;
}

/**
 * formats and publishes a status message summarizing applied and dropped
 * filter targets.
 *
 * @param workspace active workspace, must not be null.
 * @param kind filter mode that produced the edits.
 * @param applied count of applied targets.
 * @param dropped count of dropped targets.
 */
static void publish_result(Workspace* workspace, FilterKind kind, u64 applied, u64 dropped) {
    assert(workspace != nullptr);

    MsgBuf message = { .len = 0 };
    switch (kind) {
    case FILTER_PIPE:
        msgbuf_append(&message, SLICE_LIT("filtered "));
        break;
    case FILTER_INSERT_OUTPUT:
        msgbuf_append(&message, SLICE_LIT("inserted output at "));
        break;
    case FILTER_APPEND_OUTPUT:
        msgbuf_append(&message, SLICE_LIT("appended output at "));
        break;
    case FILTER_FORMAT:
        msgbuf_append(&message, SLICE_LIT("formatted "));
        break;
    }
    msgbuf_append_u64(&message, applied);
    if (applied == 1U) {
        msgbuf_append(&message, SLICE_LIT(" selection"));
    } else {
        msgbuf_append(&message, SLICE_LIT(" selections"));
    }
    if (dropped > 0) {
        msgbuf_append(&message, SLICE_LIT(", "));
        msgbuf_append_u64(&message, dropped);
        if (dropped == 1U) {
            msgbuf_append(&message, SLICE_LIT(" target dropped"));
        } else {
            msgbuf_append(&message, SLICE_LIT(" targets dropped"));
        }
    }
    msgbuf_publish(workspace, &message);
}

/**
 * applies a prepared edit plan to the target buffer in one undo group, updating
 * the issuing view's selections when the issuing view is still active.
 * the batch counts as busy while hooks hear about the edit, so they cannot start a filter that
 * the reset of this batch would drop.
 *
 * @param workspace active workspace, must not be null.
 * @param plan prepared edit plan, must not be null.
 * @param view_id view displaying the target buffer.
 * @param is_issuer true when view_id is the view that launched the filter.
 * @return success on commit, or the first group, sweep, or mapping error.
 */
[[nodiscard]] static ExecStatus apply_plan(
    Workspace* workspace,
    ApplyPlan* plan,
    ViewId view_id,
    bool is_issuer
) {
    assert(workspace != nullptr);
    assert(plan != nullptr);

    const BufferId buffer = workspace->filter.buffer;
    BufferSlot* slot = ws_buffer(workspace, buffer);
    View* view = ws_view(workspace, view_id);
    EditCtx edit = {
        .ws = workspace,
        .view_id = view_id,
        .view = view,
        .slot = slot,
        .buf = slot->buf,
    };
    sel_set_set_primary(plan->edits, plan->primary);
    const EdBatch batch = {
        .set = plan->edits,
        .spec = { edit_kind_for(workspace->filter.kind), SEL_LAND_COVER },
        .texts = reinterpret_cast(
            const ByteSlice*, reinterpret_cast(const void*, byte_buffer_data(plan->slices))
        ),
        .text_count = plan->kept,
        .keeps_view = !is_issuer,
        .assoc = ASSOC_AFTER,
    };
    const bool was_dirty = ws_buffer_dirty(workspace, buffer);
    const ExecStatus status = ed_batch_commit(&edit, &batch);
    workspace->filter.phase = FILTER_READY;
    ed_report_dirty(&edit, was_dirty);
    workspace->filter.phase = FILTER_IDLE;
    return status;
}

/**
 * reports whether a byte is a UTF-8 continuation byte.
 *
 * @param byte byte value to classify.
 * @return true when the top two bits match a UTF-8 continuation byte.
 */
[[nodiscard]] static bool is_continuation(u8 byte) {
    return (byte & 0xC0U) == 0x80U;
}

/**
 * computes the longest matching prefix between two byte buffers aligned backward
 * to avoid splitting a multi-byte UTF-8 sequence.
 *
 * @param old_bytes original buffer bytes, must not be null when old_len is nonzero.
 * @param old_len byte length of old_bytes.
 * @param new_bytes formatted buffer bytes, must not be null when new_len is nonzero.
 * @param new_len byte length of new_bytes.
 * @return utf-8-aligned shared prefix length in bytes.
 */
[[nodiscard]] static u64 common_utf8_prefix(
    const u8* old_bytes,
    u64 old_len,
    const u8* new_bytes,
    u64 new_len
) {
    assert(old_len == 0 || old_bytes != nullptr);
    assert(new_len == 0 || new_bytes != nullptr);

    const u64 limit = min_u64(old_len, new_len);
    u64 prefix = 0;
    while (prefix < limit && old_bytes[prefix] == new_bytes[prefix]) {
        prefix += 1U;
    }
    while (prefix > 0 && prefix < old_len) {
        if (!is_continuation(old_bytes[prefix])) {
            break;
        }
        prefix -= 1U;
    }
    return prefix;
}

/**
 * computes the longest matching suffix after a shared prefix, aligned backward
 * from the end to avoid splitting a multi-byte UTF-8 sequence.
 *
 * @param old_bytes original buffer bytes, must not be null when old_len is nonzero.
 * @param old_len byte length of old_bytes.
 * @param new_bytes formatted buffer bytes, must not be null when new_len is nonzero.
 * @param new_len byte length of new_bytes.
 * @param prefix shared prefix byte length that suffix matching must not cross.
 * @return utf-8-aligned shared suffix length in bytes.
 */
[[nodiscard]] static u64 common_utf8_suffix(
    const u8* old_bytes,
    u64 old_len,
    const u8* new_bytes,
    u64 new_len,
    u64 prefix
) {
    assert(old_len == 0 || old_bytes != nullptr);
    assert(new_len == 0 || new_bytes != nullptr);

    const u64 limit = min_u64(old_len, new_len);
    u64 suffix = 0;
    while (suffix < limit - prefix) {
        if (old_bytes[old_len - 1U - suffix] != new_bytes[new_len - 1U - suffix]) {
            break;
        }
        suffix += 1U;
    }
    while (suffix > 0 && is_continuation(old_bytes[old_len - suffix])) {
        suffix -= 1U;
    }
    return suffix;
}

/**
 * applies formatted whole-buffer output as the minimal differing span if the
 * buffer remained unmodified while the formatter ran.
 *
 * @param workspace active workspace, must not be null.
 * @param view_id view displaying the formatted buffer.
 * @return success on completion or discard, or an allocation or edit error.
 */
[[nodiscard]] static ExecStatus apply_format(Workspace* workspace, ViewId view_id) {
    assert(workspace != nullptr);

    FilterBatch* batch = &workspace->filter;
    if (batch->stale) {
        ws_set_message(workspace, "format discarded: the buffer changed meanwhile");
        return STATUS_OK;
    }

    ApplyPlan plan;
    plan_init(&plan, workspace->allocator);
    FilterTarget* target = filter_target_at(batch, 0);
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &plan.text);
    if (status == STATUS_OK) {
        status = page_list_flatten(target->out, plan.text);
    }
    if (status != STATUS_OK) {
        plan_destroy(&plan);
        return status;
    }

    const u8* old_bytes = byte_buffer_data(batch->input);
    const u64 old_len = byte_buffer_length(batch->input);
    const u8* new_bytes = byte_buffer_data(plan.text);
    const u64 new_len = byte_buffer_length(plan.text);
    const u64 prefix = common_utf8_prefix(old_bytes, old_len, new_bytes, new_len);
    const u64 suffix = common_utf8_suffix(old_bytes, old_len, new_bytes, new_len, prefix);

    if (prefix == old_len && old_len == new_len) {
        batch->format_ok = true;
        ws_set_message(workspace, "already formatted");
        plan_destroy(&plan);
        return STATUS_OK;
    }

    const ByteSlice middle =
        slice_sub(slice_from_parts(new_bytes, new_len), prefix, new_len - suffix);
    status = sel_set_create(workspace->allocator, &plan.edits);
    if (status == STATUS_OK) {
        status = sel_set_push(plan.edits, sel_from_range(prefix, old_len - suffix, true));
    }
    if (status == STATUS_OK) {
        status = filter_ensure_buf(&plan.slices, plan.allocator);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            plan.slices,
            slice_from_parts(reinterpret_cast(const u8*, &middle), static_cast(u64, sizeof(middle)))
        );
    }
    plan.kept = 1;
    plan.primary = 0;
    if (status == STATUS_OK) {
        status = apply_plan(workspace, &plan, view_id, false);
    }
    if (status == STATUS_OK) {
        batch->format_ok = true;
        ws_set_message(workspace, "formatted");
    }
    plan_destroy(&plan);
    return status;
}

/**
 * applies a finished filter batch once no insert undo group is open on the
 * target buffer, then resets batch state back to idle.
 *
 * @param workspace active workspace with a ready batch, must not be null.
 * @return success on application or deferral, or the first allocation or edit error.
 */
[[nodiscard]] static ExecStatus try_apply(Workspace* workspace) {
    assert(workspace != nullptr);

    FilterBatch* batch = &workspace->filter;
    assert(batch->phase == FILTER_READY);
    if (ws_buffer(workspace, batch->buffer)->group_open) {
        return STATUS_OK;
    }

    const ViewId view_id = pick_view(workspace, batch->buffer, batch->view);
    if (view_id_is_null(view_id)) {
        filter_cancel(workspace);
        ws_set_message(workspace, "filter discarded: buffer is not shown");
        return STATUS_OK;
    }

    const bool is_issuer = view_id_eq(view_id, batch->view);
    const FilterKind kind = batch->kind;
    batch->phase = FILTER_IDLE;
    if (kind == FILTER_FORMAT) {
        const ExecStatus format_status = apply_format(workspace, view_id);
        filter_reset_batch(workspace);
        return format_status;
    }

    u64 dropped = batch->dropped;
    ApplyPlan plan;
    plan_init(&plan, workspace->allocator);
    ExecStatus status = plan_build(batch, &plan, &dropped);
    if (status == STATUS_OK && plan.kept == 0) {
        ws_set_message(workspace, "filter: all targets dropped");
    } else if (status == STATUS_OK) {
        status = apply_plan(workspace, &plan, view_id, is_issuer);
        if (status == STATUS_OK) {
            publish_result(workspace, kind, plan.kept, dropped);
        }
    }
    plan_destroy(&plan);
    filter_reset_batch(workspace);
    return status;
}

/**
 * drives state transitions on the active filter batch: reaping finished
 * processes, spawning queued processes, transitioning to ready when settled,
 * and applying edits when possible.
 *
 * @param workspace active workspace, must not be null.
 * @param changed output flag set to true if visible editor state changed, must not be null.
 * @return success on completion, or the first runtime error.
 */
[[nodiscard]] ExecStatus filter_advance(Workspace* workspace, bool* changed) {
    assert(workspace != nullptr);
    assert(changed != nullptr);

    FilterBatch* batch = &workspace->filter;
    if (batch->phase == FILTER_RUNNING) {
        ExecStatus status = filter_reap_done(workspace, changed);
        if (status != STATUS_OK || batch->phase != FILTER_RUNNING) {
            return status;
        }
        status = filter_start_queued(workspace);
        if (status != STATUS_OK || batch->phase != FILTER_RUNNING) {
            return status;
        }
        if (batch->next >= filter_target_count(batch) && filter_all_settled(batch)) {
            batch->phase = FILTER_READY;
            *changed = true;
        }
    }
    if (batch->phase == FILTER_READY) {
        const ExecStatus status = try_apply(workspace);
        *changed = true;
        return status;
    }
    return STATUS_OK;
}
/**
 * initializes filter target slots for every selection in a started batch.
 *
 * @param batch active filter batch owning target storage, must not be null.
 * @param allocator allocator used for each target output page list.
 * @param selections source selections defining target byte ranges, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus init_batch_targets(
    FilterBatch* batch,
    Allocator allocator,
    const SelectionSet* selections
) {
    const u64 count = sel_set_count(selections);
    const Selection* items = sel_set_items(selections);
    for (u64 index = 0; index < count; index += 1U) {
        const ExecStatus status = filter_target_init(
            filter_target_at(batch, index), allocator, sel_start(items[index]),
            sel_end(items[index])
        );
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * starts an asynchronous shell filter batch over the focused view's
 * selections. only one batch runs at a time; starting another while active
 * reports a status message instead.
 *
 * @param workspace active workspace, must not be null.
 * @param kind filter mode selecting pipe replacement or output insertion.
 * @param command shell command string executed per selection.
 * @return success on startup or status report, or an allocation error.
 */
[[nodiscard]] ExecStatus filter_start(Workspace* workspace, FilterKind kind, ByteSlice command) {
    assert(workspace != nullptr);

    FilterBatch* batch = &workspace->filter;
    if (command.len == 0) {
        ws_set_message(workspace, "no command");
        return STATUS_OK;
    }
    if (batch->phase != FILTER_IDLE) {
        ws_set_message(workspace, "filter already running: Ctrl-c cancels it");
        return STATUS_OK;
    }

    View* view = ws_focused_view(workspace);
    const BufferSlot* slot = ws_focused_buffer(workspace);
    const u64 count = sel_set_count(view->sel);
    assert(count > 0);

    batch->kind = kind;
    batch->buffer = view->buffer;
    batch->view = session_focus(workspace->session);
    batch->primary = sel_set_primary_index(view->sel);
    ExecStatus status = filter_ensure_buf(&batch->command, workspace->allocator);
    if (status == STATUS_OK) {
        status = byte_buffer_append(batch->command, command);
    }
    if (status == STATUS_OK) {
        status = filter_ensure_buf(&batch->targets, workspace->allocator);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_resize(batch->targets, count * static_cast(u64, sizeof(FilterTarget)));
    }
    if (status != STATUS_OK) {
        byte_buffer_clear(batch->targets);
        filter_reset_batch(workspace);
        return status;
    }

    status = init_batch_targets(batch, workspace->allocator, view->sel);
    if (status != STATUS_OK) {
        filter_reset_batch(workspace);
        return status;
    }
    if (kind == FILTER_PIPE) {
        status = filter_ensure_buf(&batch->input, workspace->allocator);
        if (status == STATUS_OK) {
            status = byte_range_snapshot(slot->buf, view->sel, batch->input, batch);
        }
    }
    if (status != STATUS_OK) {
        filter_reset_batch(workspace);
        return status;
    }

    batch->phase = FILTER_RUNNING;
    bool changed = false;
    status = filter_advance(workspace, &changed);
    if (status != STATUS_OK) {
        filter_cancel(workspace);
    }
    return status;
}

/**
 * starts formatting the entire focused buffer through an external shell
 * command, replacing only the minimal changed byte span if the buffer stays
 * unmodified and the child exits cleanly.
 *
 * @param workspace active workspace, must not be null.
 * @param command shell command string executed on the buffer contents.
 * @param out_started output flag set to true if formatting started, must not be null.
 * @return success on completion, or an allocation or buffer read error.
 */
[[nodiscard]] ExecStatus filter_start_format(
    Workspace* workspace,
    ByteSlice command,
    bool* out_started
) {
    assert(workspace != nullptr);
    assert(out_started != nullptr);

    FilterBatch* batch = &workspace->filter;
    *out_started = false;
    if (command.len == 0 || batch->phase != FILTER_IDLE) {
        return STATUS_OK;
    }

    const BufferSlot* slot = ws_focused_buffer(workspace);
    const u64 total_bytes = buffer_total_bytes(slot->buf);
    if (total_bytes == 0 || slot->group_open) {
        return STATUS_OK;
    }

    batch->kind = FILTER_FORMAT;
    batch->buffer = ws_focused_view_const(workspace)->buffer;
    batch->view = session_focus(workspace->session);
    ExecStatus status = filter_ensure_buf(&batch->command, workspace->allocator);
    if (status == STATUS_OK) {
        status = byte_buffer_append(batch->command, command);
    }
    if (status == STATUS_OK) {
        status = filter_ensure_buf(&batch->targets, workspace->allocator);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_resize(batch->targets, static_cast(u64, sizeof(FilterTarget)));
    }
    if (status == STATUS_OK) {
        status =
            filter_target_init(filter_target_at(batch, 0), workspace->allocator, 0, total_bytes);
    }
    if (status == STATUS_OK) {
        status = filter_ensure_buf(&batch->input, workspace->allocator);
    }
    if (status == STATUS_OK) {
        filter_target_at(batch, 0)->input_len = total_bytes;
        status = byte_buffer_resize(batch->input, total_bytes);
    }
    if (status == STATUS_OK) {
        status = buffer_read(slot->buf, 0, total_bytes, byte_buffer_mutable_data(batch->input));
    }
    if (status != STATUS_OK) {
        byte_buffer_clear(batch->targets);
        batch->kind = FILTER_PIPE;
        filter_reset_batch(workspace);
        return status;
    }

    batch->phase = FILTER_RUNNING;
    *out_started = true;
    bool changed = false;
    status = filter_advance(workspace, &changed);
    if (status != STATUS_OK) {
        filter_cancel(workspace);
    }
    return status;
}

/**
 * opens a shell filter prompt for piping, inserting, or appending command
 * output across the focused view's selections, unless a filter batch is
 * already active.
 *
 * @param workspace active workspace, must not be null.
 * @param kind filter prompt variant determining the edit mode.
 * @return success on completion, or a prompt open error.
 */
[[nodiscard]] ExecStatus filter_prompt_open(Workspace* workspace, PromptKind kind) {
    assert(workspace != nullptr);
    assert(prompt_kind_is_filter(kind));

    if (workspace->filter.phase != FILTER_IDLE) {
        ws_set_message(workspace, "filter already running: Ctrl-c cancels it");
        return STATUS_OK;
    }
    return ex_prompt_open(workspace, kind);
}

/**
 * maps a filter prompt kind to its corresponding filter batch execution mode.
 *
 * @param kind prompt kind from the command line.
 * @return filter mode matching the prompt kind.
 */
[[nodiscard]] static FilterKind kind_for_prompt(PromptKind kind) {
    switch (kind) {
    case PROMPT_INSERT_OUTPUT:
        return FILTER_INSERT_OUTPUT;
    case PROMPT_APPEND_OUTPUT:
        return FILTER_APPEND_OUTPUT;
    case PROMPT_PIPE:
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
        return FILTER_PIPE;
    }
    return FILTER_PIPE;
}

/**
 * starts a filter batch from the active prompt text and closes the prompt.
 *
 * @param workspace active workspace, must not be null.
 * @return success on batch start or message report, or an allocation error.
 */
[[nodiscard]] ExecStatus filter_prompt_confirm(Workspace* workspace) {
    assert(workspace != nullptr);
    assert(prompt_kind_is_filter(workspace->prompt.kind));

    const FilterKind kind = kind_for_prompt(workspace->prompt.kind);
    const ByteSlice command = byte_buffer_slice(workspace->prompt.text);
    const ExecStatus status = filter_start(workspace, kind, command);
    ex_prompt_close(workspace);
    return status;
}

/**
 * terminates and discards a single filter target whose buffer span collapsed
 * during an intervening edit.
 *
 * @param batch active filter batch, must not be null.
 * @param target filter target to drop, must not be null.
 */
static void drop_target(FilterBatch* batch, FilterTarget* target) {
    assert(batch != nullptr);
    assert(target != nullptr);

    if (filter_live_child(target)) {
        process_signal_term(target->proc);
    }
    process_close_all(target->proc);
    page_list_clear(target->out);
    byte_buffer_clear(target->err);
    if (target->state == FILTER_TARGET_DONE) {
        batch->finished -= 1U;
    }
    target->state = FILTER_TARGET_DROPPED;
    batch->dropped += 1U;
}

/**
 * remaps all active target byte spans in the filter batch across a position
 * map, aligning boundaries to UTF-8 codepoints and dropping collapsed spans.
 *
 * @param workspace active workspace, must not be null.
 * @param map position mapping describing recent buffer edits, must not be null.
 * @return success after remapping active targets.
 */
[[nodiscard]] static ExecStatus remap_with(Workspace* workspace, const PosMap* map) {
    assert(workspace != nullptr);
    assert(map != nullptr);

    FilterBatch* batch = &workspace->filter;
    batch->stale = true;
    const Buffer* buffer = ws_buffer_const(workspace, batch->buffer)->buf;
    const u64 total = buffer_total_bytes(buffer);
    const u64 count = filter_target_count(batch);
    for (u64 index = 0; index < count; index += 1U) {
        FilterTarget* target = filter_target_at(batch, index);
        if (target->state == FILTER_TARGET_DROPPED) {
            continue;
        }
        const bool was_empty = target->start == target->end;
        u64 start = 0;
        u64 end = 0;
        if (was_empty) {
            start = pos_map_apply(map, target->start, ASSOC_BEFORE);
            end = start;
        } else {
            start = pos_map_apply(map, target->start, ASSOC_AFTER);
            end = pos_map_apply(map, target->end, ASSOC_BEFORE);
        }
        start = search_snap_cp(buffer, min_u64(start, total));
        end = search_snap_cp(buffer, min_u64(end, total));
        if (!was_empty && start >= end) {
            drop_target(batch, target);
            continue;
        }
        target->start = start;
        if (was_empty) {
            target->end = start;
        } else {
            target->end = end;
        }
    }
    return STATUS_OK;
}

/**
 * remaps pending filter target byte spans through a committed buffer change
 * set, dropping non-empty targets whose spans collapse.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer buffer identifier that received the changes.
 * @param changes committed change set to map across, must not be null.
 * @return success after remapping or skipping an unrelated batch.
 */
[[nodiscard]] ExecStatus filter_remap_changes(
    Workspace* workspace,
    BufferId buffer,
    const ChangeSet* changes
) {
    assert(workspace != nullptr);
    assert(changes != nullptr);

    const bool active_for_buffer =
        workspace->filter.phase != FILTER_IDLE && buffer_id_eq(workspace->filter.buffer, buffer);
    if (!active_for_buffer) {
        return STATUS_OK;
    }
    const PosMap map = {
        .changes = changes,
        .undo = nullptr,
        .steps = nullptr,
        .step_count = 0,
    };
    return remap_with(workspace, &map);
}

/**
 * remaps pending filter target byte spans through a sequence of undo or redo
 * steps, dropping non-empty targets whose spans collapse.
 *
 * @param workspace active workspace, must not be null.
 * @param buffer buffer identifier that received the undo steps.
 * @param steps undo steps applied to the buffer, must not be null when count is nonzero.
 * @param count number of entries in the steps array.
 * @return success after remapping or skipping an unrelated batch.
 */
[[nodiscard]] ExecStatus filter_remap_steps(
    Workspace* workspace,
    BufferId buffer,
    const UndoStep* steps,
    u64 count
) {
    assert(workspace != nullptr);
    assert(count == 0 || steps != nullptr);

    const bool active_for_buffer =
        workspace->filter.phase != FILTER_IDLE && buffer_id_eq(workspace->filter.buffer, buffer);
    if (!active_for_buffer) {
        return STATUS_OK;
    }
    const PosMap map = {
        .changes = nullptr,
        .undo = buffer_undo_tree(ws_buffer_const(workspace, buffer)->buf),
        .steps = steps,
        .step_count = count,
    };
    return remap_with(workspace, &map);
}
