/*
 * author: Walter Linhares
 * created: 2026-11-13
 * modified: 2026-12-28
 */
#include "structural.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "core/fs.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "edit_ops.h"
#include "editor.h"
#include "ex.h"
#include "job.h"
#include "msgbuf.h"
#include "search.h"
#include "workspace_internal.h"
#include "regex/regex.h"
#include "selection/motion.h"
#include "selection/selection.h"

#include <assert.h>

static constexpr u64 STRUCT_PROGRESS_CAP = 99;

typedef struct {
    ByteSlice pattern;
    ByteSlice replacement;
    const SelectionSet* source;
    ViewId view;
    StructOp op;
    StructPurpose purpose;
    bool global;
} StructSpec;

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
 * returns the buffer targeted by the workspace's active structural job.
 *
 * @param workspace active workspace, must not be null.
 * @return read-only pointer to the active job's buffer.
 */
[[nodiscard]] static const Buffer* job_buffer(const Workspace* workspace) {
    assert(workspace != nullptr);

    return ws_buffer_const(workspace, workspace->job.buffer)->buf;
}

/**
 * returns the number of selection entries recorded in the structural job's
 * hit buffer.
 *
 * @param job structural job to inspect, must not be null.
 * @return count of accumulated selections.
 */
[[nodiscard]] static u64 selection_hits(const StructJob* job) {
    assert(job != nullptr);

    return byte_buffer_length(job->hits) / static_cast(u64, sizeof(Selection));
}

/**
 * returns the number of substitution edit entries recorded in the structural
 * job's hit buffer.
 *
 * @param job structural job to inspect, must not be null.
 * @return count of accumulated substitution edits.
 */
[[nodiscard]] static u64 edit_hits(const StructJob* job) {
    assert(job != nullptr);

    return byte_buffer_length(job->hits) / static_cast(u64, sizeof(SubstEdit));
}

/**
 * computes the sum of byte lengths across all selections in a selection set.
 *
 * @param set selection set to measure, must not be null.
 * @return total byte span covered by all selections.
 */
[[nodiscard]] static u64 total_selection_bytes(const SelectionSet* set) {
    assert(set != nullptr);

    u64 total = 0;
    const u64 count = sel_set_count(set);
    const Selection* items = sel_set_items(set);
    for (u64 index = 0; index < count; index += 1U) {
        total += sel_len(items[index]);
    }
    return total;
}

/**
 * resets scan progress, iterator state, and output accumulators so a
 * structural job can scan its source selection set from the beginning.
 *
 * @param job structural job to reset, must not be null.
 */
static void reset_scan(StructJob* job) {
    assert(job != nullptr);

    if (job->iter != nullptr) {
        regex_iter_destroy(job->iter);
        job->iter = nullptr;
    }
    byte_buffer_clear(job->hits);
    byte_buffer_clear(job->text);
    byte_buffer_clear(job->slices);
    job->cur = 0;
    job->piece_from = 0;
    job->done_bytes = 0;
    job->total_bytes = total_selection_bytes(job->src);
    job->primary_hit = 0;
    job->match_total = 0;
}

/**
 * appends a result selection to the structural job's hit buffer.
 *
 * @param job structural job to update, must not be null.
 * @param selection selection to record.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus push_selection(StructJob* job, Selection selection) {
    assert(job != nullptr);

    TRY(ensure_buf(&job->hits, job->allocator));
    return byte_buffer_append(
        job->hits, slice_from_parts(
                       reinterpret_cast(const u8*, &selection), static_cast(u64, sizeof(selection))
                   )
    );
}

/**
 * initializes scanning for the current source selection, recording the primary
 * hit index and passing empty split selections through unchanged.
 *
 * @param job structural job state, must not be null.
 * @param source source selection set being scanned, must not be null.
 * @param should_scan output flag set to false when the selection needs no regex scan.
 * @return success on completion, or an allocation or iterator initialization error.
 */
[[nodiscard]] static ExecStatus begin_source(
    StructJob* job,
    const SelectionSet* source,
    bool* should_scan
) {
    assert(job != nullptr);
    assert(source != nullptr);
    assert(should_scan != nullptr);

    const Selection selection = sel_set_items(source)[job->cur];
    *should_scan = true;
    if (job->cur == sel_set_primary_index(source)) {
        job->primary_hit = selection_hits(job);
    }
    job->piece_from = sel_start(selection);

    const bool keep_empty_split = job->op == STRUCT_SPLIT && sel_is_empty(selection);
    if (keep_empty_split) {
        *should_scan = false;
        return push_selection(job, selection);
    }

    const ExecStatus status = regex_iter_create(
        job->allocator, job->re, sel_start(selection), sel_end(selection), &job->iter
    );
    return status;
}

/**
 * finalizes the current source selection after matching finishes, emitting any
 * trailing split piece or keeping/removing the source selection as configured.
 *
 * @param job structural job state, must not be null.
 * @param found true if at least one match was observed inside this selection.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus end_source(StructJob* job, bool found) {
    assert(job != nullptr);

    const Selection selection = sel_set_items(job->src)[job->cur];
    if (job->iter != nullptr) {
        regex_iter_destroy(job->iter);
        job->iter = nullptr;
    }

    ExecStatus status = STATUS_OK;
    switch (job->op) {
    case STRUCT_SPLIT:
        if (job->piece_from < sel_end(selection)) {
            status = push_selection(job, sel_from_range(job->piece_from, sel_end(selection), true));
        }
        break;
    case STRUCT_KEEP:
        if (found) {
            status = push_selection(job, selection);
        }
        break;
    case STRUCT_REMOVE:
        if (!found) {
            status = push_selection(job, selection);
        }
        break;
    case STRUCT_SELECT:
    case STRUCT_SUBSTITUTE:
        break;
    }

    job->done_bytes += sel_len(selection);
    job->cur += 1U;
    return status;
}

/**
 * records one regex match replacement into the job's edit and expansion text
 * buffers, deduplicating adjacent zero-width matches at the same byte offset.
 *
 * @param job structural job state, must not be null.
 * @param match matched regular expression result, must not be null.
 * @param text piece-tree text snapshot used to resolve capture references.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus record_substitution(
    StructJob* job,
    const RegexMatch* match,
    TextSource text
) {
    assert(job != nullptr);
    assert(match != nullptr);

    const RegexSpan span = match->group[0];
    const u64 count = edit_hits(job);
    const bool is_empty_match = span.start == span.end;
    if (is_empty_match && count > 0) {
        const SubstEdit* previous = &reinterpret_cast(
            const SubstEdit*, reinterpret_cast(const void*, byte_buffer_data(job->hits))
        )[count - 1U];
        const bool same_empty = previous->start == previous->end && previous->end == span.start;
        if (same_empty) {
            return STATUS_OK;
        }
    }

    TRY(ensure_buf(&job->text, job->allocator));
    TRY(ensure_buf(&job->hits, job->allocator));
    SubstEdit edit = {
        .start = span.start,
        .end = span.end,
        .text_off = byte_buffer_length(job->text),
        .text_len = 0,
    };
    const ByteSlice template_slice = byte_buffer_slice(job->tmpl);
    const ExecStatus status = regex_expand(job->text, template_slice, match, text);
    if (status != STATUS_OK) {
        return status;
    }
    edit.text_len = byte_buffer_length(job->text) - edit.text_off;
    return byte_buffer_append(
        job->hits,
        slice_from_parts(reinterpret_cast(const u8*, &edit), static_cast(u64, sizeof(edit)))
    );
}

/**
 * applies the active structural operation to a single regex match within the
 * current source selection and reports whether scanning that selection can stop.
 *
 * @param job structural job state, must not be null.
 * @param match matched regular expression result, must not be null.
 * @param text piece-tree text snapshot used for substitution capture expansion.
 * @param done output flag set to true when no further matches are needed for this source.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus on_match(
    StructJob* job,
    const RegexMatch* match,
    TextSource text,
    bool* done
) {
    assert(job != nullptr);
    assert(match != nullptr);
    assert(done != nullptr);

    const RegexSpan span = match->group[0];
    const bool is_empty = span.start == span.end;
    *done = false;
    switch (job->op) {
    case STRUCT_SELECT:
        if (is_empty) {
            return STATUS_OK;
        }
        job->match_total += 1U;
        return push_selection(job, sel_from_range(span.start, span.end, true));
    case STRUCT_SPLIT: {
        if (is_empty) {
            return STATUS_OK;
        }
        job->match_total += 1U;
        const ExecStatus status =
            push_selection(job, sel_from_range(job->piece_from, span.start, true));
        job->piece_from = span.end;
        return status;
    }
    case STRUCT_KEEP:
    case STRUCT_REMOVE:
        job->match_total += 1U;
        *done = true;
        return STATUS_OK;
    case STRUCT_SUBSTITUTE:
        job->match_total += 1U;
        *done = !job->global;
        return record_substitution(job, match, text);
    }
    return STATUS_OK;
}

/**
 * installs the accumulated selection results into the target view, selecting
 * the derived primary index, normalizing the set, and resetting goal columns.
 *
 * @param view target view to update, must not be null.
 * @param job completed structural job with at least one selection hit, must not be null.
 * @return success on completion, or an allocation or normalization error.
 */
[[nodiscard]] static ExecStatus install_hits(View* view, const StructJob* job) {
    assert(view != nullptr);
    assert(job != nullptr);

    const u64 count = selection_hits(job);
    assert(count > 0);

    SelectionSet* fresh = nullptr;
    ExecStatus status = sel_set_create(job->allocator, &fresh);
    const Selection* hits = reinterpret_cast(
        const Selection*, reinterpret_cast(const void*, byte_buffer_data(job->hits))
    );
    for (u64 index = 0; index < count && status == STATUS_OK; index += 1U) {
        status = sel_set_push(fresh, hits[index]);
    }
    if (status == STATUS_OK) {
        sel_set_set_primary(fresh, min_u64(job->primary_hit, count - 1U));
        status = sel_set_normalize(fresh);
    }
    if (status == STATUS_OK) {
        SelectionSet* previous = view->sel;
        view->sel = fresh;
        fresh = previous;
        status = goal_cols_reset(&view->goals, sel_set_count(view->sel));
    }
    sel_set_destroy(fresh);
    return status;
}

/**
 * returns the status message shown when a confirmed structural operation
 * produces an empty result set.
 *
 * @param op structural operation kind.
 * @return static diagnostic message string.
 */
[[nodiscard]] static const char* empty_result_message(StructOp op) {
    switch (op) {
    case STRUCT_SELECT:
    case STRUCT_SPLIT:
    case STRUCT_KEEP:
    case STRUCT_SUBSTITUTE:
        return "no matches";
    case STRUCT_REMOVE:
        return "all selections match";
    }
    return "no matches";
}

/**
 * populates a selection set containing the byte spans targeted by recorded
 * substitution edits.
 *
 * @param job completed substitution job, must not be null.
 * @param edits destination selection set, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus build_edit_set(const StructJob* job, SelectionSet* edits) {
    assert(job != nullptr);
    assert(edits != nullptr);

    const u64 count = edit_hits(job);
    const SubstEdit* items = reinterpret_cast(
        const SubstEdit*, reinterpret_cast(const void*, byte_buffer_data(job->hits))
    );
    for (u64 index = 0; index < count; index += 1U) {
        const ExecStatus status =
            sel_set_push(edits, sel_from_range(items[index].start, items[index].end, true));
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * materializes byte slices referencing each expanded replacement string inside
 * the structural job's contiguous text buffer.
 *
 * @param job completed substitution job, must not be null.
 * @return success on allocation, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus build_slices(StructJob* job) {
    assert(job != nullptr);

    const u64 count = edit_hits(job);
    ExecStatus status = ensure_buf(&job->slices, job->allocator);
    if (status == STATUS_OK) {
        status = byte_buffer_resize(job->slices, count * static_cast(u64, sizeof(ByteSlice)));
    }
    if (status != STATUS_OK) {
        return status;
    }

    ByteSlice* slices = reinterpret_cast(
        ByteSlice*, reinterpret_cast(void*, byte_buffer_mutable_data(job->slices))
    );
    const SubstEdit* items = reinterpret_cast(
        const SubstEdit*, reinterpret_cast(const void*, byte_buffer_data(job->hits))
    );
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].text_len == 0) {
            slices[index] = slice_empty();
        } else {
            slices[index] = slice_from_parts(
                byte_buffer_data(job->text) + items[index].text_off, items[index].text_len
            );
        }
    }
    return STATUS_OK;
}

/**
 * publishes a status summary reporting how many substitutions were applied.
 *
 * @param workspace active workspace, must not be null.
 * @param count number of applied substitution edits.
 */
static void publish_count(Workspace* workspace, u64 count) {
    assert(workspace != nullptr);

    MsgBuf message = { .len = 0 };
    msgbuf_append_u64(&message, count);
    const char* suffix = " substitutions";
    if (count == 1U) {
        suffix = " substitution";
    }
    msgbuf_append(&message, slice_from_cstr(suffix));
    msgbuf_publish(workspace, &message);
}

/**
 * opens an undo group, executes all substitution edits in it and updates buffer
 * views and change mappings. the caller commits the group.
 *
 * @param edit active edit context for the target view and buffer, must not be null.
 * @param edits normalized selection set of substitution spans, must not be null.
 * @param slices replacement byte slices aligned with edits, must not be null.
 * @param count number of substitution edits.
 * @return success when applied, or the first group, sweep, or mapping error.
 */
[[nodiscard]] static ExecStatus sweep_edits(
    EditCtx* edit,
    SelectionSet* edits,
    const ByteSlice* slices,
    u64 count
) {
    assert(edit != nullptr);
    assert(edits != nullptr);
    assert(count == 0 || slices != nullptr);

    ExecStatus status = ed_group_begin(edit);
    if (status != STATUS_OK) {
        return status;
    }
    status = ed_sweep_other(
        edit, edits, (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER }, slices, count
    );
    if (status != STATUS_OK) {
        return status;
    }
    return ed_changes_finish(edit, true, ASSOC_AFTER);
}

/**
 * finalizes a substitution job by building edit spans and replacement slices,
 * applying them in one undo group unless an insert group is open, and releasing
 * job resources before the commit, whose hooks may start another job.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or the first allocation or edit error.
 */
[[nodiscard]] static ExecStatus apply_substitution(Workspace* workspace) {
    assert(workspace != nullptr);

    StructJob* job = &workspace->job.structural;
    const ViewId view_id = workspace->job.view;
    BufferSlot* slot = ws_buffer(workspace, workspace->job.buffer);
    View* view = ws_view(workspace, view_id);
    ExecStatus status = STATUS_OK;
    SelectionSet* edits = nullptr;
    status = sel_set_create(workspace->allocator, &edits);
    if (status != STATUS_OK) {
        structural_job_release(job);
        return status;
    }

    bool applied = false;
    const u64 count = edit_hits(job);
    EditCtx edit = {
        .ws = workspace,
        .view_id = view_id,
        .view = view,
        .slot = slot,
        .buf = slot->buf,
    };
    workspace->job.kind = JOB_NONE;
    if (count == 0) {
        ws_set_message(workspace, empty_result_message(STRUCT_SUBSTITUTE));
        goto cleanup;
    }
    if (slot->group_open) {
        ws_set_message(workspace, "substitute cancelled: buffer is being edited");
        goto cleanup;
    }

    status = build_edit_set(job, edits);
    if (status == STATUS_OK) {
        status = build_slices(job);
    }
    if (status != STATUS_OK) {
        goto cleanup;
    }

    status = sweep_edits(
        &edit, edits,
        reinterpret_cast(
            const ByteSlice*, reinterpret_cast(const void*, byte_buffer_data(job->slices))
        ),
        count
    );
    applied = status == STATUS_OK;

cleanup:
    sel_set_destroy(edits);
    structural_job_release(job);
    if (!applied) {
        return status;
    }
    TRY(ed_group_commit(&edit));
    publish_count(workspace, count);
    return STATUS_OK;
}

/**
 * completes a selection-based structural job by either installing its resulting
 * selections or discarding empty results and restoring preview origin state.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or an allocation or normalization error.
 */
[[nodiscard]] static ExecStatus finish_selection_op(Workspace* workspace) {
    assert(workspace != nullptr);

    const StructJob* job = &workspace->job.structural;
    View* view = ws_view(workspace, workspace->job.view);
    assert(buffer_id_eq(view->buffer, workspace->job.buffer));

    const bool is_preview = job->purpose == STRUCT_PREVIEW;
    const u64 count = selection_hits(job);
    const bool matched = job->op == STRUCT_KEEP || job->op == STRUCT_REMOVE || job->match_total > 0;
    ExecStatus status = STATUS_OK;
    if (count == 0 || !matched) {
        if (is_preview) {
            status = search_restore_origin(workspace, view);
        } else {
            ws_set_message(workspace, empty_result_message(job->op));
        }
    } else {
        status = install_hits(view, job);
    }
    job_cancel(workspace);
    return status;
}

/**
 * dispatches finalization when all source selections in a structural job have
 * been processed.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or the first finalization error.
 */
[[nodiscard]] static ExecStatus finish_job(Workspace* workspace) {
    assert(workspace != nullptr);

    switch (workspace->job.structural.op) {
    case STRUCT_SUBSTITUTE:
        return apply_substitution(workspace);
    case STRUCT_SELECT:
    case STRUCT_SPLIT:
    case STRUCT_KEEP:
    case STRUCT_REMOVE:
        return finish_selection_op(workspace);
    }
    return STATUS_OK;
}

/**
 * advances the regex iterator for the current source selection by one step,
 * initializing the iterator on demand and handling match or completion events.
 *
 * @param workspace active workspace, must not be null.
 * @param job active structural job, must not be null.
 * @param budget execution budget limiting bytes and wall time.
 * @param should_yield output flag set to true when the slice budget is exhausted.
 * @return success on step completion, or an allocation or match error.
 */
[[nodiscard]] static ExecStatus step_current_source(
    const Workspace* workspace,
    StructJob* job,
    RegexBudget budget,
    bool* should_yield
) {
    assert(workspace != nullptr);
    assert(job != nullptr);
    assert(should_yield != nullptr);

    *should_yield = false;
    if (job->iter == nullptr) {
        bool should_scan = true;
        const ExecStatus init_status = begin_source(job, job->src, &should_scan);
        if (init_status != STATUS_OK) {
            return init_status;
        }
        if (!should_scan) {
            return end_source(job, false);
        }
    }

    const Buffer* buffer = job_buffer(workspace);
    const TextSource text = buffer_text_source(buffer);
    RegexMatch match = { 0 };
    const RegexStep step = regex_iter_next(job->iter, text, budget, &match);
    switch (step) {
    case REGEX_STEP_MORE:
        *should_yield = true;
        return STATUS_OK;
    case REGEX_STEP_NOT_FOUND:
        return end_source(job, false);
    case REGEX_STEP_FOUND: {
        bool done = false;
        const ExecStatus match_status = on_match(job, &match, text, &done);
        if (match_status != STATUS_OK || !done) {
            return match_status;
        }
        return end_source(job, true);
    }
    }
    return STATUS_OK;
}

/**
 * advances the active structural job within the provided budget across source
 * selections, applying selection updates or substitution edits on completion.
 *
 * @param workspace active workspace with a running structural job, must not be null.
 * @param budget execution budget limiting bytes and wall time per slice.
 * @return success on slice completion or job finish, or a runtime error.
 */
[[nodiscard]] ExecStatus structural_job_run(Workspace* workspace, RegexBudget budget) {
    assert(workspace != nullptr);
    assert(workspace->job.kind == JOB_STRUCTURAL);

    StructJob* job = &workspace->job.structural;
    while (true) {
        if (job->cur >= sel_set_count(job->src)) {
            return finish_job(workspace);
        }

        bool should_yield = false;
        const ExecStatus status = step_current_source(workspace, job, budget, &should_yield);
        if (status != STATUS_OK || should_yield) {
            return status;
        }
        if (budget.deadline_ns != 0 && fs_monotonic_ns() >= budget.deadline_ns) {
            return STATUS_OK;
        }
    }
}

/**
 * destroys compiled pattern, iterator, and scratch buffer state owned by a
 * structural job while keeping reusable buffer capacity.
 *
 * @param job structural job to release, must not be null.
 */
void structural_job_release(StructJob* job) {
    assert(job != nullptr);

    if (job->iter != nullptr) {
        regex_iter_destroy(job->iter);
        job->iter = nullptr;
    }
    regex_destroy(job->re);
    job->re = nullptr;
    byte_buffer_clear(job->hits);
    byte_buffer_clear(job->text);
    byte_buffer_clear(job->slices);
}

/**
 * remaps source selections across a position map after buffer edits or undo
 * steps and restarts the structural scan from the mapped selections.
 *
 * @param workspace active workspace with a running structural job, must not be null.
 * @param map position mapping describing the buffer edits, must not be null.
 * @return success on completion, or an allocation or normalization error.
 */
[[nodiscard]] ExecStatus structural_job_remap(Workspace* workspace, const PosMap* map) {
    assert(workspace != nullptr);
    assert(workspace->job.kind == JOB_STRUCTURAL);
    assert(map != nullptr);

    StructJob* job = &workspace->job.structural;
    const Buffer* buffer = job_buffer(workspace);
    ExecStatus status = pos_map_selections(map, job->src);
    if (status != STATUS_OK) {
        return status;
    }

    const u64 total = buffer_total_bytes(buffer);
    status = sel_set_clamp(job->src, total);
    if (status != STATUS_OK) {
        return status;
    }

    const u64 count = sel_set_count(job->src);
    Selection* items = sel_set_items_mut(job->src);
    for (u64 index = 0; index < count; index += 1U) {
        items[index].anchor = search_snap_cp(buffer, items[index].anchor);
        items[index].head = search_snap_cp(buffer, items[index].head);
    }

    status = sel_set_normalize(job->src);
    if (status != STATUS_OK) {
        return status;
    }
    reset_scan(job);
    return STATUS_OK;
}

/**
 * computes the active structural job's completion progress as a whole
 * percentage capped below one hundred until the job finishes.
 *
 * @param workspace active workspace, must not be null.
 * @return completion percentage in the range zero through ninety-nine.
 */
[[nodiscard]] u32 structural_job_progress(const Workspace* workspace) {
    assert(workspace != nullptr);

    const StructJob* job = &workspace->job.structural;
    if (job->total_bytes == 0) {
        return 0;
    }

    u64 done = job->done_bytes;
    const bool has_active_source = job->iter != nullptr && job->cur < sel_set_count(job->src);
    if (has_active_source) {
        const Selection selection = sel_set_items(job->src)[job->cur];
        const u64 offset =
            min_u64(max_u64(regex_iter_pos(job->iter), sel_start(selection)), sel_end(selection));
        done += offset - sel_start(selection);
    }
    return u32_from_u64(min_u64(done * 100U / job->total_bytes, STRUCT_PROGRESS_CAP));
}

/**
 * compiles the structural pattern, clones source selections and replacement
 * template, and installs the job into the workspace job slot.
 *
 * @param workspace active workspace, must not be null.
 * @param spec structural operation parameters, must not be null.
 * @param error output error details when pattern compilation fails, must not be null.
 * @return success on startup, or a compilation or allocation error.
 */
[[nodiscard]] static ExecStatus structural_begin(
    Workspace* workspace,
    const StructSpec* spec,
    RegexError* error
) {
    assert(workspace != nullptr);
    assert(spec != nullptr);
    assert(error != nullptr);

    job_cancel(workspace);
    StructJob* job = &workspace->job.structural;
    job->allocator = workspace->allocator;
    ExecStatus status = regex_compile(workspace->allocator, spec->pattern, &job->re, error);
    if (status != STATUS_OK) {
        return status;
    }

    SelectionSet* cloned = nullptr;
    status = sel_set_clone(workspace->allocator, spec->source, &cloned);
    if (status == STATUS_OK) {
        status = ensure_buf(&job->tmpl, job->allocator);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_resize(job->tmpl, spec->replacement.len);
    }
    if (status != STATUS_OK) {
        sel_set_destroy(cloned);
        regex_destroy(job->re);
        job->re = nullptr;
        return status;
    }
    sel_set_destroy(job->src);
    job->src = cloned;
    if (spec->replacement.len > 0) {
        core_memcpy(
            byte_buffer_mutable_data(job->tmpl), spec->replacement.ptr, spec->replacement.len
        );
    }

    reset_scan(job);
    job->op = spec->op;
    job->purpose = spec->purpose;
    job->global = spec->global;
    workspace->job.view = spec->view;
    workspace->job.buffer = ws_view_const(workspace, spec->view)->buffer;
    workspace->job.kind = JOB_STRUCTURAL;
    return STATUS_OK;
}

/**
 * maps a prompt kind to the corresponding structural selection operation.
 *
 * @param kind prompt kind from the command line.
 * @return structural operation matching the prompt kind.
 */
[[nodiscard]] static StructOp op_for_prompt(PromptKind kind) {
    switch (kind) {
    case PROMPT_SPLIT:
        return STRUCT_SPLIT;
    case PROMPT_KEEP:
        return STRUCT_KEEP;
    case PROMPT_REMOVE:
        return STRUCT_REMOVE;
    case PROMPT_COMMAND:
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
    case PROMPT_SELECT:
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
    case PROMPT_RENAME:
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
        return STRUCT_SELECT;
    }
    return STRUCT_SELECT;
}

/**
 * returns the direction recorded on the last search pattern, defaulting to
 * forward when no prior pattern is stored.
 *
 * @param workspace active workspace, must not be null.
 * @return search direction to preserve when committing a pattern.
 */
[[nodiscard]] static RegexDir last_dir(const Workspace* workspace) {
    assert(workspace != nullptr);

    if (workspace->last_search.has_pattern) {
        return workspace->last_search.dir;
    }
    return REGEX_DIR_FORWARD;
}

/**
 * opens a structural selection prompt, cancelling any active background job and
 * capturing the focused view's current selections and scroll anchor for live
 * preview restoration.
 *
 * @param workspace active workspace, must not be null.
 * @param kind structural prompt variant determining the operation.
 * @return success on completion, or an allocation or prompt open error.
 */
[[nodiscard]] ExecStatus structural_prompt_open(Workspace* workspace, PromptKind kind) {
    assert(workspace != nullptr);

    job_cancel(workspace);
    View* view = ws_focused_view(workspace);
    SelectionSet* fresh_orig = nullptr;
    const ExecStatus status = sel_set_clone(workspace->allocator, view->sel, &fresh_orig);
    if (status != STATUS_OK) {
        return status;
    }
    sel_set_destroy(workspace->prompt.orig_sel);
    workspace->prompt.orig_sel = fresh_orig;
    workspace->prompt.orig_anchor = view->anchor;
    workspace->prompt.count = 1;
    return ex_prompt_open(workspace, kind);
}

/**
 * restarts a preview structural selection job over the saved origin
 * selections whenever the prompt pattern changes, restoring the origin state
 * when the pattern is empty or invalid.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or an allocation or restoration error.
 */
[[nodiscard]] ExecStatus structural_prompt_changed(Workspace* workspace) {
    assert(workspace != nullptr);

    job_cancel(workspace);
    View* view = ws_focused_view(workspace);
    if (byte_buffer_length(workspace->prompt.text) == 0) {
        return search_restore_origin(workspace, view);
    }

    const StructSpec spec = {
        .pattern = byte_buffer_slice(workspace->prompt.text),
        .replacement = slice_empty(),
        .source = workspace->prompt.orig_sel,
        .view = session_focus(workspace->session),
        .op = op_for_prompt(workspace->prompt.kind),
        .purpose = STRUCT_PREVIEW,
        .global = true,
    };
    RegexError error = { 0 };
    const ExecStatus status = structural_begin(workspace, &spec, &error);
    if (status == STATUS_ERR_INVALID) {
        return search_restore_origin(workspace, view);
    }
    if (status != STATUS_OK) {
        return status;
    }
    return job_first_slice(workspace);
}

/**
 * restores the saved origin selections, validates and stores the pattern,
 * closes the prompt, and starts the confirmed structural selection job.
 * results that would leave zero selections are discarded.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or an allocation or selection error.
 */
[[nodiscard]] ExecStatus structural_prompt_confirm(Workspace* workspace) {
    assert(workspace != nullptr);

    job_cancel(workspace);
    View* view = ws_focused_view(workspace);
    const bool has_typed = byte_buffer_length(workspace->prompt.text) > 0;
    const PromptKind kind = workspace->prompt.kind;
    ExecStatus status = search_restore_origin(workspace, view);
    if (status != STATUS_OK) {
        ex_prompt_close(workspace);
        return status;
    }
    if (!has_typed && !workspace->last_search.has_pattern) {
        ex_prompt_close(workspace);
        ws_set_message(workspace, "no previous search pattern");
        return STATUS_OK;
    }

    ByteSlice pattern = byte_buffer_slice(workspace->last_search.pattern);
    if (has_typed) {
        pattern = byte_buffer_slice(workspace->prompt.text);
    }
    const StructSpec spec = {
        .pattern = pattern,
        .replacement = slice_empty(),
        .source = view->sel,
        .view = session_focus(workspace->session),
        .op = op_for_prompt(kind),
        .purpose = STRUCT_CONFIRM,
        .global = true,
    };
    RegexError error = { 0 };
    status = structural_begin(workspace, &spec, &error);
    if (status == STATUS_ERR_INVALID) {
        ex_prompt_close(workspace);
        search_report_invalid(workspace, error);
        return STATUS_OK;
    }
    if (status != STATUS_OK) {
        ex_prompt_close(workspace);
        return status;
    }

    if (has_typed) {
        status = search_commit_pattern(workspace, pattern, last_dir(workspace));
    } else {
        status = STATUS_OK;
    }
    ex_prompt_close(workspace);
    if (status != STATUS_OK) {
        return status;
    }
    return job_first_slice(workspace);
}

/**
 * replaces the first match, or every match when global is true, inside each
 * selection of the focused view using template expansion, committing all edits
 * in a single undo group once scanning finishes. an empty pattern reuses the
 * last committed search pattern.
 *
 * @param workspace active workspace, must not be null.
 * @param pattern regular expression pattern bytes, or empty to reuse last search.
 * @param replacement expansion template applied to each match.
 * @param global true to replace every match inside each selection.
 * @return success on job start, invalid status on unusable pattern, or an error.
 */
[[nodiscard]] ExecStatus structural_substitute(
    Workspace* workspace,
    ByteSlice pattern,
    ByteSlice replacement,
    bool global
) {
    assert(workspace != nullptr);

    const bool has_typed = pattern.len > 0;
    if (!has_typed) {
        if (!workspace->last_search.has_pattern) {
            ws_set_message(workspace, "no previous search pattern");
            return STATUS_ERR_INVALID;
        }
        pattern = byte_buffer_slice(workspace->last_search.pattern);
    }

    View* view = ws_focused_view(workspace);
    const StructSpec spec = {
        .pattern = pattern,
        .replacement = replacement,
        .source = view->sel,
        .view = session_focus(workspace->session),
        .op = STRUCT_SUBSTITUTE,
        .purpose = STRUCT_CONFIRM,
        .global = global,
    };
    RegexError error = { 0 };
    ExecStatus status = structural_begin(workspace, &spec, &error);
    if (status == STATUS_ERR_INVALID) {
        search_report_invalid(workspace, error);
        return STATUS_ERR_INVALID;
    }
    if (status != STATUS_OK) {
        return status;
    }
    if (has_typed) {
        status = search_commit_pattern(workspace, pattern, last_dir(workspace));
        if (status != STATUS_OK) {
            return status;
        }
    }
    return job_first_slice(workspace);
}
