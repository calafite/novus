#include "editor/structural.h"

#include "buffer/buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/job.h"
#include "editor/msgbuf.h"
#include "editor/search.h"
#include "editor/workspace.h"
#include "regex/regex.h"
#include "selection/edit.h"
#include "selection/selection.h"
#include "term/layout.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t STRUCT_PROGRESS_CAP = 99;

typedef struct {
    ByteSlice pattern;
    ByteSlice tmpl;
    const SelectionSet* src;
    ViewId view;
    StructOp op;
    StructPurpose purpose;
    bool global;
} StructSpec;

static const Buffer* job_buffer(const Workspace* ws) {
    return &ws_buffer_const(ws, ws->job.buffer)->buf;
}

static uint64_t selection_hits(const StructJob* sj) {
    return sj->hits.len / (uint64_t)sizeof(Selection);
}

static uint64_t edit_hits(const StructJob* sj) {
    return sj->hits.len / (uint64_t)sizeof(SubstEdit);
}

static uint64_t total_len(const SelectionSet* set) {
    uint64_t total = 0;
    uint64_t count = sel_set_count(set);
    const Selection* items = sel_set_items(set);
    for (uint64_t i = 0; i < count; i += 1U) {
        total += sel_len(items[i]);
    }
    return total;
}

static void reset_scan(StructJob* sj) {
    if (sj->iter_live) {
        regex_iter_destroy(&sj->iter);
        sj->iter_live = false;
    }
    sj->hits.len = 0;
    sj->text.len = 0;
    sj->slices.len = 0;
    sj->cur = 0;
    sj->piece_from = 0;
    sj->done_bytes = 0;
    sj->total_bytes = total_len(&sj->src);
    sj->primary_hit = 0;
    sj->match_total = 0;
}

static ExecStatus push_selection(StructJob* sj, Selection sel) {
    return heap_buf_append(&sj->hits, &sel, (uint64_t)sizeof(sel));
}

static ExecStatus begin_source(StructJob* sj, const SelectionSet* src, bool* scan) {
    Selection sel = sel_set_items(src)[sj->cur];
    *scan = true;
    if (sj->cur == src->primary) {
        sj->primary_hit = selection_hits(sj);
    }
    sj->piece_from = sel_start(sel);
    if (sj->op == STRUCT_SPLIT && sel_is_empty(sel)) {
        *scan = false;
        return push_selection(sj, sel);
    }
    ExecStatus st = regex_iter_init(&sj->iter, &sj->re, sel_start(sel), sel_end(sel));
    if (st == STATUS_OK) {
        sj->iter_live = true;
    }
    return st;
}

static ExecStatus end_source(StructJob* sj, bool found) {
    Selection sel = sel_set_items(&sj->src)[sj->cur];
    if (sj->iter_live) {
        regex_iter_destroy(&sj->iter);
        sj->iter_live = false;
    }
    ExecStatus st = STATUS_OK;
    switch (sj->op) {
    case STRUCT_SPLIT:
        if (sj->piece_from < sel_end(sel)) {
            st = push_selection(sj, sel_from_range(sj->piece_from, sel_end(sel), true));
        }
        break;
    case STRUCT_KEEP:
        if (found) {
            st = push_selection(sj, sel);
        }
        break;
    case STRUCT_REMOVE:
        if (!found) {
            st = push_selection(sj, sel);
        }
        break;
    case STRUCT_SELECT:
    case STRUCT_SUBSTITUTE:
        break;
    }
    sj->done_bytes += sel_len(sel);
    sj->cur += 1U;
    return st;
}

static ExecStatus record_substitution(
    StructJob* sj,
    const RegexMatch* match,
    RegexText text
) {
    RegexSpan span = match->group[0];
    uint64_t count = edit_hits(sj);
    if (span.start == span.end && count > 0) {
        const SubstEdit* last = &((const SubstEdit*)sj->hits.data)[count - 1U];
        if (last->start == last->end && last->end == span.start) {
            return STATUS_OK;
        }
    }
    SubstEdit edit = {
        .start = span.start,
        .end = span.end,
        .text_off = sj->text.len,
        .text_len = 0,
    };
    ExecStatus st = regex_expand(
        &sj->text, slice_from_parts(sj->tmpl.data, sj->tmpl.len), match, text
    );
    if (st != STATUS_OK) {
        return st;
    }
    edit.text_len = sj->text.len - edit.text_off;
    return heap_buf_append(&sj->hits, &edit, (uint64_t)sizeof(edit));
}

static ExecStatus on_match(StructJob* sj, const RegexMatch* match, RegexText text, bool* done) {
    RegexSpan span = match->group[0];
    bool empty = span.start == span.end;
    *done = false;
    switch (sj->op) {
    case STRUCT_SELECT:
        if (empty) {
            return STATUS_OK;
        }
        sj->match_total += 1U;
        return push_selection(sj, sel_from_range(span.start, span.end, true));
    case STRUCT_SPLIT: {
        if (empty) {
            return STATUS_OK;
        }
        sj->match_total += 1U;
        ExecStatus st = push_selection(sj, sel_from_range(sj->piece_from, span.start, true));
        sj->piece_from = span.end;
        return st;
    }
    case STRUCT_KEEP:
    case STRUCT_REMOVE:
        sj->match_total += 1U;
        *done = true;
        return STATUS_OK;
    case STRUCT_SUBSTITUTE:
        sj->match_total += 1U;
        *done = !sj->global;
        return record_substitution(sj, match, text);
    }
    return STATUS_OK;
}

static ExecStatus install_hits(View* view, const StructJob* sj) {
    uint64_t count = selection_hits(sj);
    SelectionSet fresh = { 0 };
    sel_set_init(&fresh);
    ExecStatus st = heap_buf_append(&fresh.items, sj->hits.data, sj->hits.len);
    if (st == STATUS_OK) {
        sel_set_set_primary(&fresh, min_u64(sj->primary_hit, count - 1U));
        st = sel_set_normalize(&fresh);
    }
    if (st == STATUS_OK) {
        SelectionSet old = view->sel;
        view->sel = fresh;
        fresh = old;
        st = goal_cols_reset(&view->goals, sel_set_count(&view->sel));
    }
    sel_set_destroy(&fresh);
    return st;
}

static const char* empty_result_message(StructOp op) {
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

static ExecStatus build_edit_set(const StructJob* sj, SelectionSet* edits) {
    uint64_t count = edit_hits(sj);
    const SubstEdit* items = (const SubstEdit*)sj->hits.data;
    for (uint64_t i = 0; i < count; i += 1U) {
        ExecStatus st = sel_set_push(edits, sel_from_range(items[i].start, items[i].end, true));
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus build_slices(StructJob* sj) {
    uint64_t count = edit_hits(sj);
    ExecStatus st = heap_buf_resize(&sj->slices, count * (uint64_t)sizeof(ByteSlice));
    if (st != STATUS_OK) {
        return st;
    }
    ByteSlice* slices = (ByteSlice*)sj->slices.data;
    const SubstEdit* items = (const SubstEdit*)sj->hits.data;
    for (uint64_t i = 0; i < count; i += 1U) {
        slices[i] = items[i].text_len == 0
            ? slice_empty()
            : slice_from_parts(sj->text.data + items[i].text_off, items[i].text_len);
    }
    return STATUS_OK;
}

static void publish_count(Workspace* ws, uint64_t count) {
    MsgBuf msg = { .len = 0 };
    msgbuf_append_u64(&msg, count);
    msgbuf_append(&msg, slice_from_cstr(count == 1U ? " substitution" : " substitutions"));
    msgbuf_publish(ws, &msg);
}

static ExecStatus apply_substitution(Workspace* ws) {
    StructJob* sj = &ws->job.structural;
    ViewId view_id = ws->job.view;
    BufferSlot* slot = ws_buffer(ws, ws->job.buffer);
    View* view = ws_view(ws, view_id);
    ExecStatus st = STATUS_OK;
    SelectionSet edits = { 0 };
    sel_set_init(&edits);
    uint64_t count = edit_hits(sj);
    EditCtx ed = {
        .ws = ws,
        .view_id = view_id,
        .view = view,
        .slot = slot,
        .buf = &slot->buf,
    };
    ws->job.kind = JOB_NONE;
    if (count == 0) {
        ws_set_message(ws, empty_result_message(STRUCT_SUBSTITUTE));
        goto cleanup;
    }
    if (slot->group_open) {
        ws_set_message(ws, "substitute cancelled: buffer is being edited");
        goto cleanup;
    }
    st = build_edit_set(sj, &edits);
    if (st == STATUS_OK) {
        st = build_slices(sj);
    }
    if (st != STATUS_OK) {
        goto cleanup;
    }
    st = ed_group_begin(&ed);
    if (st == STATUS_OK) {
        st = ed_sweep_other(
            &ed,
            &edits,
            (SelEditSpec){ SEL_EDIT_REPLACE, SEL_LAND_COVER },
            (const ByteSlice*)sj->slices.data,
            count
        );
    }
    if (st == STATUS_OK) {
        st = ed_changes_finish(&ed, true, ASSOC_AFTER);
    }
    if (st == STATUS_OK) {
        st = ed_group_commit(&ed);
    }
    if (st == STATUS_OK) {
        publish_count(ws, count);
    }

cleanup:
    sel_set_destroy(&edits);
    structural_job_release(sj);
    return st;
}

static ExecStatus finish_selection_op(Workspace* ws) {
    StructJob* sj = &ws->job.structural;
    View* view = ws_view(ws, ws->job.view);
    assert(buffer_id_eq(view->buffer, ws->job.buffer));
    bool preview = sj->purpose == STRUCT_PREVIEW;
    uint64_t count = selection_hits(sj);
    bool matched = sj->op == STRUCT_KEEP || sj->op == STRUCT_REMOVE || sj->match_total > 0;
    ExecStatus st = STATUS_OK;
    if (count == 0 || !matched) {
        if (preview) {
            st = search_restore_origin(ws, view);
        } else {
            ws_set_message(ws, empty_result_message(sj->op));
        }
    } else {
        st = install_hits(view, sj);
    }
    job_cancel(ws);
    return st;
}

static ExecStatus finish_job(Workspace* ws) {
    if (ws->job.structural.op == STRUCT_SUBSTITUTE) {
        return apply_substitution(ws);
    }
    return finish_selection_op(ws);
}

[[nodiscard]] ExecStatus structural_job_run(Workspace* ws, RegexBudget budget) {
    assert(ws != nullptr);
    assert(ws->job.kind == JOB_STRUCTURAL);
    StructJob* sj = &ws->job.structural;
    for (;;) {
        if (sj->cur >= sel_set_count(&sj->src)) {
            return finish_job(ws);
        }
        if (!sj->iter_live) {
            bool scan = true;
            ExecStatus st = begin_source(sj, &sj->src, &scan);
            if (st != STATUS_OK) {
                return st;
            }
            if (!scan) {
                st = end_source(sj, false);
                if (st != STATUS_OK) {
                    return st;
                }
                continue;
            }
        }
        const Buffer* buf = job_buffer(ws);
        RegexText text = { .tree = &buf->pieces, .root = buf->active_root };
        RegexMatch match = { 0 };
        RegexStep step = regex_iter_next(&sj->iter, text, budget, &match);
        ExecStatus st = STATUS_OK;
        switch (step) {
        case REGEX_STEP_MORE:
            return STATUS_OK;
        case REGEX_STEP_NOT_FOUND:
            st = end_source(sj, false);
            break;
        case REGEX_STEP_FOUND: {
            bool done = false;
            st = on_match(sj, &match, text, &done);
            if (st == STATUS_OK && done) {
                st = end_source(sj, true);
            }
            break;
        }
        }
        if (st != STATUS_OK) {
            return st;
        }
        if (budget.deadline_ns != 0 && fs_monotonic_ns() >= budget.deadline_ns) {
            return STATUS_OK;
        }
    }
}

void structural_job_release(StructJob* job) {
    assert(job != nullptr);
    if (job->iter_live) {
        regex_iter_destroy(&job->iter);
        job->iter_live = false;
    }
    regex_destroy(&job->re);
    job->hits.len = 0;
    job->text.len = 0;
    job->slices.len = 0;
}

[[nodiscard]] ExecStatus structural_job_remap(Workspace* ws, const PosMap* map) {
    assert(ws != nullptr);
    assert(ws->job.kind == JOB_STRUCTURAL);
    StructJob* sj = &ws->job.structural;
    const Buffer* buf = job_buffer(ws);
    ExecStatus st = pos_map_selections(map, &sj->src);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t total = buffer_total_bytes(buf);
    st = sel_set_clamp(&sj->src, total);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t count = sel_set_count(&sj->src);
    Selection* items = sel_set_items_mut(&sj->src);
    for (uint64_t i = 0; i < count; i += 1U) {
        items[i].anchor = search_snap_cp(buf, items[i].anchor);
        items[i].head = search_snap_cp(buf, items[i].head);
    }
    st = sel_set_normalize(&sj->src);
    if (st != STATUS_OK) {
        return st;
    }
    reset_scan(sj);
    return STATUS_OK;
}

uint32_t structural_job_progress_percent(const Workspace* ws) {
    assert(ws != nullptr);
    const StructJob* sj = &ws->job.structural;
    if (sj->total_bytes == 0) {
        return 0;
    }
    uint64_t done = sj->done_bytes;
    if (sj->iter_live && sj->cur < sel_set_count(&sj->src)) {
        Selection sel = sel_set_items(&sj->src)[sj->cur];
        uint64_t pos = min_u64(max_u64(sj->iter.search.pos, sel_start(sel)), sel_end(sel));
        done += pos - sel_start(sel);
    }
    return u32_from_u64(min_u64(done * 100U / sj->total_bytes, STRUCT_PROGRESS_CAP));
}

static ExecStatus structural_begin(Workspace* ws, const StructSpec* spec, RegexError* err) {
    job_cancel(ws);
    StructJob* sj = &ws->job.structural;
    ExecStatus st = regex_compile(&sj->re, spec->pattern, err);
    if (st != STATUS_OK) {
        return st;
    }
    st = sel_set_clone(spec->src, &sj->src);
    if (st == STATUS_OK) {
        st = heap_buf_resize(&sj->tmpl, spec->tmpl.len);
    }
    if (st != STATUS_OK) {
        regex_destroy(&sj->re);
        return st;
    }
    if (spec->tmpl.len > 0) {
        core_memcpy(sj->tmpl.data, spec->tmpl.ptr, spec->tmpl.len);
    }
    reset_scan(sj);
    sj->op = spec->op;
    sj->purpose = spec->purpose;
    sj->global = spec->global;
    ws->job.view = spec->view;
    ws->job.buffer = ws_view_const(ws, spec->view)->buffer;
    ws->job.kind = JOB_STRUCTURAL;
    return STATUS_OK;
}

static StructOp op_for_prompt(PromptKind kind) {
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

static RegexDir last_dir(const Workspace* ws) {
    return ws->last_search.has_pattern ? ws->last_search.dir : REGEX_DIR_FORWARD;
}

[[nodiscard]] ExecStatus structural_prompt_open(Workspace* ws, PromptKind kind) {
    assert(ws != nullptr);
    job_cancel(ws);
    View* view = ws_focused_view(ws);
    ExecStatus st = sel_set_clone(&view->sel, &ws->prompt.orig_sel);
    if (st != STATUS_OK) {
        return st;
    }
    ws->prompt.orig_anchor = view->anchor;
    ws->prompt.count = 1;
    return ex_prompt_open(ws, kind);
}

[[nodiscard]] ExecStatus structural_prompt_changed(Workspace* ws) {
    assert(ws != nullptr);
    job_cancel(ws);
    View* view = ws_focused_view(ws);
    if (ws->prompt.text.len == 0) {
        return search_restore_origin(ws, view);
    }
    StructSpec spec = {
        .pattern = slice_from_parts(ws->prompt.text.data, ws->prompt.text.len),
        .tmpl = slice_empty(),
        .src = &ws->prompt.orig_sel,
        .view = ws->focus,
        .op = op_for_prompt(ws->prompt.kind),
        .purpose = STRUCT_PREVIEW,
        .global = true,
    };
    RegexError err = { 0 };
    ExecStatus st = structural_begin(ws, &spec, &err);
    if (st == STATUS_ERR_INVALID) {
        return search_restore_origin(ws, view);
    }
    if (st != STATUS_OK) {
        return st;
    }
    return job_run_first_slice(ws);
}

[[nodiscard]] ExecStatus structural_prompt_confirm(Workspace* ws) {
    assert(ws != nullptr);
    job_cancel(ws);
    View* view = ws_focused_view(ws);
    bool typed = ws->prompt.text.len > 0;
    PromptKind kind = ws->prompt.kind;
    ExecStatus st = search_restore_origin(ws, view);
    if (st != STATUS_OK) {
        ex_prompt_close(ws);
        return st;
    }
    if (!typed && !ws->last_search.has_pattern) {
        ex_prompt_close(ws);
        ws_set_message(ws, "no previous search pattern");
        return STATUS_OK;
    }
    ByteSlice pattern = typed
        ? slice_from_parts(ws->prompt.text.data, ws->prompt.text.len)
        : slice_from_parts(ws->last_search.pattern.data, ws->last_search.pattern.len);
    StructSpec spec = {
        .pattern = pattern,
        .tmpl = slice_empty(),
        .src = &view->sel,
        .view = ws->focus,
        .op = op_for_prompt(kind),
        .purpose = STRUCT_CONFIRM,
        .global = true,
    };
    RegexError err = { 0 };
    st = structural_begin(ws, &spec, &err);
    if (st == STATUS_ERR_INVALID) {
        ex_prompt_close(ws);
        search_report_invalid_pattern(ws, err);
        return STATUS_OK;
    }
    if (st != STATUS_OK) {
        ex_prompt_close(ws);
        return st;
    }
    st = typed ? search_commit_last_pattern(ws, pattern, last_dir(ws)) : STATUS_OK;
    ex_prompt_close(ws);
    if (st != STATUS_OK) {
        return st;
    }
    return job_run_first_slice(ws);
}

[[nodiscard]] ExecStatus structural_substitute(
    Workspace* ws,
    ByteSlice pattern,
    ByteSlice replacement,
    bool global
) {
    assert(ws != nullptr);
    bool typed = pattern.len > 0;
    if (!typed) {
        if (!ws->last_search.has_pattern) {
            ws_set_message(ws, "no previous search pattern");
            return STATUS_ERR_INVALID;
        }
        pattern = slice_from_parts(ws->last_search.pattern.data, ws->last_search.pattern.len);
    }
    View* view = ws_focused_view(ws);
    StructSpec spec = {
        .pattern = pattern,
        .tmpl = replacement,
        .src = &view->sel,
        .view = ws->focus,
        .op = STRUCT_SUBSTITUTE,
        .purpose = STRUCT_CONFIRM,
        .global = global,
    };
    RegexError err = { 0 };
    ExecStatus st = structural_begin(ws, &spec, &err);
    if (st == STATUS_ERR_INVALID) {
        search_report_invalid_pattern(ws, err);
        return STATUS_ERR_INVALID;
    }
    if (st != STATUS_OK) {
        return st;
    }
    if (typed) {
        st = search_commit_last_pattern(ws, pattern, last_dir(ws));
        if (st != STATUS_OK) {
            return st;
        }
    }
    return job_run_first_slice(ws);
}
