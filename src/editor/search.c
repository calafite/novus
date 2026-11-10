#include "editor/search.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/job.h"
#include "editor/registers.h"
#include "editor/workspace.h"
#include "regex/regex.h"
#include "selection/motion.h"
#include "selection/scan.h"
#include "selection/selection.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t SEARCH_SELECTION_MAX = 16384;
constexpr uint64_t SEARCH_PROGRESS_CAP = 99;

typedef struct {
    ByteSlice pattern;
    ViewId view;
    RegexDir dir;
    SearchPurpose purpose;
    bool extend;
    bool from_is_point;
    uint32_t count;
    uint64_t from;
} SearchSpec;

typedef struct {
    uint8_t data[EDITOR_MESSAGE_CAP];
    uint32_t len;
} MsgBuf;

static void msg_append(MsgBuf* msg, ByteSlice text) {
    uint64_t room = (uint64_t)EDITOR_MESSAGE_CAP - msg->len;
    uint64_t take = min_u64(text.len, room);
    if (take > 0) {
        core_memcpy(msg->data + msg->len, text.ptr, take);
    }
    msg->len += u32_from_u64(take);
}

static void msg_append_u64(MsgBuf* msg, uint64_t value) {
    uint8_t rev[20];
    uint32_t n = 0;
    do {
        rev[n] = u8_from_u64('0' + value % 10U);
        n += 1U;
        value /= 10U;
    } while (value > 0);
    uint8_t digits[20];
    for (uint32_t i = 0; i < n; i += 1U) {
        digits[i] = rev[n - 1U - i];
    }
    msg_append(msg, slice_from_parts(digits, n));
}

static void msg_publish(Workspace* ws, const MsgBuf* msg) {
    ws_set_message_bytes(ws, slice_from_parts(msg->data, msg->len));
}

static void report_invalid_pattern(Workspace* ws, RegexError err) {
    MsgBuf msg = { .len = 0 };
    msg_append(&msg, slice_from_cstr("invalid pattern: "));
    msg_append(&msg, regex_error_message(err.kind));
    msg_append(&msg, slice_from_cstr(" (at byte "));
    msg_append_u64(&msg, err.offset);
    msg_append(&msg, slice_from_cstr(")"));
    msg_publish(ws, &msg);
}

static uint64_t snap_cp(const Buffer* buf, uint64_t pos) {
    uint64_t total = buffer_total_bytes(buf);
    if (pos >= total) {
        return total;
    }
    for (uint64_t back = 1; back <= 3U && back <= pos; back += 1U) {
        uint8_t bytes[4];
        uint64_t start = pos - back;
        uint64_t avail = min_u64(4U, total - start);
        TextToken tok = { 0 };
        if (buffer_read(buf, start, avail, bytes) != STATUS_OK
            || !utf8_decode_next(slice_from_parts(bytes, avail), 0, &tok)) {
            return pos;
        }
        if (!tok.is_raw_byte && tok.byte_len > back) {
            return start;
        }
    }
    return pos;
}

static uint64_t next_cp(const Buffer* buf, uint64_t pos) {
    uint64_t total = buffer_total_bytes(buf);
    if (pos >= total) {
        return total;
    }
    uint8_t bytes[4];
    uint64_t avail = min_u64(4U, total - pos);
    TextToken tok = { 0 };
    if (buffer_read(buf, pos, avail, bytes) != STATUS_OK
        || !utf8_decode_next(slice_from_parts(bytes, avail), 0, &tok)) {
        return pos + 1U;
    }
    return pos + tok.byte_len;
}

static uint64_t prev_cp(const Buffer* buf, uint64_t pos) {
    return pos == 0 ? 0 : snap_cp(buf, pos - 1U);
}

static uint64_t pass_bound(RegexDir dir, uint64_t total) {
    return dir == REGEX_DIR_FORWARD ? total : 0;
}

static uint64_t span_between(uint64_t a, uint64_t b) {
    return a > b ? a - b : b - a;
}

static const Buffer* job_buffer(const Workspace* ws) {
    return &ws_buffer_const(ws, ws->job.buffer)->buf;
}

static void begin_iteration(SearchJob* sj, uint64_t total, uint64_t from, uint64_t skip) {
    sj->origin = from;
    sj->skip_empty_at = skip;
    sj->pass2 = false;
    uint64_t bound = pass_bound(sj->dir, total);
    sj->pass_len = span_between(bound, from);
    regex_search_reset(&sj->search, sj->dir, from, bound);
}

static bool begin_second_pass(SearchJob* sj, uint64_t total) {
    bool needed = sj->dir == REGEX_DIR_FORWARD ? sj->origin > 0 : sj->origin < total;
    if (sj->pass2 || !needed) {
        return false;
    }
    sj->pass2 = true;
    sj->wrapped = true;
    sj->skip_empty_at = REGEX_NO_POS;
    uint64_t from = sj->dir == REGEX_DIR_FORWARD ? 0 : total;
    regex_search_reset(&sj->search, sj->dir, from, pass_bound(sj->dir, total));
    return true;
}

static bool skip_past_origin(SearchJob* sj, const Buffer* buf, uint64_t total) {
    uint64_t from = 0;
    if (sj->dir == REGEX_DIR_FORWARD) {
        if (sj->origin >= total) {
            return false;
        }
        from = next_cp(buf, sj->origin);
    } else {
        if (sj->origin == 0) {
            return false;
        }
        from = prev_cp(buf, sj->origin);
    }
    sj->skip_empty_at = REGEX_NO_POS;
    regex_search_reset(&sj->search, sj->dir, from, pass_bound(sj->dir, total));
    return true;
}

static Selection hit_selection(const Buffer* buf, RegexSpan span, RegexDir dir) {
    bool forward = dir == REGEX_DIR_FORWARD;
    if (span.start != span.end) {
        return sel_from_range(span.start, span.end, forward);
    }
    if (span.start >= buffer_total_bytes(buf)) {
        return sel_point(span.start);
    }
    Scan scan = { 0 };
    scan_init(&scan, buf);
    return sel_from_range(span.start, scan_next_boundary(&scan, span.start), forward);
}

static ExecStatus install_clone(Workspace* ws, View* view, const SelectionSet* source) {
    SelectionSet fresh = { 0 };
    sel_set_init(&fresh);
    ExecStatus st = sel_set_clone(source, &fresh);
    if (st == STATUS_OK) {
        st = sel_set_clamp(&fresh, buffer_total_bytes(&ws_buffer_const(ws, view->buffer)->buf));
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

static ExecStatus restore_original(Workspace* ws, View* view) {
    view->anchor = ws->prompt.orig_anchor;
    return install_clone(ws, view, &ws->prompt.orig_sel);
}

static ExecStatus apply_hits(Workspace* ws, View* view, const SearchJob* sj) {
    uint64_t count = sj->hits.len / (uint64_t)sizeof(Selection);
    if (count == 0) {
        return sj->purpose == SEARCH_PREVIEW ? restore_original(ws, view) : STATUS_OK;
    }
    const Selection* hits = (const Selection*)sj->hits.data;
    ExecStatus st = STATUS_OK;
    if (sj->purpose == SEARCH_PREVIEW) {
        st = install_clone(ws, view, &ws->prompt.orig_sel);
    }
    if (st != STATUS_OK) {
        return st;
    }
    if (!sj->extend) {
        st = sel_set_assign_single(&view->sel, hits[count - 1U]);
    } else {
        for (uint64_t i = 0; i < count && st == STATUS_OK; i += 1U) {
            st = sel_set_push(&view->sel, hits[i]);
        }
        if (st == STATUS_OK) {
            sel_set_set_primary(&view->sel, sel_set_count(&view->sel) - 1U);
            st = sel_set_normalize(&view->sel);
        }
    }
    if (st != STATUS_OK) {
        return st;
    }
    return goal_cols_reset(&view->goals, sel_set_count(&view->sel));
}

static ExecStatus finish_search(Workspace* ws) {
    Job* job = &ws->job;
    const SearchJob* sj = &job->search;
    View* view = ws_view(ws, job->view);
    assert(buffer_id_eq(view->buffer, job->buffer));
    bool found = sj->hits.len > 0;
    ExecStatus st = apply_hits(ws, view, sj);
    if (sj->purpose != SEARCH_PREVIEW && st == STATUS_OK) {
        if (!found) {
            ws_set_message(ws, "no match");
        } else if (sj->wrapped) {
            ws_set_message(ws, "search wrapped");
        }
    }
    job_cancel(ws);
    return st;
}

typedef enum : uint8_t {
    NEXT_RUN = 0,
    NEXT_DONE,
} NextStep;

static ExecStatus record_hit(Workspace* ws, RegexSpan span, NextStep* next) {
    SearchJob* sj = &ws->job.search;
    const Buffer* buf = job_buffer(ws);
    uint64_t total = buffer_total_bytes(buf);
    *next = NEXT_RUN;
    if (span.start == span.end && span.start == sj->skip_empty_at) {
        if (skip_past_origin(sj, buf, total) || begin_second_pass(sj, total)) {
            return STATUS_OK;
        }
        *next = NEXT_DONE;
        return STATUS_OK;
    }
    Selection hit = hit_selection(buf, span, sj->dir);
    ExecStatus st = heap_buf_append(&sj->hits, &hit, (uint64_t)sizeof(hit));
    if (st != STATUS_OK) {
        return st;
    }
    sj->remaining -= 1U;
    if (sj->remaining == 0) {
        *next = NEXT_DONE;
        return STATUS_OK;
    }
    bool forward = sj->dir == REGEX_DIR_FORWARD;
    uint64_t from = forward ? sel_end(hit) : sel_start(hit);
    uint64_t skip = (!forward || sel_is_empty(hit)) ? from : REGEX_NO_POS;
    begin_iteration(sj, total, from, skip);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus search_job_run(Workspace* ws, RegexBudget budget) {
    assert(ws != nullptr);
    assert(ws->job.kind == JOB_SEARCH);
    SearchJob* sj = &ws->job.search;
    for (;;) {
        const Buffer* buf = job_buffer(ws);
        RegexText text = { .tree = &buf->pieces, .root = buf->active_root };
        RegexStep step = regex_search_step(&sj->search, text, budget);
        NextStep next = NEXT_RUN;
        switch (step) {
        case REGEX_STEP_MORE:
            return STATUS_OK;
        case REGEX_STEP_NOT_FOUND:
            if (!begin_second_pass(sj, buffer_total_bytes(buf))) {
                next = NEXT_DONE;
            }
            break;
        case REGEX_STEP_FOUND: {
            RegexSpan span = regex_search_match(&sj->search).group[0];
            ExecStatus st = record_hit(ws, span, &next);
            if (st != STATUS_OK) {
                return st;
            }
            break;
        }
        }
        if (next == NEXT_DONE) {
            return finish_search(ws);
        }
        if (budget.deadline_ns != 0 && fs_monotonic_ns() >= budget.deadline_ns) {
            return STATUS_OK;
        }
    }
}

void search_job_release(SearchJob* job) {
    assert(job != nullptr);
    regex_search_destroy(&job->search);
    regex_destroy(&job->re);
    job->hits.len = 0;
}

[[nodiscard]] ExecStatus search_job_remap(Workspace* ws, const PosMap* map) {
    assert(ws != nullptr);
    assert(ws->job.kind == JOB_SEARCH);
    SearchJob* sj = &ws->job.search;
    const Buffer* buf = job_buffer(ws);
    uint64_t total = buffer_total_bytes(buf);
    uint64_t count = sj->hits.len / (uint64_t)sizeof(Selection);
    Selection* hits = (Selection*)sj->hits.data;
    for (uint64_t i = 0; i < count; i += 1U) {
        hits[i].anchor = min_u64(pos_map_apply(map, hits[i].anchor, ASSOC_BEFORE), total);
        hits[i].head = min_u64(pos_map_apply(map, hits[i].head, ASSOC_BEFORE), total);
    }
    uint64_t origin = snap_cp(buf, pos_map_apply(map, sj->origin, ASSOC_BEFORE));
    bool second = sj->pass2;
    begin_iteration(sj, total, origin, REGEX_NO_POS);
    if (second) {
        (void)begin_second_pass(sj, total);
    }
    return STATUS_OK;
}

uint32_t search_job_progress_percent(const Workspace* ws) {
    assert(ws != nullptr);
    const SearchJob* sj = &ws->job.search;
    uint64_t total = buffer_total_bytes(job_buffer(ws));
    if (total == 0) {
        return 0;
    }
    bool forward = sj->dir == REGEX_DIR_FORWARD;
    uint64_t pass_from = sj->origin;
    uint64_t done = 0;
    if (sj->pass2) {
        pass_from = forward ? 0 : total;
        done = sj->pass_len;
    }
    done += span_between(sj->search.pos, pass_from);
    return u32_from_u64(min_u64(done * 100U / total, SEARCH_PROGRESS_CAP));
}

static ExecStatus search_begin(Workspace* ws, const SearchSpec* spec, RegexError* err) {
    job_cancel(ws);
    SearchJob* sj = &ws->job.search;
    ExecStatus st = regex_compile(&sj->re, spec->pattern, err);
    if (st != STATUS_OK) {
        return st;
    }
    const Buffer* buf = &ws_buffer_const(ws, ws_view_const(ws, spec->view)->buffer)->buf;
    uint64_t total = buffer_total_bytes(buf);
    uint64_t from = snap_cp(buf, spec->from);
    uint64_t bound = pass_bound(spec->dir, total);
    st = regex_search_init(&sj->search, &sj->re, spec->dir, from, bound);
    if (st != STATUS_OK) {
        regex_destroy(&sj->re);
        return st;
    }
    bool forward = spec->dir == REGEX_DIR_FORWARD;
    sj->hits.len = 0;
    sj->remaining = max_u32(spec->count, 1U);
    sj->dir = spec->dir;
    sj->purpose = spec->purpose;
    sj->extend = spec->extend;
    sj->wrapped = false;
    uint64_t skip = (!forward || spec->from_is_point) ? from : REGEX_NO_POS;
    begin_iteration(sj, total, from, skip);
    ws->job.view = spec->view;
    ws->job.buffer = ws_view_const(ws, spec->view)->buffer;
    ws->job.kind = JOB_SEARCH;
    return STATUS_OK;
}

static uint64_t spec_origin(Selection primary, RegexDir dir) {
    return dir == REGEX_DIR_FORWARD ? sel_end(primary) : sel_start(primary);
}

static ExecStatus commit_last_search(Workspace* ws, ByteSlice pattern, RegexDir dir) {
    ExecStatus st = heap_buf_resize(&ws->last_search.pattern, pattern.len);
    if (st != STATUS_OK) {
        ws->last_search.has_pattern = false;
        return st;
    }
    if (pattern.len > 0) {
        core_memcpy(ws->last_search.pattern.data, pattern.ptr, pattern.len);
    }
    ws->last_search.dir = dir;
    ws->last_search.has_pattern = true;

    RegSlot slot = { 0 };
    reg_slot_init(&slot);
    st = reg_slot_push(&slot, pattern);
    if (st == STATUS_OK) {
        RegId previous = ws->regs.last_yank;
        reg_commit(&ws->regs, REG_SEARCH, &slot);
        ws->regs.last_yank = previous;
    }
    reg_slot_destroy(&slot);
    return st;
}

static RegexDir prompt_dir(const Workspace* ws) {
    return ws->prompt.kind == PROMPT_SEARCH_BWD ? REGEX_DIR_BACKWARD : REGEX_DIR_FORWARD;
}

[[nodiscard]] ExecStatus search_prompt_open(Workspace* ws, RegexDir dir, uint32_t count) {
    assert(ws != nullptr);
    job_cancel(ws);
    View* view = ws_focused_view(ws);
    ExecStatus st = sel_set_clone(&view->sel, &ws->prompt.orig_sel);
    if (st != STATUS_OK) {
        return st;
    }
    ws->prompt.orig_anchor = view->anchor;
    ws->prompt.count = max_u32(count, 1U);
    return ex_prompt_open(ws, dir == REGEX_DIR_FORWARD ? PROMPT_SEARCH_FWD : PROMPT_SEARCH_BWD);
}

[[nodiscard]] ExecStatus search_prompt_cancel(Workspace* ws) {
    assert(ws != nullptr);
    job_cancel(ws);
    ExecStatus st = restore_original(ws, ws_focused_view(ws));
    ex_prompt_close(ws);
    return st;
}

[[nodiscard]] ExecStatus search_prompt_changed(Workspace* ws) {
    assert(ws != nullptr);
    job_cancel(ws);
    View* view = ws_focused_view(ws);
    if (ws->prompt.text.len == 0) {
        return restore_original(ws, view);
    }
    RegexDir dir = prompt_dir(ws);
    Selection primary = sel_set_primary(&ws->prompt.orig_sel);
    SearchSpec spec = {
        .pattern = slice_from_parts(ws->prompt.text.data, ws->prompt.text.len),
        .view = ws->focus,
        .dir = dir,
        .purpose = SEARCH_PREVIEW,
        .extend = ws->prompt.return_mode == MODE_SELECT,
        .from_is_point = sel_is_empty(primary),
        .count = 1,
        .from = spec_origin(primary, dir),
    };
    RegexError err = { 0 };
    ExecStatus st = search_begin(ws, &spec, &err);
    if (st == STATUS_ERR_INVALID) {
        return restore_original(ws, view);
    }
    if (st != STATUS_OK) {
        return st;
    }
    return job_run_first_slice(ws);
}

[[nodiscard]] ExecStatus search_prompt_confirm(Workspace* ws) {
    assert(ws != nullptr);
    job_cancel(ws);
    View* view = ws_focused_view(ws);
    RegexDir dir = prompt_dir(ws);
    bool typed = ws->prompt.text.len > 0;
    ExecStatus st = restore_original(ws, view);
    if (st != STATUS_OK) {
        ex_prompt_close(ws);
        return st;
    }
    if (!typed && !ws->last_search.has_pattern) {
        ex_prompt_close(ws);
        ws_set_message(ws, "no previous search pattern");
        return STATUS_OK;
    }
    Selection primary = sel_set_primary(&view->sel);
    ByteSlice pattern = typed
        ? slice_from_parts(ws->prompt.text.data, ws->prompt.text.len)
        : slice_from_parts(ws->last_search.pattern.data, ws->last_search.pattern.len);
    SearchSpec spec = {
        .pattern = pattern,
        .view = ws->focus,
        .dir = dir,
        .purpose = SEARCH_CONFIRM,
        .extend = ws->prompt.return_mode == MODE_SELECT,
        .from_is_point = sel_is_empty(primary),
        .count = ws->prompt.count,
        .from = spec_origin(primary, dir),
    };
    RegexError err = { 0 };
    st = search_begin(ws, &spec, &err);
    if (st == STATUS_ERR_INVALID) {
        ex_prompt_close(ws);
        report_invalid_pattern(ws, err);
        return STATUS_OK;
    }
    if (st != STATUS_OK) {
        ex_prompt_close(ws);
        return st;
    }
    st = typed ? commit_last_search(ws, pattern, dir) : STATUS_OK;
    ws->last_search.dir = dir;
    ex_prompt_close(ws);
    if (st != STATUS_OK) {
        return st;
    }
    return job_run_first_slice(ws);
}

[[nodiscard]] ExecStatus search_repeat(EditCtx* ed, bool reverse, uint32_t count) {
    assert(ed != nullptr);
    Workspace* ws = ed->ws;
    if (!ws->last_search.has_pattern) {
        ws_set_message(ws, "no previous search pattern");
        return STATUS_OK;
    }
    bool last_forward = ws->last_search.dir == REGEX_DIR_FORWARD;
    RegexDir dir = last_forward != reverse ? REGEX_DIR_FORWARD : REGEX_DIR_BACKWARD;
    Selection primary = sel_set_primary(&ed->view->sel);
    SearchSpec spec = {
        .pattern = slice_from_parts(ws->last_search.pattern.data, ws->last_search.pattern.len),
        .view = ed->view_id,
        .dir = dir,
        .purpose = SEARCH_REPEAT,
        .extend = ws->mode == MODE_SELECT,
        .from_is_point = sel_is_empty(primary),
        .count = count,
        .from = spec_origin(primary, dir),
    };
    RegexError err = { 0 };
    ExecStatus st = search_begin(ws, &spec, &err);
    if (st == STATUS_ERR_INVALID) {
        report_invalid_pattern(ws, err);
        return STATUS_OK;
    }
    if (st != STATUS_OK) {
        return st;
    }
    return job_run_first_slice(ws);
}

static bool is_regex_meta(uint8_t byte) {
    constexpr uint8_t META[] = {
        '\\', '.', '+', '*', '?', '(', ')', '[', ']', '{', '}', '|', '^', '$',
    };
    for (uint64_t i = 0; i < sizeof(META); i += 1U) {
        if (META[i] == byte) {
            return true;
        }
    }
    return false;
}

static uint64_t escape_pattern(ByteSlice text, uint8_t* out) {
    constexpr uint8_t HEX[] = "0123456789ABCDEF";
    uint64_t len = 0;
    uint64_t pos = 0;
    while (pos < text.len) {
        TextToken tok = { 0 };
        bool decoded = utf8_decode_next(text, pos, &tok);
        assert(decoded);
        if (tok.is_raw_byte) {
            out[len] = '\\';
            out[len + 1U] = 'x';
            out[len + 2U] = HEX[tok.raw_byte >> 4U];
            out[len + 3U] = HEX[tok.raw_byte & 0x0FU];
            len += 4U;
        } else {
            if (tok.byte_len == 1U && is_regex_meta(text.ptr[pos])) {
                out[len] = '\\';
                len += 1U;
            }
            core_memcpy(out + len, text.ptr + pos, tok.byte_len);
            len += tok.byte_len;
        }
        pos += tok.byte_len;
    }
    return len;
}

[[nodiscard]] ExecStatus search_selection(EditCtx* ed, Arena* frame) {
    assert(ed != nullptr);
    assert(frame != nullptr);
    Workspace* ws = ed->ws;
    Selection primary = sel_set_primary(&ed->view->sel);
    uint64_t len = sel_len(primary);
    if (len == 0) {
        ws_set_message(ws, "no selection to search for");
        return STATUS_OK;
    }
    if (len > SEARCH_SELECTION_MAX) {
        ws_set_message(ws, "selection too long to search for");
        return STATUS_OK;
    }
    void* raw = nullptr;
    ExecStatus st = arena_alloc(frame, len * 5U, 1, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* source = raw;
    uint8_t* escaped = source + len;
    st = buffer_read(ed->buf, sel_start(primary), len, source);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t escaped_len = escape_pattern(slice_from_parts(source, len), escaped);
    ByteSlice pattern = slice_from_parts(escaped, escaped_len);
    st = commit_last_search(ws, pattern, REGEX_DIR_FORWARD);
    if (st != STATUS_OK) {
        return st;
    }
    MsgBuf msg = { .len = 0 };
    msg_append(&msg, slice_from_cstr("/"));
    msg_append(&msg, pattern);
    msg_publish(ws, &msg);
    return STATUS_OK;
}
