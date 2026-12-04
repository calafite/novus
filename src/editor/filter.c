#include "editor/filter.h"

#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/pages.h"
#include "core/proc.h"
#include "core/slice.h"
#include "config/config.h"
#include "core/types.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/job.h"
#include "editor/msgbuf.h"
#include "editor/search.h"
#include "editor/workspace.h"
#include "selection/edit.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t FILTER_DRAIN_BYTES = 1ULL << 20;
constexpr uint32_t FILTER_TAG_STREAM_BITS = 2;
constexpr uint32_t FILTER_TAG_STREAM_MASK = (1U << FILTER_TAG_STREAM_BITS) - 1U;
constexpr uint32_t FILTER_ERR_READ_BYTES = 1024;

static FilterTarget* target_at(const FilterBatch* batch, uint64_t index) {
    assert(index < batch->targets.len / (uint64_t)sizeof(FilterTarget));
    return &((FilterTarget*)batch->targets.data)[index];
}

static uint64_t target_count(const FilterBatch* batch) {
    return batch->targets.len / (uint64_t)sizeof(FilterTarget);
}

static bool has_live_child(const FilterTarget* target) {
    return target->proc.pid > 0 && !target->proc.reaped;
}

static bool outputs_closed(const FilterTarget* target) {
    return target->proc.fds[PROC_STDOUT] < 0 && target->proc.fds[PROC_STDERR] < 0;
}

static void target_init(FilterTarget* target, uint64_t start, uint64_t end) {
    *target = (FilterTarget){
        .start = start,
        .end = end,
        .proc = { .pid = -1, .fds = { -1, -1, -1 } },
        .state = FILTER_TARGET_QUEUED,
    };
    page_list_init(&target->out);
    heap_buf_init(&target->err);
}

static void target_release(FilterTarget* target) {
    proc_kill_and_reap(&target->proc);
    page_list_destroy(&target->out);
    heap_buf_destroy(&target->err);
}

static void reset_batch(Workspace* ws) {
    FilterBatch* batch = &ws->filter;
    bool was_format = batch->kind == FILTER_FORMAT;
    uint32_t format_buffer = batch->buffer.raw;
    bool format_ok = batch->format_ok;
    uint64_t count = target_count(batch);
    for (uint64_t i = 0; i < count; i += 1U) {
        target_release(target_at(batch, i));
    }
    batch->targets.len = 0;
    batch->input.len = 0;
    batch->command.len = 0;
    batch->phase = FILTER_IDLE;
    batch->buffer = BUFFER_NULL;
    batch->view = VIEW_NULL;
    batch->next = 0;
    batch->live = 0;
    batch->finished = 0;
    batch->dropped = 0;
    batch->out_bytes = 0;
    batch->primary = 0;
    batch->stale = false;
    batch->format_ok = false;
    batch->kind = FILTER_PIPE;
    if (was_format) {
        config_format_done(ws, format_buffer, format_ok);
    }
}

void filter_cancel(Workspace* ws) {
    assert(ws != nullptr);
    FilterBatch* batch = &ws->filter;
    uint64_t count = target_count(batch);
    for (uint64_t i = 0; i < count; i += 1U) {
        proc_signal_term(&target_at(batch, i)->proc);
    }
    reset_batch(ws);
}

void filter_cancel_buffer(Workspace* ws, BufferId buffer) {
    assert(ws != nullptr);
    if (ws->filter.phase != FILTER_IDLE && buffer_id_eq(ws->filter.buffer, buffer)) {
        filter_cancel(ws);
    }
}

void filter_view_gone(Workspace* ws, ViewId view) {
    assert(ws != nullptr);
    if (ws->filter.phase != FILTER_IDLE && view_id_eq(ws->filter.view, view)) {
        ws->filter.view = VIEW_NULL;
    }
}

void filter_destroy(Workspace* ws) {
    assert(ws != nullptr);
    filter_cancel(ws);
    heap_buf_destroy(&ws->filter.targets);
    heap_buf_destroy(&ws->filter.input);
    heap_buf_destroy(&ws->filter.command);
}

bool editor_has_filter(const Workspace* ws) {
    assert(ws != nullptr);
    return ws->filter.phase != FILTER_IDLE;
}

void filter_progress(const Workspace* ws, uint64_t* out_done, uint64_t* out_total) {
    assert(ws != nullptr);
    *out_done = ws->filter.finished + ws->filter.dropped;
    *out_total = target_count(&ws->filter);
}

static void first_line_into(MsgBuf* msg, const HeapBuf* err) {
    uint64_t pos = 0;
    while (pos < err->len && (err->data[pos] == '\n' || err->data[pos] == '\r'
                              || err->data[pos] == ' ' || err->data[pos] == '\t')) {
        pos += 1U;
    }
    uint8_t line[EDITOR_MESSAGE_CAP];
    uint64_t len = 0;
    while (pos < err->len && err->data[pos] != '\n' && len < sizeof(line)) {
        uint8_t byte = err->data[pos];
        line[len] = byte < 0x20U || byte == 0x7FU ? (uint8_t)' ' : byte;
        len += 1U;
        pos += 1U;
    }
    while (len > 0 && line[len - 1U] == ' ') {
        len -= 1U;
    }
    if (len > 0) {
        msgbuf_append(msg, slice_from_cstr(": "));
        msgbuf_append(msg, slice_from_parts(line, len));
    }
}

static void fail_with_exit(Workspace* ws, const FilterTarget* target) {
    MsgBuf msg = { .len = 0 };
    ProcExit exit = target->proc.exit;
    switch (exit.kind) {
    case PROC_EXIT_NORMAL:
        msgbuf_append(&msg, slice_from_cstr("filter failed (exit "));
        msgbuf_append_u64(&msg, exit.value);
        msgbuf_append(&msg, slice_from_cstr(")"));
        break;
    case PROC_EXIT_SIGNALED:
        msgbuf_append(&msg, slice_from_cstr("filter killed by signal "));
        msgbuf_append_u64(&msg, exit.value);
        break;
    case PROC_EXIT_LOST:
        msgbuf_append(&msg, slice_from_cstr("filter status lost"));
        break;
    }
    first_line_into(&msg, &target->err);
    filter_cancel(ws);
    msgbuf_publish(ws, &msg);
}

static void fail_with_text(Workspace* ws, const char* text) {
    filter_cancel(ws);
    ws_set_message(ws, text);
}

static ExecStatus feed_stdin(FilterBatch* batch, FilterTarget* target) {
    while (target->proc.fds[PROC_STDIN] >= 0) {
        uint64_t left = target->input_len - target->input_sent;
        if (left == 0) {
            proc_close_stream(&target->proc, PROC_STDIN);
            return STATUS_OK;
        }
        const uint8_t* from = batch->input.data + target->input_off + target->input_sent;
        ProcIo io = proc_write(&target->proc, slice_from_parts(from, left));
        switch (io.status) {
        case PROC_IO_OK:
            target->input_sent += io.count;
            break;
        case PROC_IO_AGAIN:
            return STATUS_OK;
        case PROC_IO_CLOSED:
        case PROC_IO_ERROR:
            proc_close_stream(&target->proc, PROC_STDIN);
            return STATUS_OK;
        }
    }
    return STATUS_OK;
}

typedef enum : uint8_t {
    DRAIN_OK = 0,
    DRAIN_TOO_LARGE,
} DrainResult;

static ExecStatus drain_stdout(
    FilterBatch* batch,
    FilterTarget* target,
    DrainResult* result
) {
    uint64_t budget = FILTER_DRAIN_BYTES;
    *result = DRAIN_OK;
    while (budget > 0) {
        MutByteSlice room = { 0 };
        ExecStatus st = page_list_tail(&target->out, &room);
        if (st != STATUS_OK) {
            return st;
        }
        ProcIo io = proc_read(&target->proc, PROC_STDOUT, room.ptr, room.len);
        switch (io.status) {
        case PROC_IO_OK:
            page_list_commit(&target->out, io.count);
            batch->out_bytes += io.count;
            budget -= min_u64(budget, io.count);
            if (batch->out_bytes > FILTER_OUTPUT_CAP) {
                *result = DRAIN_TOO_LARGE;
                return STATUS_OK;
            }
            break;
        case PROC_IO_AGAIN:
            return STATUS_OK;
        case PROC_IO_CLOSED:
        case PROC_IO_ERROR:
            proc_close_stream(&target->proc, PROC_STDOUT);
            return STATUS_OK;
        }
    }
    return STATUS_OK;
}

static ExecStatus drain_stderr(FilterTarget* target) {
    uint8_t chunk[FILTER_ERR_READ_BYTES];
    for (;;) {
        ProcIo io = proc_read(&target->proc, PROC_STDERR, chunk, sizeof(chunk));
        switch (io.status) {
        case PROC_IO_OK: {
            uint64_t room = FILTER_STDERR_CAP - min_u64(target->err.len, FILTER_STDERR_CAP);
            ExecStatus st = heap_buf_append(&target->err, chunk, min_u64(io.count, room));
            if (st != STATUS_OK) {
                return st;
            }
            break;
        }
        case PROC_IO_AGAIN:
            return STATUS_OK;
        case PROC_IO_CLOSED:
        case PROC_IO_ERROR:
            proc_close_stream(&target->proc, PROC_STDERR);
            return STATUS_OK;
        }
    }
}

static uint32_t job_cap(const Workspace* ws) {
    return max_u32(min_u32(ws->options.filter_jobs, FILTER_JOBS_MAX), 1U);
}

static ExecStatus start_queued(Workspace* ws) {
    FilterBatch* batch = &ws->filter;
    uint64_t count = target_count(batch);
    while (batch->phase == FILTER_RUNNING && batch->next < count
           && batch->live < job_cap(ws)) {
        FilterTarget* target = target_at(batch, batch->next);
        if (target->state == FILTER_TARGET_DROPPED) {
            batch->next += 1U;
            continue;
        }
        ExecStatus st = proc_spawn(
            &target->proc, slice_from_parts(batch->command.data, batch->command.len)
        );
        if (st == STATUS_ERR_BUSY && batch->live > 0) {
            return STATUS_OK;
        }
        if (st == STATUS_ERR_OOM) {
            filter_cancel(ws);
            return st;
        }
        if (st != STATUS_OK) {
            fail_with_text(ws, st == STATUS_ERR_BUSY ? "filter: too many open files"
                                                     : "cannot start filter");
            return STATUS_OK;
        }
        target->state = FILTER_TARGET_RUNNING;
        batch->live += 1U;
        batch->next += 1U;
        st = feed_stdin(batch, target);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus reap_finished(Workspace* ws, bool* changed) {
    FilterBatch* batch = &ws->filter;
    uint64_t count = target_count(batch);
    for (uint64_t i = 0; i < count && batch->phase == FILTER_RUNNING; i += 1U) {
        FilterTarget* target = target_at(batch, i);
        if (!has_live_child(target) || !outputs_closed(target)) {
            continue;
        }
        if (!proc_poll_exit(&target->proc)) {
            continue;
        }
        proc_close_all(&target->proc);
        batch->live -= 1U;
        *changed = true;
        if (target->state == FILTER_TARGET_DROPPED) {
            continue;
        }
        bool ok = target->proc.exit.kind == PROC_EXIT_NORMAL && target->proc.exit.value == 0;
        if (!ok) {
            fail_with_exit(ws, target);
            return STATUS_OK;
        }
        target->state = FILTER_TARGET_DONE;
        batch->finished += 1U;
    }
    return STATUS_OK;
}

static bool all_settled(const FilterBatch* batch) {
    if (batch->live > 0) {
        return false;
    }
    uint64_t count = target_count(batch);
    for (uint64_t i = 0; i < count; i += 1U) {
        FilterTargetState state = target_at(batch, i)->state;
        if (state == FILTER_TARGET_QUEUED || state == FILTER_TARGET_RUNNING) {
            return false;
        }
    }
    return true;
}

static ExecStatus byte_range_snapshot(
    const Buffer* buf,
    const SelectionSet* set,
    HeapBuf* input,
    FilterBatch* batch
) {
    uint64_t count = sel_set_count(set);
    const Selection* items = sel_set_items(set);
    for (uint64_t i = 0; i < count; i += 1U) {
        FilterTarget* target = target_at(batch, i);
        uint64_t len = sel_len(items[i]);
        target->input_off = input->len;
        target->input_len = len;
        if (len == 0) {
            continue;
        }
        uint64_t at = input->len;
        ExecStatus st = heap_buf_resize(input, at + len);
        if (st == STATUS_OK) {
            st = buffer_read(buf, sel_start(items[i]), len, input->data + at);
        }
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static SelEditKind edit_kind_for(FilterKind kind) {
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

typedef struct {
    SelectionSet edits;
    HeapBuf text;
    HeapBuf spans;
    HeapBuf slices;
    uint64_t kept;
    uint64_t primary;
} ApplyPlan;

static void plan_init(ApplyPlan* plan) {
    *plan = (ApplyPlan){ 0 };
    sel_set_init(&plan->edits);
    heap_buf_init(&plan->text);
    heap_buf_init(&plan->spans);
    heap_buf_init(&plan->slices);
}

static void plan_destroy(ApplyPlan* plan) {
    sel_set_destroy(&plan->edits);
    heap_buf_destroy(&plan->text);
    heap_buf_destroy(&plan->spans);
    heap_buf_destroy(&plan->slices);
}

static bool overlaps_previous(const FilterTarget* target, const FilterTarget* prev) {
    if (prev == nullptr) {
        return false;
    }
    if (target->start < prev->end) {
        return true;
    }
    return target->start == target->end && prev->start == prev->end
        && target->start == prev->start;
}

static ExecStatus plan_build(FilterBatch* batch, ApplyPlan* plan, uint64_t* out_dropped) {
    uint64_t count = target_count(batch);
    const FilterTarget* prev = nullptr;
    bool primary_set = false;
    for (uint64_t i = 0; i < count; i += 1U) {
        FilterTarget* target = target_at(batch, i);
        if (target->state == FILTER_TARGET_DROPPED) {
            continue;
        }
        if (overlaps_previous(target, prev)) {
            *out_dropped += 1U;
            continue;
        }
        prev = target;
        ByteSpan span = { .off = plan->text.len, .len = target->out.len };
        ExecStatus st = page_list_flatten(&target->out, &plan->text);
        if (st == STATUS_OK) {
            st = heap_buf_append(&plan->spans, &span, (uint64_t)sizeof(span));
        }
        if (st == STATUS_OK) {
            st = sel_set_push(&plan->edits, sel_from_range(target->start, target->end, true));
        }
        if (st != STATUS_OK) {
            return st;
        }
        page_list_clear(&target->out);
        if (!primary_set && i >= batch->primary) {
            plan->primary = plan->kept;
            primary_set = true;
        }
        plan->kept += 1U;
    }
    if (!primary_set && plan->kept > 0) {
        plan->primary = plan->kept - 1U;
    }
    ExecStatus st = heap_buf_resize(&plan->slices, plan->kept * (uint64_t)sizeof(ByteSlice));
    ByteSlice* slices = (ByteSlice*)plan->slices.data;
    const ByteSpan* spans = (const ByteSpan*)plan->spans.data;
    for (uint64_t i = 0; st == STATUS_OK && i < plan->kept; i += 1U) {
        slices[i] = spans[i].len == 0
            ? slice_empty()
            : slice_from_parts(plan->text.data + spans[i].off, spans[i].len);
    }
    return st;
}

static ViewId pick_view(const Workspace* ws, BufferId buffer, ViewId preferred) {
    if (!view_id_is_null(preferred) && buffer_id_eq(ws_view_const(ws, preferred)->buffer, buffer)) {
        return preferred;
    }
    for (ViewId id = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_view_next_id(ws, id)) {
        if (buffer_id_eq(ws_view_const(ws, id)->buffer, buffer)) {
            return id;
        }
    }
    return VIEW_NULL;
}

static void publish_result(Workspace* ws, FilterKind kind, uint64_t applied, uint64_t dropped) {
    MsgBuf msg = { .len = 0 };
    switch (kind) {
    case FILTER_PIPE:
        msgbuf_append(&msg, slice_from_cstr("filtered "));
        break;
    case FILTER_INSERT_OUTPUT:
        msgbuf_append(&msg, slice_from_cstr("inserted output at "));
        break;
    case FILTER_APPEND_OUTPUT:
        msgbuf_append(&msg, slice_from_cstr("appended output at "));
        break;
    case FILTER_FORMAT:
        msgbuf_append(&msg, slice_from_cstr("formatted "));
        break;
    }
    msgbuf_append_u64(&msg, applied);
    msgbuf_append(&msg, slice_from_cstr(applied == 1U ? " selection" : " selections"));
    if (dropped > 0) {
        msgbuf_append(&msg, slice_from_cstr(", "));
        msgbuf_append_u64(&msg, dropped);
        msgbuf_append(
            &msg, slice_from_cstr(dropped == 1U ? " target dropped" : " targets dropped")
        );
    }
    msgbuf_publish(ws, &msg);
}

static ExecStatus apply_plan(Workspace* ws, ApplyPlan* plan, ViewId view_id, bool issuer) {
    BufferId buffer = ws->filter.buffer;
    BufferSlot* slot = ws_buffer(ws, buffer);
    View* view = ws_view(ws, view_id);
    EditCtx ed = {
        .ws = ws,
        .view_id = view_id,
        .view = view,
        .slot = slot,
        .buf = &slot->buf,
    };
    SelEditSpec spec = { edit_kind_for(ws->filter.kind), SEL_LAND_COVER };
    sel_set_set_primary(&plan->edits, plan->primary);
    ExecStatus st = ed_group_begin(&ed);
    if (st == STATUS_OK) {
        st = ed_sweep_other(
            &ed, &plan->edits, spec, (const ByteSlice*)plan->slices.data, plan->kept
        );
    }
    if (st == STATUS_OK && issuer) {
        ed_swap_set(&ed, &plan->edits);
    }
    if (st == STATUS_OK) {
        st = ed_changes_finish(&ed, !issuer, ASSOC_AFTER);
    }
    if (st == STATUS_OK) {
        st = ed_group_commit(&ed);
    }
    return st;
}

static bool is_continuation(uint8_t byte) {
    return (byte & 0xC0U) == 0x80U;
}

static ExecStatus apply_format(Workspace* ws, ViewId view_id) {
    FilterBatch* batch = &ws->filter;
    if (batch->stale) {
        ws_set_message(ws, "format discarded: the buffer changed meanwhile");
        return STATUS_OK;
    }
    ApplyPlan plan;
    plan_init(&plan);
    FilterTarget* target = target_at(batch, 0);
    ExecStatus st = page_list_flatten(&target->out, &plan.text);
    const uint8_t* old = batch->input.data;
    uint64_t old_len = batch->input.len;
    const uint8_t* fresh = plan.text.data;
    uint64_t new_len = plan.text.len;
    uint64_t limit = min_u64(old_len, new_len);
    uint64_t prefix = 0;
    while (st == STATUS_OK && prefix < limit && old[prefix] == fresh[prefix]) {
        prefix += 1U;
    }
    while (prefix > 0 && prefix < old_len && is_continuation(old[prefix])) {
        prefix -= 1U;
    }
    uint64_t suffix = 0;
    while (st == STATUS_OK && suffix < limit - prefix
           && old[old_len - 1U - suffix] == fresh[new_len - 1U - suffix]) {
        suffix += 1U;
    }
    while (suffix > 0 && is_continuation(old[old_len - suffix])) {
        suffix -= 1U;
    }
    if (st == STATUS_OK && prefix == old_len && old_len == new_len) {
        batch->format_ok = true;
        ws_set_message(ws, "already formatted");
    } else if (st == STATUS_OK) {
        ByteSlice middle = slice_sub(
            slice_from_parts(fresh, new_len), prefix, new_len - suffix
        );
        st = sel_set_push(&plan.edits, sel_from_range(prefix, old_len - suffix, true));
        if (st == STATUS_OK) {
            st = heap_buf_append(&plan.slices, &middle, (uint64_t)sizeof(middle));
        }
        plan.kept = 1;
        plan.primary = 0;
        if (st == STATUS_OK) {
            st = apply_plan(ws, &plan, view_id, false);
        }
        if (st == STATUS_OK) {
            batch->format_ok = true;
            ws_set_message(ws, "formatted");
        }
    }
    plan_destroy(&plan);
    return st;
}

static ExecStatus try_apply(Workspace* ws) {
    FilterBatch* batch = &ws->filter;
    assert(batch->phase == FILTER_READY);
    if (ws_buffer(ws, batch->buffer)->group_open) {
        return STATUS_OK;
    }
    ViewId view_id = pick_view(ws, batch->buffer, batch->view);
    bool issuer = view_id_eq(view_id, batch->view) && !view_id_is_null(view_id);
    FilterKind kind = batch->kind;
    if (view_id_is_null(view_id)) {
        filter_cancel(ws);
        ws_set_message(ws, "filter discarded: buffer is not shown");
        return STATUS_OK;
    }
    batch->phase = FILTER_IDLE;
    if (kind == FILTER_FORMAT) {
        ExecStatus fst = apply_format(ws, view_id);
        reset_batch(ws);
        return fst;
    }
    uint64_t dropped = batch->dropped;
    ApplyPlan plan;
    plan_init(&plan);
    ExecStatus st = plan_build(batch, &plan, &dropped);
    if (st == STATUS_OK && plan.kept == 0) {
        ws_set_message(ws, "filter: all targets dropped");
    } else if (st == STATUS_OK) {
        st = apply_plan(ws, &plan, view_id, issuer);
        if (st == STATUS_OK) {
            publish_result(ws, kind, plan.kept, dropped);
        }
    }
    plan_destroy(&plan);
    reset_batch(ws);
    return st;
}

static ExecStatus advance(Workspace* ws, bool* changed) {
    FilterBatch* batch = &ws->filter;
    if (batch->phase == FILTER_RUNNING) {
        ExecStatus st = reap_finished(ws, changed);
        if (st != STATUS_OK || batch->phase != FILTER_RUNNING) {
            return st;
        }
        st = start_queued(ws);
        if (st != STATUS_OK || batch->phase != FILTER_RUNNING) {
            return st;
        }
        if (batch->next >= target_count(batch) && all_settled(batch)) {
            batch->phase = FILTER_READY;
            *changed = true;
        }
    }
    if (batch->phase == FILTER_READY) {
        ExecStatus st = try_apply(ws);
        *changed = true;
        return st;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus editor_handle_poll(
    Workspace* ws,
    const PollEntry* ready,
    uint32_t count,
    bool* out_changed
) {
    assert(ws != nullptr);
    assert(out_changed != nullptr);
    FilterBatch* batch = &ws->filter;
    *out_changed = false;
    for (uint32_t i = 0; i < count && batch->phase == FILTER_RUNNING; i += 1U) {
        if (ready[i].revents == 0) {
            continue;
        }
        uint32_t index = ready[i].tag >> FILTER_TAG_STREAM_BITS;
        uint32_t stream = ready[i].tag & FILTER_TAG_STREAM_MASK;
        if (index >= target_count(batch) || stream >= PROC_STREAM_COUNT) {
            continue;
        }
        FilterTarget* target = target_at(batch, index);
        if (target->state != FILTER_TARGET_RUNNING || target->proc.fds[stream] != ready[i].fd) {
            continue;
        }
        ExecStatus st = STATUS_OK;
        DrainResult drained = DRAIN_OK;
        switch ((ProcStream)stream) {
        case PROC_STDIN:
            st = feed_stdin(batch, target);
            break;
        case PROC_STDOUT:
            st = drain_stdout(batch, target, &drained);
            break;
        case PROC_STDERR:
            st = drain_stderr(target);
            break;
        }
        if (st != STATUS_OK) {
            return st;
        }
        if (drained == DRAIN_TOO_LARGE) {
            fail_with_text(ws, "filter output too large");
            *out_changed = true;
            return STATUS_OK;
        }
    }
    return advance(ws, out_changed);
}

uint32_t editor_poll_fds(const Workspace* ws, PollEntry* out, uint32_t cap) {
    assert(ws != nullptr);
    const FilterBatch* batch = &ws->filter;
    uint32_t n = 0;
    if (batch->phase != FILTER_RUNNING) {
        return 0;
    }
    uint64_t count = target_count(batch);
    for (uint64_t i = 0; i < count; i += 1U) {
        const FilterTarget* target = target_at(batch, i);
        if (target->state != FILTER_TARGET_RUNNING) {
            continue;
        }
        for (uint32_t s = 0; s < PROC_STREAM_COUNT; s += 1U) {
            if (target->proc.fds[s] < 0) {
                continue;
            }
            if (n >= cap) {
                return n;
            }
            assert(i < (UINT32_MAX >> FILTER_TAG_STREAM_BITS));
            out[n] = (PollEntry){
                .fd = target->proc.fds[s],
                .events = s == (uint32_t)PROC_STDIN ? PROC_POLL_OUT : PROC_POLL_IN,
                .revents = 0,
                .tag = (u32_from_u64(i) << FILTER_TAG_STREAM_BITS) | s,
            };
            n += 1U;
        }
    }
    return n;
}

int32_t editor_poll_timeout_ms(const Workspace* ws) {
    assert(ws != nullptr);
    const FilterBatch* batch = &ws->filter;
    if (batch->phase == FILTER_READY) {
        return ws_buffer_const(ws, batch->buffer)->group_open ? -1 : 0;
    }
    if (batch->phase != FILTER_RUNNING) {
        return -1;
    }
    uint64_t count = target_count(batch);
    for (uint64_t i = 0; i < count; i += 1U) {
        const FilterTarget* target = target_at(batch, i);
        if (has_live_child(target) && outputs_closed(target)) {
            return FILTER_REAP_POLL_MS;
        }
    }
    return -1;
}

[[nodiscard]] ExecStatus filter_start(Workspace* ws, FilterKind kind, ByteSlice command) {
    assert(ws != nullptr);
    FilterBatch* batch = &ws->filter;
    if (command.len == 0) {
        ws_set_message(ws, "no command");
        return STATUS_OK;
    }
    if (batch->phase != FILTER_IDLE) {
        ws_set_message(ws, "filter already running: Ctrl-c cancels it");
        return STATUS_OK;
    }
    View* view = ws_focused_view(ws);
    BufferSlot* slot = ws_focused_buffer(ws);
    uint64_t count = sel_set_count(&view->sel);
    assert(count > 0);

    batch->kind = kind;
    batch->buffer = view->buffer;
    batch->view = ws->focus;
    batch->primary = view->sel.primary;
    ExecStatus st = heap_buf_append(&batch->command, command.ptr, command.len);
    if (st == STATUS_OK) {
        st = heap_buf_resize(&batch->targets, count * (uint64_t)sizeof(FilterTarget));
    }
    if (st != STATUS_OK) {
        batch->targets.len = 0;
        reset_batch(ws);
        return st;
    }
    const Selection* items = sel_set_items(&view->sel);
    for (uint64_t i = 0; i < count; i += 1U) {
        target_init(target_at(batch, i), sel_start(items[i]), sel_end(items[i]));
    }
    if (kind == FILTER_PIPE) {
        st = byte_range_snapshot(&slot->buf, &view->sel, &batch->input, batch);
    }
    if (st != STATUS_OK) {
        reset_batch(ws);
        return st;
    }
    batch->phase = FILTER_RUNNING;
    bool changed = false;
    st = advance(ws, &changed);
    if (st != STATUS_OK) {
        filter_cancel(ws);
    }
    return st;
}

[[nodiscard]] ExecStatus filter_start_format(Workspace* ws, ByteSlice command, bool* out_started) {
    assert(ws != nullptr);
    assert(out_started != nullptr);
    FilterBatch* batch = &ws->filter;
    *out_started = false;
    if (command.len == 0 || batch->phase != FILTER_IDLE) {
        return STATUS_OK;
    }
    BufferSlot* slot = ws_focused_buffer(ws);
    uint64_t total = buffer_total_bytes(&slot->buf);
    if (total == 0 || slot->group_open) {
        return STATUS_OK;
    }
    batch->kind = FILTER_FORMAT;
    batch->buffer = ws_focused_view_const(ws)->buffer;
    batch->view = ws->focus;
    ExecStatus st = heap_buf_append(&batch->command, command.ptr, command.len);
    if (st == STATUS_OK) {
        st = heap_buf_resize(&batch->targets, (uint64_t)sizeof(FilterTarget));
    }
    if (st == STATUS_OK) {
        target_init(target_at(batch, 0), 0, total);
        target_at(batch, 0)->input_len = total;
        st = heap_buf_resize(&batch->input, total);
    }
    if (st == STATUS_OK) {
        st = buffer_read(&slot->buf, 0, total, batch->input.data);
    }
    if (st != STATUS_OK) {
        batch->targets.len = 0;
        batch->kind = FILTER_PIPE;
        reset_batch(ws);
        return st;
    }
    batch->phase = FILTER_RUNNING;
    *out_started = true;
    bool changed = false;
    st = advance(ws, &changed);
    if (st != STATUS_OK) {
        filter_cancel(ws);
    }
    return st;
}

[[nodiscard]] ExecStatus filter_prompt_open(Workspace* ws, PromptKind kind) {
    assert(ws != nullptr);
    assert(prompt_kind_is_filter(kind));
    if (ws->filter.phase != FILTER_IDLE) {
        ws_set_message(ws, "filter already running: Ctrl-c cancels it");
        return STATUS_OK;
    }
    return ex_prompt_open(ws, kind);
}

static FilterKind kind_for_prompt(PromptKind kind) {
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

[[nodiscard]] ExecStatus filter_prompt_confirm(Workspace* ws) {
    assert(ws != nullptr);
    assert(prompt_kind_is_filter(ws->prompt.kind));
    FilterKind kind = kind_for_prompt(ws->prompt.kind);
    ByteSlice command = slice_from_parts(ws->prompt.text.data, ws->prompt.text.len);
    ExecStatus st = filter_start(ws, kind, command);
    ex_prompt_close(ws);
    return st;
}

static void drop_target(FilterBatch* batch, FilterTarget* target) {
    if (has_live_child(target)) {
        proc_signal_term(&target->proc);
    }
    proc_close_all(&target->proc);
    page_list_clear(&target->out);
    target->err.len = 0;
    if (target->state == FILTER_TARGET_DONE) {
        batch->finished -= 1U;
    }
    target->state = FILTER_TARGET_DROPPED;
    batch->dropped += 1U;
}

static ExecStatus remap_with(Workspace* ws, const PosMap* map) {
    FilterBatch* batch = &ws->filter;
    batch->stale = true;
    const Buffer* buf = &ws_buffer_const(ws, batch->buffer)->buf;
    uint64_t total = buffer_total_bytes(buf);
    uint64_t count = target_count(batch);
    for (uint64_t i = 0; i < count; i += 1U) {
        FilterTarget* target = target_at(batch, i);
        if (target->state == FILTER_TARGET_DROPPED) {
            continue;
        }
        bool was_empty = target->start == target->end;
        uint64_t start = 0;
        uint64_t end = 0;
        if (was_empty) {
            start = pos_map_apply(map, target->start, ASSOC_BEFORE);
            end = start;
        } else {
            start = pos_map_apply(map, target->start, ASSOC_AFTER);
            end = pos_map_apply(map, target->end, ASSOC_BEFORE);
        }
        start = search_snap_cp(buf, min_u64(start, total));
        end = search_snap_cp(buf, min_u64(end, total));
        if (!was_empty && start >= end) {
            drop_target(batch, target);
            continue;
        }
        target->start = start;
        target->end = was_empty ? start : end;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus filter_remap_changes(
    Workspace* ws,
    BufferId buffer,
    const ChangeSet* changes
) {
    assert(ws != nullptr);
    if (ws->filter.phase == FILTER_IDLE || !buffer_id_eq(ws->filter.buffer, buffer)) {
        return STATUS_OK;
    }
    PosMap map = { .changes = changes, .undo = nullptr, .steps = nullptr, .step_count = 0 };
    return remap_with(ws, &map);
}

[[nodiscard]] ExecStatus filter_remap_steps(
    Workspace* ws,
    BufferId buffer,
    const UndoStep* steps,
    uint64_t count
) {
    assert(ws != nullptr);
    if (ws->filter.phase == FILTER_IDLE || !buffer_id_eq(ws->filter.buffer, buffer)) {
        return STATUS_OK;
    }
    PosMap map = {
        .changes = nullptr,
        .undo = &ws_buffer_const(ws, buffer)->buf.undo,
        .steps = steps,
        .step_count = count,
    };
    return remap_with(ws, &map);
}
