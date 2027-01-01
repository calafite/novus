/*
 * author: Walter Linhares
 * created: 2026-11-10
 * modified: 2027-01-01
 */
#include "search.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "ex.h"
#include "job.h"
#include "msgbuf.h"
#include "registers.h"
#include "workspace_internal.h"
#include "regex/regex.h"
#include "selection/motion.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "text/utf8.h"

#include <assert.h>

static constexpr u64 SEARCH_SELECTION_MAX = 16384;
static constexpr u64 SEARCH_PROGRESS_CAP = 99;
static constexpr u64 SEARCH_ESCAPE_FACTOR = 5;

typedef struct {
    ByteSlice pattern;
    ViewId view;
    RegexDir dir;
    SearchPurpose purpose;
    bool extend;
    bool from_is_point;
    u32 count;
    u64 from;
} SearchSpec;

typedef enum : u8 {
    NEXT_RUN = 0,
    NEXT_DONE,
} NextStep;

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
 * publishes a diagnostic message describing a regular expression compilation
 * failure and the byte offset where parsing failed.
 *
 * @param workspace active workspace, must not be null.
 * @param error regular expression error kind and failing offset.
 */
void search_report_invalid(Workspace* workspace, RegexError error) {
    assert(workspace != nullptr);

    MsgBuf message = { .len = 0 };
    msgbuf_append(&message, slice_from_cstr("invalid pattern: "));
    msgbuf_append(&message, regex_error_message(error.kind));
    msgbuf_append(&message, slice_from_cstr(" (at byte "));
    msgbuf_append_u64(&message, error.offset);
    msgbuf_append(&message, slice_from_cstr(")"));
    msgbuf_publish(workspace, &message);
}

/**
 * aligns a byte offset backward to the start of the UTF-8 codepoint containing
 * it, clamping to the end of the buffer when out of range.
 *
 * @param buffer source text buffer, must not be null.
 * @param offset candidate byte offset to align.
 * @return codepoint-aligned byte offset within the buffer.
 */
[[nodiscard]] u64 search_snap_cp(const Buffer* buffer, u64 offset) {
    assert(buffer != nullptr);

    const u64 total = buffer_total_bytes(buffer);
    if (offset >= total) {
        return total;
    }
    for (u64 back = 1; back <= 3U && back <= offset; back += 1U) {
        u8 bytes[4];
        const u64 start = offset - back;
        const u64 available = min_u64(4U, total - start);
        TextToken token = { 0 };
        const bool decoded = buffer_read(buffer, start, available, bytes) == STATUS_OK
                             && utf8_decode_next(slice_from_parts(bytes, available), 0, &token);
        if (!decoded) {
            return offset;
        }
        if (!token.is_raw_byte && token.byte_len > back) {
            return start;
        }
    }
    return offset;
}

/**
 * advances one UTF-8 codepoint or raw byte forward from the given offset,
 * clamping at the buffer end.
 *
 * @param buffer source text buffer, must not be null.
 * @param offset starting byte offset.
 * @return byte offset immediately following the codepoint at offset.
 */
[[nodiscard]] static u64 next_codepoint(const Buffer* buffer, u64 offset) {
    assert(buffer != nullptr);

    const u64 total = buffer_total_bytes(buffer);
    if (offset >= total) {
        return total;
    }
    u8 bytes[4];
    const u64 available = min_u64(4U, total - offset);
    TextToken token = { 0 };
    const bool decoded = buffer_read(buffer, offset, available, bytes) == STATUS_OK
                         && utf8_decode_next(slice_from_parts(bytes, available), 0, &token);
    if (!decoded) {
        return offset + 1U;
    }
    return offset + token.byte_len;
}

/**
 * moves one UTF-8 codepoint backward from the given offset, clamping at zero.
 *
 * @param buffer source text buffer, must not be null.
 * @param offset starting byte offset.
 * @return starting byte offset of the preceding codepoint, or zero.
 */
[[nodiscard]] static u64 prev_codepoint(const Buffer* buffer, u64 offset) {
    assert(buffer != nullptr);

    if (offset == 0) {
        return 0;
    }
    return search_snap_cp(buffer, offset - 1U);
}

/**
 * returns the exclusive boundary offset for a search pass in the given
 * direction.
 *
 * @param direction search direction.
 * @param total total byte length of the target buffer.
 * @return buffer end for forward search, or zero for backward search.
 */
[[nodiscard]] static u64 pass_bound(RegexDir direction, u64 total) {
    switch (direction) {
    case REGEX_DIR_FORWARD:
        return total;
    case REGEX_DIR_BACKWARD:
        return 0;
    }
    return 0;
}

/**
 * computes the absolute byte distance between two buffer offsets.
 *
 * @param first first byte offset.
 * @param second second byte offset.
 * @return unsigned difference between the two offsets.
 */
[[nodiscard]] static u64 span_between(u64 first, u64 second) {
    if (first > second) {
        return first - second;
    }
    return second - first;
}

/**
 * returns the buffer targeted by the workspace's active background job.
 *
 * @param workspace active workspace, must not be null.
 * @return read-only pointer to the active job's buffer.
 */
[[nodiscard]] static const Buffer* job_buffer(const Workspace* workspace) {
    assert(workspace != nullptr);

    return ws_buffer_const(workspace, workspace->job.buffer)->buf;
}

typedef struct {
    u64 total;
    u64 from;
    u64 skip;
} IterSpec;

/**
 * initializes a single search iteration from the given starting offset to the
 * directional buffer boundary.
 *
 * @param job active search job state, must not be null.
 * @param spec buffer length, starting offset, and suppressed empty-match offset.
 */
static void begin_iteration(SearchJob* job, IterSpec spec) {
    assert(job != nullptr);

    job->origin = spec.from;
    job->skip_empty_at = spec.skip;
    job->pass2 = false;
    const u64 bound = pass_bound(job->dir, spec.total);
    job->pass_len = span_between(bound, spec.from);
    RegexRangeSpec range = { .from_offset = spec.from, .bound_offset = bound };
    regex_search_reset(job->search, job->dir, range);
}

/**
 * wraps the search around to the opposite end of the buffer for a second pass
 * when the first pass did not start at the directional edge.
 *
 * @param job active search job state, must not be null.
 * @param total total byte length of the buffer.
 * @return true if a second pass was started, or false if wrapping is unneeded.
 */
[[nodiscard]] static bool begin_second_pass(SearchJob* job, u64 total) {
    assert(job != nullptr);

    bool needed = false;
    if (job->dir == REGEX_DIR_FORWARD) {
        needed = job->origin > 0;
    } else {
        needed = job->origin < total;
    }
    if (job->pass2 || !needed) {
        return false;
    }
    job->pass2 = true;
    job->wrapped = true;
    job->skip_empty_at = REGEX_NO_POS;
    u64 from = total;
    if (job->dir == REGEX_DIR_FORWARD) {
        from = 0;
    }
    RegexRangeSpec range = { .from_offset = from, .bound_offset = pass_bound(job->dir, total) };
    regex_search_reset(job->search, job->dir, range);
    return true;
}

/**
 * advances past a suppressed zero-width match at the search origin so repeated
 * searches do not stall on the same empty position.
 *
 * @param job active search job state, must not be null.
 * @param buffer source text buffer, must not be null.
 * @param total total byte length of the buffer.
 * @return true if the search advanced within the current pass, or false at edge.
 */
[[nodiscard]] static bool skip_past_origin(SearchJob* job, const Buffer* buffer, u64 total) {
    assert(job != nullptr);
    assert(buffer != nullptr);

    u64 from = 0;
    switch (job->dir) {
    case REGEX_DIR_FORWARD:
        if (job->origin >= total) {
            return false;
        }
        from = next_codepoint(buffer, job->origin);
        break;
    case REGEX_DIR_BACKWARD:
        if (job->origin == 0) {
            return false;
        }
        from = prev_codepoint(buffer, job->origin);
        break;
    }
    job->skip_empty_at = REGEX_NO_POS;
    RegexRangeSpec range = { .from_offset = from, .bound_offset = pass_bound(job->dir, total) };
    regex_search_reset(job->search, job->dir, range);
    return true;
}

/**
 * converts a matched regex byte span into an oriented selection, expanding
 * zero-width matches before buffer end to cover one grapheme cluster.
 *
 * @param buffer source text buffer, must not be null.
 * @param span matched byte span.
 * @param direction search direction determining selection orientation.
 * @return selection covering the match.
 */
[[nodiscard]] static Selection hit_selection(
    const Buffer* buffer,
    RegexSpan span,
    RegexDir direction
) {
    assert(buffer != nullptr);

    const bool forward = direction == REGEX_DIR_FORWARD;
    if (span.start != span.end) {
        return sel_from_range(span.start, span.end, forward);
    }
    if (span.start >= buffer_total_bytes(buffer)) {
        return sel_point(span.start);
    }
    Scan scan = { 0 };
    scan_init(&scan, buffer);
    return sel_from_range(span.start, scan_next_boundary(&scan, span.start), forward);
}

/**
 * clones a saved selection set into the view, clamping offsets to the current
 * buffer size and resetting goal columns.
 *
 * @param workspace active workspace, must not be null.
 * @param view target view to update, must not be null.
 * @param source selection set to clone, must not be null.
 * @return success on completion, or an allocation or normalization error.
 */
[[nodiscard]] static ExecStatus install_clone(
    Workspace* workspace,
    View* view,
    const SelectionSet* source
) {
    assert(workspace != nullptr);
    assert(view != nullptr);
    assert(source != nullptr);

    SelectionSet* fresh = nullptr;
    ExecStatus status = sel_set_clone(workspace->allocator, source, &fresh);
    if (status == STATUS_OK) {
        const u64 total = buffer_total_bytes(ws_buffer_const(workspace, view->buffer)->buf);
        status = sel_set_clamp(fresh, total);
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
 * restores the scroll anchor and clamped origin selections saved when the
 * interactive prompt opened. when the text changed under the prompt, the anchor
 * moves to a line start and the selections to character boundaries.
 *
 * @param workspace active workspace, must not be null.
 * @param view target view to update, must not be null.
 * @return success on completion, or an allocation or normalization error.
 */
[[nodiscard]] ExecStatus search_restore_origin(Workspace* workspace, View* view) {
    assert(workspace != nullptr);
    assert(view != nullptr);

    const Buffer* buffer = ws_buffer_const(workspace, view->buffer)->buf;
    ScrollAnchor anchor = workspace->prompt.orig_anchor;
    const u64 wanted = min_u64(anchor.top_line_byte, buffer_total_bytes(buffer));
    u64 line = 0;
    TRY(buffer_line_at(buffer, wanted, &line, &anchor.top_line_byte));
    if (anchor.top_line_byte != workspace->prompt.orig_anchor.top_line_byte) {
        anchor.top_visual_row = 0U;
    }
    view->anchor = anchor;
    TRY(install_clone(workspace, view, workspace->prompt.orig_sel));
    Selection* items = sel_set_items_mut(view->sel);
    const u64 count = sel_set_count(view->sel);
    for (u64 index = 0; index < count; index += 1U) {
        items[index].anchor = search_snap_cp(buffer, items[index].anchor);
        items[index].head = search_snap_cp(buffer, items[index].head);
    }
    return sel_set_normalize(view->sel);
}

/**
 * appends matched selections onto the view's existing set, marks the final
 * match as primary, and normalizes the resulting selection set. a failure
 * leaves the view's selections as they were.
 *
 * @param workspace active workspace, must not be null.
 * @param view target view to update, must not be null.
 * @param hits matched selections array, must not be null when count is nonzero.
 * @param count number of matched selections.
 * @return success on completion, or an allocation or normalization error.
 */
[[nodiscard]] static ExecStatus push_hit_selections(
    Workspace* workspace,
    View* view,
    const Selection* hits,
    u64 count
) {
    assert(workspace != nullptr);
    assert(view != nullptr);
    assert(count == 0 || hits != nullptr);

    SelectionSet* fresh = nullptr;
    ExecStatus status = sel_set_clone(workspace->allocator, view->sel, &fresh);
    for (u64 index = 0; index < count && status == STATUS_OK; index += 1U) {
        status = sel_set_push(fresh, hits[index]);
    }
    if (status == STATUS_OK) {
        sel_set_set_primary(fresh, sel_set_count(fresh) - 1U);
        status = sel_set_normalize(fresh);
    }
    if (status == STATUS_OK) {
        sel_set_swap(view->sel, fresh);
    }
    sel_set_destroy(fresh);
    return status;
}

/**
 * installs matched search selections into the view, either replacing all
 * selections or extending the existing set in select mode.
 *
 * @param workspace active workspace, must not be null.
 * @param view target view to update, must not be null.
 * @param job completed search job holding matched hits, must not be null.
 * @return success on completion, or an allocation or normalization error.
 */
[[nodiscard]] static ExecStatus apply_hits(Workspace* workspace, View* view, const SearchJob* job) {
    assert(workspace != nullptr);
    assert(view != nullptr);
    assert(job != nullptr);

    const u64 count = byte_buffer_length(job->hits) / static_cast(u64, sizeof(Selection));
    const bool is_preview = job->purpose == SEARCH_PREVIEW;
    if (count == 0) {
        if (is_preview) {
            return search_restore_origin(workspace, view);
        }
        return STATUS_OK;
    }

    const Selection* hits = reinterpret_cast(
        const Selection*, reinterpret_cast(const void*, byte_buffer_data(job->hits))
    );
    ExecStatus status = STATUS_OK;
    if (is_preview) {
        status = install_clone(workspace, view, workspace->prompt.orig_sel);
        if (status != STATUS_OK) {
            return status;
        }
    }

    if (!job->extend) {
        status = sel_set_assign_single(view->sel, hits[count - 1U]);
    } else {
        status = push_hit_selections(workspace, view, hits, count);
    }
    if (status != STATUS_OK) {
        return status;
    }
    return goal_cols_reset(&view->goals, sel_set_count(view->sel));
}

/**
 * applies final search results to the target view, reports status messages for
 * missed or wrapped confirmed searches, and clears the active job.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or an allocation or normalization error.
 */
[[nodiscard]] static ExecStatus finish_search(Workspace* workspace) {
    assert(workspace != nullptr);

    const Job* job = &workspace->job;
    const SearchJob* search_job = &job->search;
    View* view = ws_view(workspace, job->view);
    assert(buffer_id_eq(view->buffer, job->buffer));

    const bool found = byte_buffer_length(search_job->hits) > 0;
    const ExecStatus status = apply_hits(workspace, view, search_job);
    const bool report_status = search_job->purpose != SEARCH_PREVIEW && status == STATUS_OK;
    if (report_status) {
        if (!found) {
            ws_set_error(workspace, "no match");
        } else if (search_job->wrapped) {
            ws_set_message(workspace, "search wrapped");
        }
    }
    job_cancel(workspace);
    return status;
}

/**
 * processes a single regex match during a search job, skipping suppressed
 * empty matches at the origin and starting subsequent count iterations.
 *
 * @param workspace active workspace, must not be null.
 * @param span matched byte span.
 * @param next output control step indicating whether scanning should continue.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus record_hit(Workspace* workspace, RegexSpan span, NextStep* next) {
    assert(workspace != nullptr);
    assert(next != nullptr);

    SearchJob* job = &workspace->job.search;
    const Buffer* buffer = job_buffer(workspace);
    const u64 total = buffer_total_bytes(buffer);
    *next = NEXT_RUN;

    const bool skip_empty = span.start == span.end && span.start == job->skip_empty_at;
    if (skip_empty) {
        const bool continued =
            skip_past_origin(job, buffer, total) || begin_second_pass(job, total);
        if (!continued) {
            *next = NEXT_DONE;
        }
        return STATUS_OK;
    }

    const Selection hit = hit_selection(buffer, span, job->dir);
    ExecStatus status = ensure_buf(&job->hits, job->allocator);
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            job->hits,
            slice_from_parts(reinterpret_cast(const u8*, &hit), static_cast(u64, sizeof(hit)))
        );
    }
    if (status != STATUS_OK) {
        return status;
    }
    job->remaining -= 1U;
    if (job->remaining == 0) {
        *next = NEXT_DONE;
        return STATUS_OK;
    }

    const bool forward = job->dir == REGEX_DIR_FORWARD;
    u64 from = sel_start(hit);
    if (forward) {
        from = sel_end(hit);
    }
    u64 skip = REGEX_NO_POS;
    if (!forward || sel_is_empty(hit)) {
        skip = from;
    }
    IterSpec iter_spec = { .total = total, .from = from, .skip = skip };
    begin_iteration(job, iter_spec);
    return STATUS_OK;
}

/**
 * advances the active search job within the provided budget, wrapping once
 * around buffer boundaries and applying matched selections upon completion.
 *
 * @param workspace active workspace with a running search job, must not be null.
 * @param budget execution budget limiting bytes and wall time per slice.
 * @return success on slice completion or job finish, or a runtime error.
 */
[[nodiscard]] ExecStatus search_job_run(Workspace* workspace, RegexBudget budget) {
    assert(workspace != nullptr);
    assert(workspace->job.kind == JOB_SEARCH);

    SearchJob* job = &workspace->job.search;
    while (true) {
        const Buffer* buffer = job_buffer(workspace);
        const TextSource text = buffer_text_source(buffer);
        const RegexStep step = regex_search_step(job->search, text, budget);
        NextStep next = NEXT_RUN;
        switch (step) {
        case REGEX_STEP_MORE:
            return STATUS_OK;
        case REGEX_STEP_NOT_FOUND:
            if (!begin_second_pass(job, buffer_total_bytes(buffer))) {
                next = NEXT_DONE;
            }
            break;
        case REGEX_STEP_FOUND: {
            const RegexSpan span = regex_search_match(job->search).group[0];
            const ExecStatus status = record_hit(workspace, span, &next);
            if (status != STATUS_OK) {
                return status;
            }
            break;
        }
        }
        if (next == NEXT_DONE) {
            return finish_search(workspace);
        }
        if (budget.deadline_ns != 0 && fs_monotonic_ns() >= budget.deadline_ns) {
            return STATUS_OK;
        }
    }
}

/**
 * destroys compiled pattern and search state owned by a search job while
 * keeping its reusable hit buffer capacity.
 *
 * @param job search job to release, must not be null.
 */
void search_job_release(SearchJob* job) {
    assert(job != nullptr);

    regex_search_destroy(job->search);
    job->search = nullptr;
    regex_destroy(job->re);
    job->re = nullptr;
    byte_buffer_clear(job->hits);
}

/**
 * remaps accumulated search hits and the active search origin through a
 * position map after buffer edits or undo steps.
 *
 * @param workspace active workspace with a running search job, must not be null.
 * @param map position mapping describing the buffer edits, must not be null.
 * @return success after remapping the job state.
 */
[[nodiscard]] ExecStatus search_job_remap(Workspace* workspace, const PosMap* map) {
    assert(workspace != nullptr);
    assert(workspace->job.kind == JOB_SEARCH);
    assert(map != nullptr);

    SearchJob* job = &workspace->job.search;
    const Buffer* buffer = job_buffer(workspace);
    const u64 total = buffer_total_bytes(buffer);
    const u64 count = byte_buffer_length(job->hits) / static_cast(u64, sizeof(Selection));
    Selection* hits =
        reinterpret_cast(Selection*, reinterpret_cast(void*, byte_buffer_mutable_data(job->hits)));
    for (u64 index = 0; index < count; index += 1U) {
        hits[index].anchor = min_u64(pos_map_apply(map, hits[index].anchor, ASSOC_BEFORE), total);
        hits[index].head = min_u64(pos_map_apply(map, hits[index].head, ASSOC_BEFORE), total);
    }

    const u64 origin = search_snap_cp(buffer, pos_map_apply(map, job->origin, ASSOC_BEFORE));
    const bool on_second_pass = job->pass2;
    IterSpec iter_spec = { .total = total, .from = origin, .skip = REGEX_NO_POS };
    begin_iteration(job, iter_spec);
    if (on_second_pass) {
        static_cast(void, begin_second_pass(job, total));
    }
    return STATUS_OK;
}

/**
 * computes the active search job's completion progress as a whole percentage
 * capped below one hundred until the job finishes.
 *
 * @param workspace active workspace, must not be null.
 * @return completion percentage in the range zero through ninety-nine.
 */
[[nodiscard]] u32 search_job_progress(const Workspace* workspace) {
    assert(workspace != nullptr);

    const SearchJob* job = &workspace->job.search;
    const u64 total = buffer_total_bytes(job_buffer(workspace));
    if (total == 0) {
        return 0;
    }

    const bool forward = job->dir == REGEX_DIR_FORWARD;
    u64 pass_from = job->origin;
    u64 done = 0;
    if (job->pass2) {
        if (forward) {
            pass_from = 0;
        } else {
            pass_from = total;
        }
        done = job->pass_len;
    }
    done += span_between(regex_search_pos(job->search), pass_from);
    return u32_from_u64(min_u64(done * 100U / total, SEARCH_PROGRESS_CAP));
}

/**
 * compiles the search pattern, initializes the search cursor on the target
 * view's buffer, and installs the job into the workspace job slot.
 *
 * @param workspace active workspace, must not be null.
 * @param spec parameters describing pattern, direction, origin, and mode, must not be null.
 * @param error output details when pattern compilation fails, must not be null.
 * @return success on startup, or a compilation or initialization error.
 */
[[nodiscard]] static ExecStatus search_begin(
    Workspace* workspace,
    const SearchSpec* spec,
    RegexError* error
) {
    assert(workspace != nullptr);
    assert(spec != nullptr);
    assert(error != nullptr);

    job_cancel(workspace);
    SearchJob* job = &workspace->job.search;
    job->allocator = workspace->allocator;
    ExecStatus status = regex_compile(workspace->allocator, spec->pattern, &job->re, error);
    if (status != STATUS_OK) {
        return status;
    }

    const BufferId buffer_id = ws_view_const(workspace, spec->view)->buffer;
    const Buffer* buffer = ws_buffer_const(workspace, buffer_id)->buf;
    const u64 total = buffer_total_bytes(buffer);
    const u64 from = search_snap_cp(buffer, spec->from);
    const u64 bound = pass_bound(spec->dir, total);
    RegexSearchSpec search_spec = {
        .direction = spec->dir,
        .from_offset = from,
        .bound_offset = bound,
        .anchored = false,
    };
    status = regex_search_create(workspace->allocator, job->re, search_spec, &job->search);
    if (status != STATUS_OK) {
        regex_destroy(job->re);
        job->re = nullptr;
        return status;
    }

    const bool forward = spec->dir == REGEX_DIR_FORWARD;
    byte_buffer_clear(job->hits);
    job->remaining = max_u32(spec->count, 1U);
    job->dir = spec->dir;
    job->purpose = spec->purpose;
    job->extend = spec->extend;
    job->wrapped = false;
    u64 skip = REGEX_NO_POS;
    if (!forward || spec->from_is_point) {
        skip = from;
    }
    IterSpec iter_spec = { .total = total, .from = from, .skip = skip };
    begin_iteration(job, iter_spec);

    workspace->job.view = spec->view;
    workspace->job.buffer = buffer_id;
    workspace->job.kind = JOB_SEARCH;
    return STATUS_OK;
}

/**
 * chooses the starting byte offset of a search relative to a selection in the
 * requested direction so the search begins past or at the selection edge.
 *
 * @param primary primary selection to search from.
 * @param direction search direction.
 * @return selection end for forward searches, or selection start for backward.
 */
[[nodiscard]] static u64 spec_origin(Selection primary, RegexDir direction) {
    switch (direction) {
    case REGEX_DIR_FORWARD:
        return sel_end(primary);
    case REGEX_DIR_BACKWARD:
        return sel_start(primary);
    }
    return 0;
}

/**
 * stores the given pattern and direction as the workspace's last search and
 * updates the search register without disturbing the last yank register.
 *
 * @param workspace active workspace, must not be null.
 * @param pattern regular expression pattern bytes to store.
 * @param direction associated search direction.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus search_commit_pattern(
    Workspace* workspace,
    ByteSlice pattern,
    RegexDir direction
) {
    assert(workspace != nullptr);

    ExecStatus status = ensure_buf(&workspace->last_search.pattern, workspace->allocator);
    if (status == STATUS_OK) {
        status = byte_buffer_resize(workspace->last_search.pattern, pattern.len);
    }
    if (status != STATUS_OK) {
        workspace->last_search.has_pattern = false;
        return status;
    }
    if (pattern.len > 0) {
        core_memcpy(
            byte_buffer_mutable_data(workspace->last_search.pattern), pattern.ptr, pattern.len
        );
    }
    workspace->last_search.dir = direction;
    workspace->last_search.has_pattern = true;

    RegSlot slot = { 0 };
    reg_slot_init(&slot, workspace->allocator);
    status = reg_slot_push(&slot, pattern);
    if (status == STATUS_OK) {
        const RegId previous = workspace->regs.last_yank;
        reg_commit(&workspace->regs, REG_SEARCH, &slot);
        workspace->regs.last_yank = previous;
    }
    reg_slot_destroy(&slot);
    return status;
}

/**
 * derives the search direction from the currently active search prompt kind.
 *
 * @param workspace active workspace, must not be null.
 * @return backward direction for backward search prompts, otherwise forward.
 */
[[nodiscard]] static RegexDir prompt_dir(const Workspace* workspace) {
    assert(workspace != nullptr);

    if (workspace->prompt.kind == PROMPT_SEARCH_BWD) {
        return REGEX_DIR_BACKWARD;
    }
    return REGEX_DIR_FORWARD;
}

/**
 * opens the interactive search prompt in the requested direction and saves the
 * focused view's current selections and scroll anchor for live preview
 * restoration.
 *
 * @param workspace active workspace, must not be null.
 * @param direction initial search direction.
 * @param count repeat count applied when the search is confirmed.
 * @return success on completion, or an allocation or prompt open error.
 */
[[nodiscard]] ExecStatus search_prompt_open(Workspace* workspace, RegexDir direction, u32 count) {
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
    workspace->prompt.count = max_u32(count, 1U);

    PromptKind kind = PROMPT_SEARCH_FWD;
    switch (direction) {
    case REGEX_DIR_FORWARD:
        kind = PROMPT_SEARCH_FWD;
        break;
    case REGEX_DIR_BACKWARD:
        kind = PROMPT_SEARCH_BWD;
        break;
    }
    return ex_prompt_open(workspace, kind);
}

/**
 * cancels any active search job, restores the selections and scroll anchor
 * captured when the prompt opened, and closes the prompt.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or a selection restoration error.
 */
[[nodiscard]] ExecStatus search_prompt_cancel(Workspace* workspace) {
    assert(workspace != nullptr);

    job_cancel(workspace);
    const ExecStatus status = search_restore_origin(workspace, ws_focused_view(workspace));
    ex_prompt_close(workspace);
    return status;
}

/**
 * updates incremental search preview from the current prompt text, restarting
 * the preview search from the selections saved when the prompt opened.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or an allocation or restoration error.
 */
[[nodiscard]] ExecStatus search_prompt_changed(Workspace* workspace) {
    assert(workspace != nullptr);

    job_cancel(workspace);
    View* view = ws_focused_view(workspace);
    if (byte_buffer_length(workspace->prompt.text) == 0) {
        return search_restore_origin(workspace, view);
    }

    const RegexDir dir = prompt_dir(workspace);
    const Selection primary = sel_set_primary(workspace->prompt.orig_sel);
    const SearchSpec spec = {
        .pattern = byte_buffer_slice(workspace->prompt.text),
        .view = session_focus(workspace->session),
        .dir = dir,
        .purpose = SEARCH_PREVIEW,
        .extend = workspace->prompt.return_mode == MODE_SELECT,
        .from_is_point = sel_is_empty(primary),
        .count = 1,
        .from = spec_origin(primary, dir),
    };
    RegexError error = { 0 };
    const ExecStatus status = search_begin(workspace, &spec, &error);
    if (status == STATUS_ERR_INVALID) {
        return search_restore_origin(workspace, view);
    }
    if (status != STATUS_OK) {
        return status;
    }
    return job_first_slice(workspace);
}

/**
 * restores the saved origin state, validates and stores the search pattern,
 * closes the prompt, and starts the confirmed search job.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or an allocation or selection error.
 */
[[nodiscard]] ExecStatus search_prompt_confirm(Workspace* workspace) {
    assert(workspace != nullptr);

    job_cancel(workspace);
    View* view = ws_focused_view(workspace);
    const RegexDir dir = prompt_dir(workspace);
    const bool has_typed = byte_buffer_length(workspace->prompt.text) > 0;
    ExecStatus status = search_restore_origin(workspace, view);
    if (status != STATUS_OK) {
        ex_prompt_close(workspace);
        return status;
    }
    if (!has_typed && !workspace->last_search.has_pattern) {
        ex_prompt_close(workspace);
        ws_set_error(workspace, "no previous search pattern");
        return STATUS_OK;
    }

    const Selection primary = sel_set_primary(view->sel);
    ByteSlice pattern = byte_buffer_slice(workspace->last_search.pattern);
    if (has_typed) {
        pattern = byte_buffer_slice(workspace->prompt.text);
    }
    const SearchSpec spec = {
        .pattern = pattern,
        .view = session_focus(workspace->session),
        .dir = dir,
        .purpose = SEARCH_CONFIRM,
        .extend = workspace->prompt.return_mode == MODE_SELECT,
        .from_is_point = sel_is_empty(primary),
        .count = workspace->prompt.count,
        .from = spec_origin(primary, dir),
    };
    RegexError error = { 0 };
    status = search_begin(workspace, &spec, &error);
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
        status = search_commit_pattern(workspace, pattern, dir);
    } else {
        status = STATUS_OK;
    }
    workspace->last_search.dir = dir;
    ex_prompt_close(workspace);
    if (status != STATUS_OK) {
        return status;
    }
    return job_first_slice(workspace);
}

/**
 * repeats the last committed search pattern in its stored direction, or in
 * the opposite direction when reversed.
 *
 * @param edit active edit context, must not be null.
 * @param reverse true to invert the last search direction.
 * @param count number of matches to advance across.
 * @return success on completion, or an allocation or search startup error.
 */
[[nodiscard]] ExecStatus search_repeat(EditCtx* edit, bool reverse, u32 count) {
    assert(edit != nullptr);

    Workspace* workspace = edit->ws;
    if (!workspace->last_search.has_pattern) {
        ws_set_error(workspace, "no previous search pattern");
        return STATUS_OK;
    }

    const bool last_forward = workspace->last_search.dir == REGEX_DIR_FORWARD;
    RegexDir dir = REGEX_DIR_BACKWARD;
    if (last_forward != reverse) {
        dir = REGEX_DIR_FORWARD;
    }
    const Selection primary = sel_set_primary(edit->view->sel);
    const SearchSpec spec = {
        .pattern = byte_buffer_slice(workspace->last_search.pattern),
        .view = edit->view_id,
        .dir = dir,
        .purpose = SEARCH_REPEAT,
        .extend = workspace->modal.mode == MODE_SELECT,
        .from_is_point = sel_is_empty(primary),
        .count = count,
        .from = spec_origin(primary, dir),
    };
    RegexError error = { 0 };
    const ExecStatus status = search_begin(workspace, &spec, &error);
    if (status == STATUS_ERR_INVALID) {
        search_report_invalid(workspace, error);
        return STATUS_OK;
    }
    if (status != STATUS_OK) {
        return status;
    }
    return job_first_slice(workspace);
}

/**
 * reports whether an ASCII byte has special meaning in regular expressions and
 * must be backslash-escaped to match literally.
 *
 * @param byte ASCII byte to classify.
 * @return true if the byte is a regex metacharacter.
 */
[[nodiscard]] static bool is_regex_meta(u8 byte) {
    constexpr u8 META[] = {
        '\\', '.', '+', '*', '?', '(', ')', '[', ']', '{', '}', '|', '^', '$',
    };
    for (u64 index = 0; index < sizeof(META); index += 1U) {
        if (META[index] == byte) {
            return true;
        }
    }
    return false;
}

/**
 * escapes literal text into a valid regular expression pattern, encoding raw
 * invalid bytes as hex escapes and escaping regex metacharacters. caller must
 * ensure the output buffer holds at least five bytes per input byte.
 *
 * @param text raw literal bytes to escape.
 * @param output destination buffer for escaped pattern bytes, must not be null when text is
 * non-empty.
 * @return byte length written to the output buffer.
 */
[[nodiscard]] static u64 escape_pattern(ByteSlice text, u8* output) {
    assert(text.len == 0 || output != nullptr);

    constexpr u8 HEX[] = "0123456789ABCDEF";
    u64 length = 0;
    u64 offset = 0;
    while (offset < text.len) {
        TextToken token = { 0 };
        const bool decoded = utf8_decode_next(text, offset, &token);
        assert(decoded);
        static_cast(void, decoded);
        if (token.is_raw_byte) {
            output[length] = '\\';
            output[length + 1U] = 'x';
            output[length + 2U] = HEX[token.raw_byte >> 4U];
            output[length + 3U] = HEX[token.raw_byte & 0x0FU];
            length += 4U;
        } else {
            const bool escape_meta = token.byte_len == 1U && is_regex_meta(text.ptr[offset]);
            if (escape_meta) {
                output[length] = '\\';
                length += 1U;
            }
            core_memcpy(output + length, text.ptr + offset, token.byte_len);
            length += token.byte_len;
        }
        offset += token.byte_len;
    }
    return length;
}

/**
 * escapes the primary selection's bytes into a literal regular expression and
 * commits it as the last forward search pattern.
 *
 * @param edit active edit context, must not be null.
 * @param frame scratch arena used for escaping, must not be null.
 * @return success on completion, or an allocation or buffer read error.
 */
[[nodiscard]] ExecStatus search_selection(EditCtx* edit, Arena* frame) {
    assert(edit != nullptr);
    assert(frame != nullptr);

    Workspace* workspace = edit->ws;
    const Selection primary = sel_set_primary(edit->view->sel);
    const u64 length = sel_len(primary);
    if (length == 0) {
        ws_set_error(workspace, "no selection to search for");
        return STATUS_OK;
    }
    if (length > SEARCH_SELECTION_MAX) {
        ws_set_error(workspace, "selection too long to search for");
        return STATUS_OK;
    }

    void* raw = nullptr;
    ExecStatus status = arena_alloc(frame, length * SEARCH_ESCAPE_FACTOR, 1, &raw);
    if (status != STATUS_OK) {
        return status;
    }
    u8* source = raw;
    u8* escaped = source + length;
    status = buffer_read(edit->buf, sel_start(primary), length, source);
    if (status != STATUS_OK) {
        return status;
    }

    const u64 escaped_length = escape_pattern(slice_from_parts(source, length), escaped);
    const ByteSlice pattern = slice_from_parts(escaped, escaped_length);
    status = search_commit_pattern(workspace, pattern, REGEX_DIR_FORWARD);
    if (status != STATUS_OK) {
        return status;
    }

    MsgBuf message = { .len = 0 };
    msgbuf_append(&message, slice_from_cstr("/"));
    msgbuf_append(&message, pattern);
    msgbuf_publish(workspace, &message);
    return STATUS_OK;
}
