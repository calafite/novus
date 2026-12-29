/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "githunk.h"

#include "buffer/buffer.h"
#include "cmd_registry.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "edit_ops.h"
#include "editor.h"
#include "ex_internal.h"
#include "gitsigns.h"
#include "insert.h"
#include "overlay.h"
#include "popup_internal.h"
#include "selection/edit.h"
#include "selection/selection.h"
#include "syntax/lex.h"
#include "term/grid.h"
#include "term/input.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "ws_bus.h"
#include "git/gitdiff.h"

#include <assert.h>
#include <time.h>

static constexpr u64 GITHUNK_TIMEOUT_NS = 5ULL * 1000000000ULL;
static constexpr u64 GITHUNK_DRAIN_CHUNK = 4096U;
static constexpr u32 GITHUNK_DRAIN_CHUNKS = 64U;
static constexpr u64 GITHUNK_ERR_CAP = 4096U;
static constexpr u32 GITHUNK_ROWS_MAX = 14U;
static constexpr u32 GITHUNK_COLS_MAX = 96U;
static constexpr u32 GITHUNK_POLL_SLICE_MS = 20U;
static constexpr u64 GITHUNK_NS_PER_MS = 1000000ULL;
static constexpr u32 GITHUNK_LEX_CAP = 256U;

struct GitHunkUi {
    Allocator allocator;
    Workspace* workspace;
    WsBus* bus;
    u32 sub_id;
    ByteBuffer* patch;
    StateTable* states;
    BufferId buffer;
    u32 line;
    bool open;
};

typedef struct {
    const char* const* argv;
    ByteSlice stdin_data;
    ByteBuffer* out;
    ByteBuffer* err;
    u64 out_cap;
} GitRunSpec;

typedef struct {
    ChildProcess* proc;
    ByteSlice stdin_data;
    u64 sent;
    ByteBuffer* out;
    ByteBuffer* err;
    u64 out_cap;
    bool overflow;
} GitIoState;

typedef struct {
    ByteBuffer* repo_root;
    ByteBuffer* rel_path;
    GitHunkList* hunks;
    u32 hunk_idx;
    u32 line;
} HunkTarget;

typedef struct {
    u16 x;
    u16 y;
    u32 w;
    u32 h;
    u32 visible_lines;
} PreviewBox;

/**
 * split a file path into its containing directory and base file name.
 *
 * @param path source file path slice.
 * @param out_dir output receiving the directory slice.
 * @param out_name output receiving the base file name slice.
 */
static void split_path(ByteSlice path, ByteSlice* out_dir, ByteSlice* out_name) {
    u64 cut = path.len;
    while (cut > 0U && path.ptr[cut - 1U] != '/') {
        cut -= 1U;
    }
    *out_name = slice_drop(path, cut);
    if (cut == 0U) {
        *out_dir = SLICE_LIT(".");
    } else if (cut == 1U) {
        *out_dir = SLICE_LIT("/");
    } else {
        *out_dir = slice_take(path, cut - 1U);
    }
}

/**
 * copy a slice into a null-terminated string backed by the scratch arena.
 *
 * @param scratch temporary arena owning the returned pointer.
 * @param text source byte slice.
 * @param out_ptr output receiving the null-terminated string pointer.
 * @return execution status; STATUS_OK on success or OOM.
 */
[[nodiscard]] static ExecStatus arena_cstr(Arena* scratch, ByteSlice text, const char** out_ptr) {
    void* raw = nullptr;
    TRY(arena_alloc(scratch, text.len + 1U, 1U, &raw));
    u8* dst = static_cast(u8*, raw);
    if (text.len > 0U) {
        core_memcpy(dst, text.ptr, text.len);
    }
    dst[text.len] = '\0';
    *out_ptr = reinterpret_cast(const char*, dst);
    return STATUS_OK;
}

typedef struct {
    u16 row;
    const char* left;
    const char* right;
    CellStyle style;
} BorderRowSpec;

typedef struct {
    u16 row;
    u16 column;
    u32 max_cols;
    ByteSlice line;
} DiffLineSpec;

/**
 * report whether byte is an ASCII CR or LF line terminator.
 *
 * @param byte input byte to test.
 * @return true for CR or LF.
 */
[[nodiscard]] static bool is_eol(u8 byte) {
    return byte == '\n' || byte == '\r';
}

/**
 * strip trailing CR and LF bytes from a byte buffer in place.
 *
 * @param buffer byte buffer whose trailing line terminators should be removed.
 */
static void trim_eol(ByteBuffer* buffer) {
    u64 len = byte_buffer_length(buffer);
    const u8* data = byte_buffer_data(buffer);
    while (len > 0U && is_eol(data[len - 1U])) {
        len -= 1U;
    }
    static_cast(void, byte_buffer_resize(buffer, len));
}

/**
 * drain immediately available bytes from a child output stream up to chunk and deadline bounds.
 *
 * @param state active subprocess IO state.
 * @param stream readable child stream selector.
 * @param target destination buffer, or null to discard bytes.
 * @param limit maximum retained byte count for target.
 * @param deadline_ns monotonic deadline timestamp in nanoseconds.
 * @return execution status; STATUS_OK on completion or OOM.
 */
[[nodiscard]] static ExecStatus drain_stream(
    GitIoState* state,
    ProcStream stream,
    ByteBuffer* target,
    u64 limit,
    u64 deadline_ns
) {
    u8 chunk[GITHUNK_DRAIN_CHUNK];
    for (u32 reads = 0U; reads < GITHUNK_DRAIN_CHUNKS; reads += 1U) {
        if (state->overflow || fs_monotonic_ns() >= deadline_ns) {
            return STATUS_OK;
        }
        ProcIo io = process_read(state->proc, stream, chunk, sizeof(chunk));
        if (io.status == PROC_IO_AGAIN) {
            return STATUS_OK;
        }
        if (io.status != PROC_IO_OK) {
            process_close_stream(state->proc, stream);
            return STATUS_OK;
        }
        if (target == nullptr) {
            continue;
        }
        u64 cur = byte_buffer_length(target);
        if (cur > limit || io.count > limit - cur) {
            if (stream == PROC_STDOUT) {
                state->overflow = true;
                return STATUS_OK;
            }
            continue;
        }
        TRY(byte_buffer_append(target, slice_from_parts(chunk, io.count)));
    }
    return STATUS_OK;
}

/**
 * write pending stdin bytes to the child process and close stdin when done.
 *
 * @param state active subprocess IO state.
 */
static void pump_stdin(GitIoState* state) {
    if (process_stream_fd(state->proc, PROC_STDIN) < 0) {
        return;
    }
    while (state->sent < state->stdin_data.len) {
        ByteSlice rem = slice_drop(state->stdin_data, state->sent);
        ProcIo io = process_write(state->proc, rem);
        if (io.status == PROC_IO_AGAIN) {
            return;
        }
        if (io.status != PROC_IO_OK) {
            process_close_stream(state->proc, PROC_STDIN);
            return;
        }
        state->sent += io.count;
    }
    process_close_stream(state->proc, PROC_STDIN);
}

/**
 * build poll descriptors for all open streams of the running git child.
 *
 * @param proc active child process handle.
 * @param entries destination array with capacity for at least three entries.
 * @return number of populated poll entries.
 */
[[nodiscard]] static u32 build_poll_entries(const ChildProcess* proc, PollEntry entries[3]) {
    u32 count = 0U;
    i32 in_fd = process_stream_fd(proc, PROC_STDIN);
    if (in_fd >= 0) {
        entries[count] = (PollEntry){ .fd = in_fd, .events = PROC_POLL_OUT };
        count += 1U;
    }
    i32 out_fd = process_stream_fd(proc, PROC_STDOUT);
    if (out_fd >= 0) {
        entries[count] = (PollEntry){ .fd = out_fd, .events = PROC_POLL_IN };
        count += 1U;
    }
    i32 err_fd = process_stream_fd(proc, PROC_STDERR);
    if (err_fd >= 0) {
        entries[count] = (PollEntry){ .fd = err_fd, .events = PROC_POLL_IN };
        count += 1U;
    }
    return count;
}

/**
 * drive a spawned git process to completion within GITHUNK_TIMEOUT_NS.
 *
 * @param state initialized subprocess IO state owning proc.
 * @param out_exit output receiving the child exit status on normal completion.
 * @param out_ok output set true when the child exited within timeout without overflow.
 * @return execution status; STATUS_OK on completion or OOM.
 */
[[nodiscard]] static ExecStatus drive_git_io(GitIoState* state, ProcExit* out_exit, bool* out_ok) {
    *out_ok = false;
    u64 start_ns = fs_monotonic_ns();
    u64 deadline_ns = UINT64_MAX;
    if (start_ns <= UINT64_MAX - GITHUNK_TIMEOUT_NS) {
        deadline_ns = start_ns + GITHUNK_TIMEOUT_NS;
    }
    for (;;) {
        u64 now_ns = fs_monotonic_ns();
        u64 elapsed = 0U;
        if (now_ns > start_ns) {
            elapsed = now_ns - start_ns;
        }
        if (elapsed >= GITHUNK_TIMEOUT_NS) {
            process_terminate(state->proc, PROC_TERM_GRACE_MS);
            return STATUS_OK;
        }
        pump_stdin(state);
        TRY(drain_stream(state, PROC_STDOUT, state->out, state->out_cap, deadline_ns));
        TRY(drain_stream(state, PROC_STDERR, state->err, GITHUNK_ERR_CAP, deadline_ns));
        if (state->overflow) {
            process_terminate(state->proc, PROC_TERM_GRACE_MS);
            return STATUS_OK;
        }
        PollEntry entries[3];
        u32 count = build_poll_entries(state->proc, entries);
        if (count == 0U && process_poll_exit(state->proc)) {
            *out_exit = process_exit_status(state->proc);
            *out_ok = !state->overflow;
            return STATUS_OK;
        }
        if (count == 0U) {
            struct timespec nap = { .tv_sec = 0, .tv_nsec = 2L * 1000000L };
            static_cast(void, nanosleep(&nap, nullptr));
            continue;
        }
        now_ns = fs_monotonic_ns();
        elapsed = 0U;
        if (now_ns > start_ns) {
            elapsed = now_ns - start_ns;
        }
        if (elapsed >= GITHUNK_TIMEOUT_NS) {
            process_terminate(state->proc, PROC_TERM_GRACE_MS);
            return STATUS_OK;
        }
        u64 rem_ms = (GITHUNK_TIMEOUT_NS - elapsed) / GITHUNK_NS_PER_MS;
        i32 wait_ms = i32_from_u64(min_u64(rem_ms + 1U, GITHUNK_POLL_SLICE_MS));
        bool expired = false;
        static_cast(void, poll_wait(entries, count, wait_ms, &expired));
    }
}

/**
 * execute git directly via argv without shell interpolation and collect its output.
 *
 * @param allocator allocator owning the transient ChildProcess handle.
 * @param spec command argv, optional stdin payload, and output buffers.
 * @param out_exit output receiving the child exit status when completed cleanly.
 * @param out_ok output set true when git ran and exited within timeout without overflow.
 * @return execution status; STATUS_OK on completion or OOM.
 */
[[nodiscard]] static ExecStatus run_git_cmd(
    Allocator allocator,
    const GitRunSpec* spec,
    ProcExit* out_exit,
    bool* out_ok
) {
    *out_ok = false;
    *out_exit = (ProcExit){ .kind = PROC_EXIT_LOST, .value = 0 };
    if (spec->out != nullptr) {
        byte_buffer_clear(spec->out);
    }
    if (spec->err != nullptr) {
        byte_buffer_clear(spec->err);
    }
    ChildProcess* proc = nullptr;
    ExecStatus status = process_spawn_argv(allocator, "git", spec->argv, &proc);
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    if (status != STATUS_OK) {
        return STATUS_OK;
    }
    GitIoState state = {
        .proc = proc,
        .stdin_data = spec->stdin_data,
        .sent = 0U,
        .out = spec->out,
        .err = spec->err,
        .out_cap = spec->out_cap,
        .overflow = false,
    };
    if (spec->stdin_data.len == 0U) {
        process_close_stream(proc, PROC_STDIN);
    }
    status = drive_git_io(&state, out_exit, out_ok);
    process_destroy(proc);
    return status;
}

/**
 * return true when a completed git command exited normally with status zero.
 *
 * @param ok true when the command completed inside the timeout and cap.
 * @param exit_info decoded process exit status.
 * @return true for exit code zero.
 */
[[nodiscard]] static bool git_succeeded(bool ok, ProcExit exit_info) {
    if (!ok) {
        return false;
    }
    return exit_info.kind == PROC_EXIT_NORMAL && exit_info.value == 0U;
}

/**
 * release temporary buffers owned by a HunkTarget.
 *
 * @param target hunk target to clear.
 */
static void hunk_target_clear(HunkTarget* target) {
    git_hunk_list_destroy(target->hunks);
    target->hunks = nullptr;
    byte_buffer_destroy(target->rel_path);
    target->rel_path = nullptr;
    byte_buffer_destroy(target->repo_root);
    target->repo_root = nullptr;
}

/**
 * query the repository root and relative path for the file in directory dir_cstr.
 *
 * @param workspace active workspace supplying the allocator.
 * @param dir_cstr null-terminated directory containing the file.
 * @param name base file name slice.
 * @param target destination receiving repo_root and rel_path buffers.
 * @param out_ok output set true when the directory belongs to a git repository.
 * @return execution status; STATUS_OK on completion or OOM.
 */
[[nodiscard]] static ExecStatus query_repo_paths(
    Workspace* workspace,
    const char* dir_cstr,
    ByteSlice name,
    HunkTarget* target,
    bool* out_ok
) {
    *out_ok = false;
    TRY(byte_buffer_create(workspace->allocator, 0U, &target->repo_root));
    TRY(byte_buffer_create(workspace->allocator, 0U, &target->rel_path));
    const char* top_argv[] = { "git", "-C", dir_cstr, "rev-parse", "--show-toplevel", nullptr };
    GitRunSpec top_spec = {
        .argv = top_argv,
        .stdin_data = slice_empty(),
        .out = target->repo_root,
        .err = nullptr,
        .out_cap = GITHUNK_ERR_CAP,
    };
    ProcExit exit_info = { 0 };
    bool ok = false;
    TRY(run_git_cmd(workspace->allocator, &top_spec, &exit_info, &ok));
    if (!git_succeeded(ok, exit_info)) {
        return STATUS_OK;
    }
    trim_eol(target->repo_root);

    const char* pre_argv[] = { "git", "-C", dir_cstr, "rev-parse", "--show-prefix", nullptr };
    GitRunSpec pre_spec = {
        .argv = pre_argv,
        .stdin_data = slice_empty(),
        .out = target->rel_path,
        .err = nullptr,
        .out_cap = GITHUNK_ERR_CAP,
    };
    TRY(run_git_cmd(workspace->allocator, &pre_spec, &exit_info, &ok));
    if (!git_succeeded(ok, exit_info)) {
        return STATUS_OK;
    }
    trim_eol(target->rel_path);
    TRY(byte_buffer_append(target->rel_path, name));
    *out_ok = true;
    return STATUS_OK;
}

/**
 * compute the focused buffer's one-based primary cursor line number.
 *
 * @param workspace non-null active workspace.
 * @param out_line output receiving the one-based line number.
 * @return execution status; STATUS_OK on success or buffer lookup error.
 */
[[nodiscard]] static ExecStatus cursor_line_one_based(const Workspace* workspace, u32* out_line) {
    const View* view = ws_focused_view_const(workspace);
    const BufferSlot* slot = ws_buffer_const(workspace, view->buffer);
    u64 line_idx = 0U;
    u64 line_start = 0U;
    TRY(buffer_line_at(slot->buf, sel_set_primary(view->sel).head, &line_idx, &line_start));
    *out_line = u32_from_u64(min_u64(line_idx + 1U, UINT32_MAX));
    return STATUS_OK;
}

/**
 * fetch fresh zero-context diff hunks for the focused buffer and locate the cursor hunk.
 *
 * @param workspace non-null active workspace.
 * @param scratch non-null temporary arena.
 * @param use_head true to diff against HEAD, false to diff against the index.
 * @param target destination receiving repo metadata, parsed hunks, and cursor hunk index.
 * @param out_found output set true when a hunk covers the current cursor line.
 * @return execution status; STATUS_OK on completion or non-fatal message, or OOM.
 */
[[nodiscard]] static ExecStatus fetch_cursor_hunk(
    Workspace* workspace,
    Arena* scratch,
    bool use_head,
    HunkTarget* target,
    bool* out_found
) {
    *out_found = false;
    *target = (HunkTarget){ 0 };
    const View* view = ws_focused_view_const(workspace);
    const BufferSlot* slot = ws_buffer_const(workspace, view->buffer);
    ByteSlice path = buffer_file_path(slot->buf);
    if (path.len == 0U) {
        ws_set_message(workspace, "no file name");
        return STATUS_OK;
    }
    TRY(cursor_line_one_based(workspace, &target->line));
    ByteSlice folder = slice_empty();
    ByteSlice name = slice_empty();
    split_path(path, &folder, &name);
    const char* dir_cstr = nullptr;
    const char* name_cstr = nullptr;
    TRY(arena_cstr(scratch, folder, &dir_cstr));
    TRY(arena_cstr(scratch, name, &name_cstr));
    bool in_repo = false;
    TRY(query_repo_paths(workspace, dir_cstr, name, target, &in_repo));
    if (!in_repo) {
        ws_set_message(workspace, "not a git repository");
        return STATUS_OK;
    }
    ByteBuffer* diff_out = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0U, &diff_out));
    const char* argv_idx[] = {
        "git",        "-C",  dir_cstr, "diff",    "--no-ext-diff",
        "--no-color", "-U0", "--",     name_cstr, nullptr,
    };
    const char* argv_head[] = {
        "git", "-C",   dir_cstr, "diff",    "--no-ext-diff", "--no-color",
        "-U0", "HEAD", "--",     name_cstr, nullptr,
    };
    GitRunSpec spec = {
        .argv = argv_idx,
        .stdin_data = slice_empty(),
        .out = diff_out,
        .err = nullptr,
        .out_cap = GIT_HUNK_TEXT_CAP,
    };
    if (use_head) {
        spec.argv = argv_head;
    }
    ProcExit exit_info = { 0 };
    bool ok = false;
    ExecStatus status = run_git_cmd(workspace->allocator, &spec, &exit_info, &ok);
    if (status == STATUS_OK && git_succeeded(ok, exit_info)) {
        status = git_diff_parse(workspace->allocator, byte_buffer_slice(diff_out), &target->hunks);
    }
    byte_buffer_destroy(diff_out);
    TRY(status);
    u32 count = git_hunk_list_count(target->hunks);
    target->hunk_idx = git_hunk_at_line(target->hunks, target->line);
    if (count == 0U || target->hunk_idx >= count) {
        ws_set_message(workspace, "no git hunk at cursor");
        return STATUS_OK;
    }
    *out_found = true;
    return STATUS_OK;
}

/**
 * mark the focused buffer's git gutter signs stale so the next service pass refreshes them.
 *
 * @param workspace non-null active workspace.
 */
static void mark_signs_stale(Workspace* workspace) {
    View* view = ws_focused_view(workspace);
    BufferSlot* slot = ws_slot_mut(workspace, view->buffer);
    slot->git_fresh = false;
    gsign_slot_mark_stale(&slot->signs);
}

/**
 * compute the half-open buffer byte range and replacement text to revert a hunk.
 *
 * @param document active buffer being reverted.
 * @param hunk hunk metadata describing old and new line spans.
 * @param old_text original removed lines joined with LF.
 * @param out_start output receiving the inclusive starting byte offset.
 * @param out_end output receiving the exclusive ending byte offset.
 * @return execution status; STATUS_OK on success or buffer error.
 */
[[nodiscard]] static ExecStatus compute_revert_range(
    const Buffer* document,
    GitHunk hunk,
    ByteBuffer* old_text,
    u64* out_start,
    u64* out_end
) {
    u64 lines = buffer_line_count(document);
    u64 buf_len = buffer_total_bytes(document);
    if (hunk.kind == GIT_HUNK_REMOVED) {
        if (hunk.new_start == 0U) {
            *out_start = 0U;
            *out_end = 0U;
            if (!hunk.old_no_nl) {
                return byte_buffer_append(old_text, SLICE_LIT("\n"));
            }
            return STATUS_OK;
        }
        u64 after = static_cast(u64, hunk.new_start) - 1U;
        if (after + 1U < lines) {
            TRY(buffer_line_start(document, after + 1U, out_start));
            *out_end = *out_start;
            if (!hunk.old_no_nl) {
                return byte_buffer_append(old_text, SLICE_LIT("\n"));
            }
            return STATUS_OK;
        }
        *out_start = buf_len;
        *out_end = buf_len;
        if (buf_len == 0U) {
            if (!hunk.old_no_nl) {
                return byte_buffer_append(old_text, SLICE_LIT("\n"));
            }
            return STATUS_OK;
        }
        ByteBuffer* prefixed = nullptr;
        TRY(byte_buffer_create(
            buffer_allocator(document), byte_buffer_length(old_text) + 2U, &prefixed
        ));
        ExecStatus st = byte_buffer_append(prefixed, SLICE_LIT("\n"));
        if (st == STATUS_OK) {
            st = byte_buffer_append(prefixed, byte_buffer_slice(old_text));
        }
        if (st == STATUS_OK && !hunk.old_no_nl) {
            st = byte_buffer_append(prefixed, SLICE_LIT("\n"));
        }
        if (st == STATUS_OK) {
            byte_buffer_clear(old_text);
            st = byte_buffer_append(old_text, byte_buffer_slice(prefixed));
        }
        byte_buffer_destroy(prefixed);
        return st;
    }
    u64 first = min_u64(static_cast(u64, hunk.start_line) - 1U, lines - 1U);
    u64 last = min_u64(first + static_cast(u64, hunk.line_count) - 1U, lines - 1U);
    TRY(buffer_line_start(document, first, out_start));
    if (last + 1U < lines) {
        TRY(buffer_line_start(document, last + 1U, out_end));
    } else {
        *out_end = buf_len;
    }
    if (hunk.kind == GIT_HUNK_MODIFIED && !hunk.old_no_nl) {
        return byte_buffer_append(old_text, SLICE_LIT("\n"));
    }
    return STATUS_OK;
}

/**
 * replace [start, end) in the focused buffer inside a single undoable transaction.
 *
 * @param workspace non-null active workspace.
 * @param start inclusive starting byte offset.
 * @param end exclusive ending byte offset.
 * @param text replacement bytes.
 * @return execution status; STATUS_OK on success or edit/allocation error.
 */
[[nodiscard]] static ExecStatus apply_revert_edit(
    Workspace* workspace,
    u64 start,
    u64 end,
    ByteSlice text
) {
    EditCtx context = editor_focus(workspace);
    TRY(ins_commit(&context));
    SelectionSet* span_sel = nullptr;
    TRY(sel_set_create(workspace->allocator, &span_sel));
    ExecStatus status = sel_set_assign_single(span_sel, sel_from_range(start, end, true));
    if (status == STATUS_OK) {
        status = ed_group_begin(&context);
    }
    if (status == STATUS_OK) {
        SelEditSpec edit_spec = { .kind = SEL_EDIT_REPLACE, .landing = SEL_LAND_BEFORE };
        status = ed_sweep_other(&context, span_sel, edit_spec, &text, 1U);
        if (status == STATUS_OK) {
            status = ed_changes_finish(&context, true, ASSOC_BEFORE);
        }
        ExecStatus commit_status = ed_group_commit(&context);
        if (status == STATUS_OK) {
            status = commit_status;
        }
    }
    sel_set_destroy(span_sel);
    return status;
}

/**
 * toggle the unified diff preview popup for the hunk at the primary cursor line.
 *
 * @param workspace non-null active workspace.
 * @param scratch non-null temporary arena.
 * @return execution status; STATUS_OK on completion or non-fatal message, or OOM.
 */
[[nodiscard]] ExecStatus githunk_preview(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    GitHunkUi* ui = workspace->githunk;
    if (ui == nullptr) {
        return STATUS_OK;
    }
    BufferId active_buf = ws_focused_view_const(workspace)->buffer;
    u32 cur_line = 0U;
    TRY(cursor_line_one_based(workspace, &cur_line));
    bool same_anchor = ui->open && buffer_id_eq(ui->buffer, active_buf);
    if (same_anchor && ui->line == cur_line) {
        githunk_dismiss(ui);
        return STATUS_OK;
    }
    bool use_head = workspace->options.ui.git_sign_baseline == GIT_SIGN_BASELINE_HEAD;
    HunkTarget target = { 0 };
    bool found = false;
    ExecStatus status = fetch_cursor_hunk(workspace, scratch, use_head, &target, &found);
    if (status != STATUS_OK || !found) {
        githunk_dismiss(ui);
        hunk_target_clear(&target);
        return status;
    }
    ByteSlice patch = git_hunk_patch(target.hunks, target.hunk_idx);
    byte_buffer_clear(ui->patch);
    status = byte_buffer_append(ui->patch, patch);
    if (status == STATUS_OK) {
        ui->buffer = active_buf;
        ui->line = target.line;
        ui->open = true;
    }
    hunk_target_clear(&target);
    return status;
}

/**
 * stage only the hunk covering the primary cursor line into the git index.
 *
 * @param workspace non-null active workspace.
 * @param scratch non-null temporary arena.
 * @return execution status; STATUS_OK on completion or non-fatal message, or OOM.
 */
[[nodiscard]] ExecStatus githunk_stage(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    HunkTarget target = { 0 };
    bool found = false;
    ExecStatus status = fetch_cursor_hunk(workspace, scratch, false, &target, &found);
    if (status != STATUS_OK || !found) {
        hunk_target_clear(&target);
        return status;
    }
    ByteBuffer* apply_buf = nullptr;
    status = byte_buffer_create(workspace->allocator, 0U, &apply_buf);
    if (status == STATUS_OK) {
        status = git_hunk_build_apply_patch(
            workspace->allocator, byte_buffer_slice(target.rel_path), target.hunks, target.hunk_idx,
            apply_buf
        );
    }
    const char* root_cstr = nullptr;
    if (status == STATUS_OK) {
        status = arena_cstr(scratch, byte_buffer_slice(target.repo_root), &root_cstr);
    }
    if (status == STATUS_OK) {
        const char* argv[] = {
            "git", "-C", root_cstr, "apply", "--cached", "--unidiff-zero", "-", nullptr,
        };
        GitRunSpec spec = {
            .argv = argv,
            .stdin_data = byte_buffer_slice(apply_buf),
            .out = nullptr,
            .err = nullptr,
            .out_cap = 0U,
        };
        ProcExit exit_info = { 0 };
        bool ok = false;
        status = run_git_cmd(workspace->allocator, &spec, &exit_info, &ok);
        if (status == STATUS_OK && git_succeeded(ok, exit_info)) {
            githunk_dismiss(workspace->githunk);
            mark_signs_stale(workspace);
            ws_set_message(workspace, "staged hunk");
        } else if (status == STATUS_OK) {
            ws_set_error(workspace, "git stage failed");
        }
    }
    byte_buffer_destroy(apply_buf);
    hunk_target_clear(&target);
    return status;
}

/**
 * revert the hunk covering the primary cursor line in the active buffer inside one undoable step.
 *
 * @param workspace non-null active workspace.
 * @param scratch non-null temporary arena.
 * @return execution status; STATUS_OK on completion or non-fatal message, or OOM.
 */
[[nodiscard]] ExecStatus githunk_revert(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    bool use_head = workspace->options.ui.git_sign_baseline == GIT_SIGN_BASELINE_HEAD;
    HunkTarget target = { 0 };
    bool found = false;
    ExecStatus status = fetch_cursor_hunk(workspace, scratch, use_head, &target, &found);
    if (status != STATUS_OK || !found) {
        hunk_target_clear(&target);
        return status;
    }
    ByteBuffer* old_text = nullptr;
    status = byte_buffer_create(workspace->allocator, 0U, &old_text);
    if (status == STATUS_OK) {
        status = git_hunk_old_text(target.hunks, target.hunk_idx, old_text);
    }
    u64 start = 0U;
    u64 end = 0U;
    if (status == STATUS_OK) {
        GitHunk hunk = git_hunk_list_at(target.hunks, target.hunk_idx);
        const Buffer* buf = ws_focused_buffer_const(workspace)->buf;
        status = compute_revert_range(buf, hunk, old_text, &start, &end);
    }
    if (status == STATUS_OK) {
        status = apply_revert_edit(workspace, start, end, byte_buffer_slice(old_text));
    }
    if (status == STATUS_OK) {
        githunk_dismiss(workspace->githunk);
        mark_signs_stale(workspace);
        ws_set_message(workspace, "reverted hunk");
    }
    byte_buffer_destroy(old_text);
    hunk_target_clear(&target);
    return status;
}

/**
 * report whether the hunk preview popup is currently open.
 *
 * @param ui hunk UI handle, or null.
 * @return true when the preview overlay is active.
 */
[[nodiscard]] bool githunk_is_open(const GitHunkUi* ui) {
    if (ui == nullptr) {
        return false;
    }
    return ui->open;
}

/**
 * close the hunk preview popup without touching buffer contents.
 *
 * @param ui hunk UI handle, or null for a no-op.
 */
void githunk_dismiss(GitHunkUi* ui) {
    if (ui == nullptr) {
        return;
    }
    ui->open = false;
}

/**
 * dismiss the hunk preview overlay on cursor, focus, close, or reload events.
 *
 * @param context borrowed GitHunkUi handle.
 * @param event emitted workspace lifecycle event.
 */
static void on_ws_event(void* context, const WsEvent* event) {
    GitHunkUi* ui = static_cast(GitHunkUi*, context);
    if (!ui->open) {
        return;
    }
    WsEventKind kind = event->kind;
    bool dismiss = kind == WS_EVT_CURSOR_MOVED || kind == WS_EVT_FOCUS_CHANGED;
    if (kind == WS_EVT_BUF_CLOSED || kind == WS_EVT_BUF_RELOADED) {
        dismiss = true;
    }
    if (dismiss) {
        githunk_dismiss(ui);
    }
}

/**
 * report whether the hunk preview overlay should render and receive input.
 *
 * @param context borrowed GitHunkUi handle.
 * @return true when open in a buffer editing mode outside the file tree.
 */
[[nodiscard]] static bool overlay_active(const void* context) {
    const GitHunkUi* ui = static_cast(const GitHunkUi*, context);
    const Workspace* ws = ui->workspace;
    if (!ui->open || ws->tree.focused) {
        return false;
    }
    return ws->modal.mode != MODE_COMMAND && ws->modal.mode != MODE_PICKER;
}

/**
 * dismiss the preview overlay on key press, consuming only escape.
 *
 * @param context borrowed GitHunkUi handle.
 * @param event incoming input event.
 * @param frame unused scratch arena.
 * @param out_consumed output set true when escape closed the preview.
 * @return always STATUS_OK.
 */
[[nodiscard]] static ExecStatus overlay_event(
    void* context,
    const InputEvent* event,
    Arena* frame,
    bool* out_consumed
) {
    static_cast(void, frame);
    *out_consumed = false;
    if (event->kind != INPUT_EVENT_KEY) {
        return STATUS_OK;
    }
    GitHunkUi* ui = static_cast(GitHunkUi*, context);
    githunk_dismiss(ui);
    if (event->as.key.code == KEY_ESC) {
        *out_consumed = true;
    }
    return STATUS_OK;
}

/**
 * draw a horizontal box border row using Unicode line drawing glyphs.
 *
 * @param grid target cell grid.
 * @param box geometry of the preview box.
 * @param spec row coordinate, corner glyphs, and cell style.
 * @return execution status; STATUS_OK on success or grid error.
 */
[[nodiscard]] static ExecStatus draw_border_row(
    CellGrid* grid,
    const PreviewBox* box,
    const BorderRowSpec* spec
) {
    CellPutSpec put = {
        .row = spec->row,
        .column = box->x,
        .cluster = slice_from_cstr(spec->left),
        .width = 1U,
        .style = spec->style,
    };
    TRY(cell_grid_put(grid, put));
    ByteSlice hbar = SLICE_LIT("\xE2\x94\x80");
    for (u32 offset = 1U; offset + 1U < box->w; offset += 1U) {
        put.column = narrow_u16(static_cast(u32, box->x) + offset);
        put.cluster = hbar;
        TRY(cell_grid_put(grid, put));
    }
    put.column = narrow_u16(static_cast(u32, box->x) + box->w - 1U);
    put.cluster = slice_from_cstr(spec->right);
    return cell_grid_put(grid, put);
}

/**
 * measure line count and maximum column width of the preview patch text.
 *
 * @param pen drawing pen supplying display width rules.
 * @param patch raw unified diff patch bytes.
 * @param out_lines output receiving line count (excluding trailing empty line).
 * @param out_width output receiving maximum line display width.
 */
static void measure_patch(const Pen* pen, ByteSlice patch, u32* out_lines, u32* out_width) {
    u32 lines = 0U;
    u32 max_w = 12U;
    u64 off = 0U;
    while (off < patch.len) {
        u64 end = off;
        while (end < patch.len && patch.ptr[end] != '\n') {
            end += 1U;
        }
        ByteSlice line = slice_sub(patch, off, end);
        u32 w = popup_text_cols(pen, line);
        if (w > max_w) {
            max_w = w;
        }
        lines += 1U;
        off = end;
        if (end < patch.len) {
            off = end + 1U;
        }
    }
    *out_lines = lines;
    *out_width = max_w;
}

/**
 * compute framed preview box geometry anchored near the cursor or bottom edge.
 *
 * @param workspace active workspace supplying cursor position.
 * @param pen drawing pen supplying grid bounds and width rules.
 * @param patch raw unified diff patch bytes.
 * @param box output geometry receiving box position and dimensions.
 * @return true when the grid is large enough to display the box.
 */
[[nodiscard]] static bool compute_preview_box(
    const Workspace* workspace,
    const Pen* pen,
    ByteSlice patch,
    PreviewBox* box
) {
    u16 grid_rows = cell_grid_rows(pen->grid);
    u16 grid_cols = cell_grid_cols(pen->grid);
    if (grid_rows < 3U || grid_cols < 8U) {
        return false;
    }
    u32 lines = 0U;
    u32 max_w = 0U;
    measure_patch(pen, patch, &lines, &max_w);
    if (lines == 0U) {
        return false;
    }
    u32 max_inner_h = min_u32(GITHUNK_ROWS_MAX, static_cast(u32, grid_rows) - 2U);
    u32 inner_h = min_u32(lines, max_inner_h);
    u32 box_h = inner_h + 2U;
    u32 box_w = min_u32(min_u32(max_w + 4U, GITHUNK_COLS_MAX), static_cast(u32, grid_cols));
    u16 box_y = 0U;
    if (!popup_place_rows(pen->grid, workspace->overlay_cursor.row, box_h, &box_y)) {
        box_y = narrow_u16(static_cast(u32, grid_rows) - box_h);
    }
    u16 box_x = popup_place_col(pen->grid, workspace->overlay_cursor.col, box_w);
    *box = (PreviewBox){
        .x = box_x,
        .y = box_y,
        .w = box_w,
        .h = box_h,
        .visible_lines = inner_h,
    };
    return true;
}

/**
 * render one syntax-highlighted diff line inside the preview box interior.
 *
 * @param ui hunk UI owning the diff lexer state table.
 * @param pen active drawing pen.
 * @param spec placement, column budget, and raw line bytes.
 * @return execution status; STATUS_OK on success or lex/grid error.
 */
[[nodiscard]] static ExecStatus render_diff_line(
    GitHunkUi* ui,
    const Pen* pen,
    const DiffLineSpec* spec
) {
    TokenSpan spans[GITHUNK_LEX_CAP];
    LexOut lex_out = { .spans = spans, .cap = GITHUNK_LEX_CAP };
    TRY(lex_line(LEXER_DIFF, ui->states, LINE_STATE_DEFAULT, spec->line, &lex_out));
    ExecStatus status = STATUS_OK;
    if (lex_out.count == 0U) {
        TextRunSpec run = {
            .row = spec->row,
            .column = spec->column,
            .max_cols = spec->max_cols,
            .text = spec->line,
            .foreground = pen->foreground,
            .attrs = 0U,
        };
        static_cast(void, popup_put_text(pen, &run, &status));
        return status;
    }
    u32 used = 0U;
    for (u32 idx = 0U; status == STATUS_OK && idx < lex_out.count && used < spec->max_cols;
         idx += 1U) {
        TokenSpan span = lex_out.spans[idx];
        CellColor fg = pen->foreground;
        if (span.kind != TOKEN_PLAIN) {
            fg = theme_token_color(ui->workspace->theme, span.kind);
        }
        TextRunSpec run = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, spec->column) + used),
            .max_cols = spec->max_cols - used,
            .text = slice_sub(spec->line, span.start, span.end),
            .foreground = fg,
            .attrs = 0U,
        };
        used += popup_put_text(pen, &run, &status);
    }
    return status;
}

/**
 * draw the top border and optional title label of the hunk preview box.
 *
 * @param pen active drawing pen.
 * @param box preview box geometry.
 * @param border_style box border colors and attributes.
 * @return execution status; STATUS_OK on success or grid error.
 */
[[nodiscard]] static ExecStatus draw_preview_header(
    const Pen* pen,
    const PreviewBox* box,
    CellStyle border_style
) {
    BorderRowSpec top = {
        .row = box->y,
        .left = "\xE2\x94\x8C",
        .right = "\xE2\x94\x90",
        .style = border_style,
    };
    TRY(draw_border_row(pen->grid, box, &top));
    if (box->w < 14U) {
        return STATUS_OK;
    }
    ExecStatus status = STATUS_OK;
    TextRunSpec title = {
        .row = box->y,
        .column = narrow_u16(static_cast(u32, box->x) + 2U),
        .max_cols = box->w - 4U,
        .text = SLICE_LIT(" git hunk "),
        .foreground = border_style.foreground,
        .attrs = CELL_ATTR_BOLD,
    };
    static_cast(void, popup_put_text(pen, &title, &status));
    return status;
}

/**
 * render the framed diff preview overlay into grid.
 *
 * @param context borrowed GitHunkUi handle.
 * @param grid destination cell grid.
 * @param frame unused scratch arena.
 * @return execution status; STATUS_OK on success or grid/lex error.
 */
[[nodiscard]] static ExecStatus overlay_render(void* context, CellGrid* grid, Arena* frame) {
    static_cast(void, frame);
    GitHunkUi* ui = static_cast(GitHunkUi*, context);
    const Workspace* ws = ui->workspace;
    ByteSlice patch = byte_buffer_slice(ui->patch);
    Pen pen = {
        .grid = grid,
        .foreground = theme_role_color(ws->theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(ws->theme, THEME_ROLE_PICKER_BG),
        .width_mode = ws_focused_view_const(ws)->cfg.width_mode,
    };
    PreviewBox box = { 0 };
    if (!compute_preview_box(ws, &pen, patch, &box)) {
        return STATUS_OK;
    }
    CellStyle border_style = {
        .foreground = theme_role_color(ws->theme, THEME_ROLE_PICKER_BORDER_FG),
        .background = pen.background,
        .attrs = 0U,
    };
    TRY(draw_preview_header(&pen, &box, border_style));
    ByteSlice vbar = SLICE_LIT("\xE2\x94\x82");
    u64 off = 0U;
    for (u32 r = 0U; r < box.visible_lines && off < patch.len; r += 1U) {
        u16 row = narrow_u16(static_cast(u32, box.y) + 1U + r);
        u64 end = off;
        while (end < patch.len && patch.ptr[end] != '\n') {
            end += 1U;
        }
        CellPutSpec put = {
            .row = row,
            .column = box.x,
            .cluster = vbar,
            .width = 1U,
            .style = border_style,
        };
        TRY(cell_grid_put(grid, put));
        TRY(popup_fill_row(&pen, row, narrow_u16(static_cast(u32, box.x) + 1U), box.w - 2U));
        if (box.w > 4U) {
            DiffLineSpec line_spec = {
                .row = row,
                .column = narrow_u16(static_cast(u32, box.x) + 2U),
                .max_cols = box.w - 4U,
                .line = slice_sub(patch, off, end),
            };
            TRY(render_diff_line(ui, &pen, &line_spec));
        }
        put.column = narrow_u16(static_cast(u32, box.x) + box.w - 1U);
        TRY(cell_grid_put(grid, put));
        off = end;
        if (end < patch.len) {
            off = end + 1U;
        }
    }
    BorderRowSpec bot = {
        .row = narrow_u16(static_cast(u32, box.y) + box.h - 1U),
        .left = "\xE2\x94\x94",
        .right = "\xE2\x94\x98",
        .style = border_style,
    };
    return draw_border_row(grid, &box, &bot);
}

/**
 * overlay dismiss callback closing the hunk preview popup.
 *
 * @param context borrowed GitHunkUi handle.
 */
static void overlay_dismiss_cb(void* context) {
    githunk_dismiss(static_cast(GitHunkUi*, context));
}

static const OverlayVtable GITHUNK_OVERLAY = {
    .name = "githunk",
    .is_active = overlay_active,
    .handle_event = overlay_event,
    .render = overlay_render,
    .dismiss = overlay_dismiss_cb,
};

/**
 * ex command handler for :git-preview.
 *
 * @param context borrowed workspace handle.
 * @param command active ex command execution context.
 * @return execution status from githunk_preview.
 */
[[nodiscard]] static ExecStatus cmd_git_preview(void* context, const ExCmdCtx* command) {
    return githunk_preview(static_cast(Workspace*, context), command->scratch);
}

/**
 * ex command handler for :git-stage.
 *
 * @param context borrowed workspace handle.
 * @param command active ex command execution context.
 * @return execution status from githunk_stage.
 */
[[nodiscard]] static ExecStatus cmd_git_stage(void* context, const ExCmdCtx* command) {
    return githunk_stage(static_cast(Workspace*, context), command->scratch);
}

/**
 * ex command handler for :git-revert.
 *
 * @param context borrowed workspace handle.
 * @param command active ex command execution context.
 * @return execution status from githunk_revert.
 */
[[nodiscard]] static ExecStatus cmd_git_revert(void* context, const ExCmdCtx* command) {
    return githunk_revert(static_cast(Workspace*, context), command->scratch);
}

/**
 * register :git-preview, :git-stage, and :git-revert commands on registry.
 *
 * @param registry non-null command registry handle.
 * @param workspace non-null workspace handle passed as command context.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] static ExecStatus register_commands(CommandRegistry* registry, Workspace* workspace) {
    const CmdSpec specs[] = {
        {
            .name = SLICE_LIT("git-preview"),
            .flags = EX_CMD_CHECK_ARGC,
            .usage = SLICE_LIT(":git-preview"),
            .run = cmd_git_preview,
            .context = workspace,
            .is_dynamic = false,
        },
        {
            .name = SLICE_LIT("git-stage"),
            .flags = EX_CMD_CHECK_ARGC,
            .usage = SLICE_LIT(":git-stage"),
            .run = cmd_git_stage,
            .context = workspace,
            .is_dynamic = false,
        },
        {
            .name = SLICE_LIT("git-revert"),
            .flags = EX_CMD_CHECK_ARGC,
            .usage = SLICE_LIT(":git-revert"),
            .run = cmd_git_revert,
            .context = workspace,
            .is_dynamic = false,
        },
    };
    for (u32 idx = 0U; idx < 3U; idx += 1U) {
        TRY(cmd_reg_add(registry, &specs[idx]));
    }
    return STATUS_OK;
}

/**
 * allocate and attach interactive git hunk UI state to workspace.
 *
 * @param workspace non-null workspace with initialized bus, commands, and overlays.
 * @param out_ui non-null output receiving the created handle.
 * @return execution status; STATUS_OK on success, or an invalid or allocation error.
 */
[[nodiscard]] ExecStatus githunk_create(Workspace* workspace, GitHunkUi** out_ui) {
    if (workspace == nullptr || out_ui == nullptr) {
        return STATUS_ERR_INVALID;
    }
    GitHunkUi* ui = nullptr;
    TRY(allocator_new(workspace->allocator, GitHunkUi, &ui));
    ui->allocator = workspace->allocator;
    ui->workspace = workspace;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0U, &ui->patch);
    if (status == STATUS_OK) {
        status = syntax_state_table_create(workspace->allocator, &ui->states);
    }
    if (status == STATUS_OK) {
        WsObserver obs = {
            .context = ui,
            .on_event = on_ws_event,
            .name = "githunk",
        };
        status = ws_bus_subscribe(workspace->bus, obs, &ui->sub_id);
        if (status == STATUS_OK) {
            ui->bus = workspace->bus;
        }
    }
    if (status == STATUS_OK) {
        status = register_commands(workspace->commands, workspace);
    }
    if (status == STATUS_OK) {
        OverlayEntry entry = {
            .context = ui,
            .vtable = &GITHUNK_OVERLAY,
            .priority = OVERLAY_PRIO_GITHUNK,
        };
        status = overlay_stack_register(workspace->overlays, entry);
    }
    if (status != STATUS_OK) {
        githunk_destroy(ui);
        return status;
    }
    *out_ui = ui;
    return STATUS_OK;
}

/**
 * unsubscribe from the workspace bus and release all storage owned by ui.
 *
 * @param ui handle to destroy, or null for a no-op.
 */
void githunk_destroy(GitHunkUi* ui) {
    if (ui == nullptr) {
        return;
    }
    if (ui->bus != nullptr) {
        ws_bus_unsubscribe(ui->bus, ui->sub_id);
        ui->bus = nullptr;
    }
    syntax_state_table_destroy(ui->states);
    ui->states = nullptr;
    byte_buffer_destroy(ui->patch);
    ui->patch = nullptr;
    Allocator allocator = ui->allocator;
    allocator_delete(allocator, GitHunkUi, ui);
}
