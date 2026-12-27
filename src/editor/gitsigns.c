/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-27
 */
#include "editor/gitsigns.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/lsp_cmd.h"
#include "editor/workspace.h"
#include "git/gitdiff.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t GSIGNS_DRAIN_CHUNK = 4096;
constexpr uint64_t NS_PER_MS = 1000000ULL;

/* initializes a slot with no stored hunks and a pending first refresh. */
void gsign_slot_init(GitSignSlot* slot) {
    assert(slot != nullptr);
    *slot = (GitSignSlot){ .stale = true };
    heap_buf_init(&slot->hunks);
}

/* releases a slot's stored hunk array. */
void gsign_slot_destroy(GitSignSlot* slot) {
    assert(slot != nullptr);
    heap_buf_destroy(&slot->hunks);
    slot->count = 0;
}

/* marks a slot for a debounced refresh without discarding its last result. */
void gsign_slot_mark_stale(GitSignSlot* slot) {
    assert(slot != nullptr);
    slot->stale = true;
}

/* returns a read-only view of a slot's stored hunks. */
GitHunkList gsign_slot_list(const GitSignSlot* slot) {
    assert(slot != nullptr);
    return (GitHunkList){ .items = (const GitHunk*)slot->hunks.data, .count = slot->count };
}

/* initializes the single-child refresh controller and its output buffer. */
void gsigns_init(GitSigns* signs) {
    assert(signs != nullptr);
    *signs = (GitSigns){ .proc = nullptr };
    heap_buf_init(&signs->out);
}

/* kills the running child, if any, and returns the refresh state to idle. */
static void reset_active(GitSigns* signs) {
    if (signs->active) {
        process_terminate(signs->proc, PROC_TERM_GRACE_MS);
    }
    process_destroy(signs->proc);
    signs->proc = nullptr;
    signs->active = false;
    signs->overflow = false;
    signs->out.len = 0;
}

/* stops any running child and releases the refresh output buffer. */
void gsigns_destroy(GitSigns* signs) {
    assert(signs != nullptr);
    reset_active(signs);
    heap_buf_destroy(&signs->out);
}

/* tells whether the workspace has a child refresh in flight. */
bool gsigns_has_active(const Workspace* ws) {
    assert(ws != nullptr);
    return ws->gsigns.active;
}

/* writes the running child's stdout descriptor into the poll list when capacity allows. */
uint32_t gsigns_poll_fds(const Workspace* ws, PollEntry* out, uint32_t cap) {
    assert(ws != nullptr);
    const GitSigns* signs = &ws->gsigns;
    int32_t stdout_fd = process_stream_fd(signs->proc, PROC_STDOUT);
    if (!signs->active || cap == 0 || stdout_fd < 0) {
        return 0;
    }
    out[0] = (PollEntry){
        .fd = stdout_fd,
        .events = PROC_POLL_IN,
        .revents = 0,
        .tag = (uint32_t)PROC_STDOUT,
    };
    return 1;
}

/* looks up a live buffer slot by its pool index. */
static BufferSlot* slot_by_index(Workspace* ws, uint32_t idx) {
    return slab_get(ws->buffers, idx);
}

/* looks up a live buffer slot by its pool index without allowing changes. */
static const BufferSlot* slot_by_index_const(const Workspace* ws, uint32_t idx) {
    return slab_get_const(ws->buffers, idx);
}

/* returns the nearest refresh deadline or the poll interval for an active child. */
int32_t gsigns_poll_timeout_ms(const Workspace* ws, uint64_t now_ns) {
    assert(ws != nullptr);
    if (!ws->options.ui.git_signs) {
        return -1;
    }
    if (ws->gsigns.baseline != ws->options.ui.git_sign_baseline) {
        return 0;
    }
    if (ws->gsigns.active) {
        return GSIGNS_POLL_MS;
    }
    int32_t best = -1;
    for (uint32_t i = 1; i < slab_capacity(ws->buffers); i += 1U) {
        if (!slab_is_live(ws->buffers, i)) {
            continue;
        }
        const GitSignSlot* sign = &slot_by_index_const(ws, i)->signs;
        if (!sign->stale) {
            continue;
        }
        int32_t wait = 0;
        if (sign->due_ns > now_ns) {
            wait = i32_from_u64((sign->due_ns - now_ns + NS_PER_MS - 1U) / NS_PER_MS);
        }
        if (best < 0 || wait < best) {
            best = wait;
        }
    }
    return best;
}

/* appends a plain text string to a growable buffer. */
static ExecStatus append_cstr(HeapBuf* out, const char* text) {
    ByteSlice slice = slice_from_cstr(text);
    return heap_buf_append(out, slice.ptr, slice.len);
}

/* appends text as one single-quoted shell word, escaping any quote inside it. */
static ExecStatus append_quoted(HeapBuf* out, ByteSlice text) {
    ExecStatus st = append_cstr(out, "'");
    for (uint64_t i = 0; st == STATUS_OK && i < text.len; i += 1U) {
        if (text.ptr[i] == '\'') {
            st = append_cstr(out, "'\\''");
        } else {
            st = heap_buf_append(out, &text.ptr[i], 1);
        }
    }
    if (st == STATUS_OK) {
        st = append_cstr(out, "'");
    }
    return st;
}

/*
 * splits a path into the directory git should run in and the file name it is asked about. a
 * path without a slash lives in the current directory and a path directly under the root
 * lives in the root.
 */
static void split_path(ByteSlice path, ByteSlice* dir, ByteSlice* name) {
    uint64_t cut = path.len;
    while (cut > 0 && path.ptr[cut - 1U] != '/') {
        cut -= 1U;
    }
    *name = slice_drop(path, cut);
    if (cut == 0) {
        *dir = slice_from_cstr(".");
    } else if (cut == 1U) {
        *dir = slice_from_cstr("/");
    } else {
        *dir = slice_take(path, cut - 1U);
    }
}

/*
 * builds the shell command for the diff of one file. the shell silences its own errors first
 * so a missing git program stays quiet, and optional locks are turned off so the refresh never
 * contends with the user's own git commands. paths are quoted, so odd file names are safe.
 */
static ExecStatus build_command(HeapBuf* cmd, ByteSlice path, GitSignBaseline baseline) {
    ByteSlice dir = slice_empty();
    ByteSlice name = slice_empty();
    split_path(path, &dir, &name);
    ExecStatus st = append_cstr(cmd, "exec 2>/dev/null; GIT_OPTIONAL_LOCKS=0 git -C ");
    if (st == STATUS_OK) {
        st = append_quoted(cmd, dir);
    }
    if (st == STATUS_OK) {
        st = append_cstr(cmd, " diff --no-ext-diff --no-color -U0");
    }
    if (st == STATUS_OK && baseline == GIT_SIGN_BASELINE_HEAD) {
        st = append_cstr(cmd, " HEAD");
    }
    if (st == STATUS_OK) {
        st = append_cstr(cmd, " -- ");
    }
    if (st == STATUS_OK) {
        st = append_quoted(cmd, name);
    }
    return st;
}

/*
 * starts the diff of one buffer and clears its stale mark. a child that cannot be started just
 * leaves the buffer without signs, because nothing the user can act on went wrong. only memory
 * exhaustion is reported.
 */
static ExecStatus start_refresh(Workspace* ws, uint32_t idx, uint64_t now_ns) {
    BufferSlot* slot = slot_by_index(ws, idx);
    ByteSlice path = slice_from_parts(slot->buf.file_path.data, slot->buf.file_path.len);
    GitSigns* signs = &ws->gsigns;
    GitSignBaseline baseline = ws->options.ui.git_sign_baseline;
    HeapBuf cmd = { 0 };
    heap_buf_init(&cmd);
    ExecStatus st = build_command(&cmd, path, baseline);
    if (st == STATUS_OK) {
        st = process_spawn(allocator_heap(), slice_from_parts(cmd.data, cmd.len), &signs->proc);
    }
    heap_buf_destroy(&cmd);
    slot->signs.stale = false;
    slot->signs.due_ns = 0;
    if (st == STATUS_ERR_OOM) {
        return st;
    }
    if (st != STATUS_OK) {
        signs->proc = nullptr;
        slot->signs.count = 0;
        return STATUS_OK;
    }
    process_close_stream(signs->proc, PROC_STDIN);
    process_close_stream(signs->proc, PROC_STDERR);
    signs->active = true;
    signs->overflow = false;
    signs->buffer = idx;
    signs->started_ns = now_ns;
    signs->baseline = baseline;
    signs->out.len = 0;
    return STATUS_OK;
}

/*
 * reads whatever the child has written so far without blocking. output past the cap is
 * dropped and flagged so the whole result is discarded later.
 */
static ExecStatus drain_stdout(GitSigns* signs) {
    uint8_t chunk[GSIGNS_DRAIN_CHUNK];
    for (;;) {
        ProcIo io = process_read(signs->proc, PROC_STDOUT, chunk, sizeof(chunk));
        switch (io.status) {
        case PROC_IO_OK:
            if (signs->out.len + io.count > GSIGNS_OUT_CAP) {
                signs->overflow = true;
            } else {
                ExecStatus st = heap_buf_append(&signs->out, chunk, io.count);
                if (st != STATUS_OK) {
                    return st;
                }
            }
            break;
        case PROC_IO_AGAIN:
            return STATUS_OK;
        case PROC_IO_CLOSED:
        case PROC_IO_ERROR:
            process_close_stream(signs->proc, PROC_STDOUT);
            return STATUS_OK;
        }
    }
}

/* tells whether a slot already holds exactly the given regions. */
static bool same_hunks(const GitSignSlot* sign, GitHunkList fresh) {
    if (sign->count != fresh.count) {
        return false;
    }
    GitHunkList old = gsign_slot_list(sign);
    for (uint32_t i = 0; i < fresh.count; i += 1U) {
        if (old.items[i].start_line != fresh.items[i].start_line
            || old.items[i].line_count != fresh.items[i].line_count
            || old.items[i].kind != fresh.items[i].kind) {
            return false;
        }
    }
    return true;
}

/*
 * replaces the regions of a slot. nothing is touched and no redraw is requested when the new
 * regions equal the old ones.
 */
static ExecStatus store_hunks(GitSignSlot* sign, GitHunkList fresh, bool* out_changed) {
    if (same_hunks(sign, fresh)) {
        return STATUS_OK;
    }
    sign->hunks.len = 0;
    sign->count = 0;
    if (fresh.count > 0) {
        uint64_t bytes = (uint64_t)fresh.count * (uint64_t)sizeof(GitHunk);
        ExecStatus st = heap_buf_append(&sign->hunks, fresh.items, bytes);
        if (st != STATUS_OK) {
            return st;
        }
    }
    sign->count = fresh.count;
    *out_changed = true;
    return STATUS_OK;
}

/*
 * applies a finished child. a clean exit stores the parsed regions, any failure clears the
 * buffer's signs. the buffer may have been closed meanwhile, in which case the result is
 * dropped. parsing uses scratch memory that is released again before returning.
 */
static ExecStatus finish_refresh(Workspace* ws, Arena* scratch, bool* out_changed) {
    GitSigns* signs = &ws->gsigns;
    ProcExit exit_info = process_exit_status(signs->proc);
    uint32_t idx = signs->buffer;
    bool ok = exit_info.kind == PROC_EXIT_NORMAL && exit_info.value == 0 && !signs->overflow;
    GitHunkList fresh = { 0 };
    ExecStatus st = STATUS_OK;
    if (ok && slab_is_live(ws->buffers, idx)) {
        ArenaMark mark = arena_mark(scratch);
        st = git_diff_parse(scratch, slice_from_parts(signs->out.data, signs->out.len), &fresh);
        if (st == STATUS_OK) {
            st = store_hunks(&slot_by_index(ws, idx)->signs, fresh, out_changed);
        }
        arena_rewind(scratch, mark);
    } else if (slab_is_live(ws->buffers, idx)) {
        st = store_hunks(&slot_by_index(ws, idx)->signs, fresh, out_changed);
    }
    process_destroy(signs->proc);
    signs->proc = nullptr;
    signs->active = false;
    signs->out.len = 0;
    return st;
}

/*
 * moves a running refresh forward: gives up on a child that runs too long, drains its output,
 * and finishes it once it has exited.
 */
static ExecStatus poll_active(Workspace* ws, Arena* scratch, uint64_t now_ns, bool* out_changed) {
    GitSigns* signs = &ws->gsigns;
    if (now_ns > signs->started_ns && now_ns - signs->started_ns > GSIGNS_TIMEOUT_NS) {
        reset_active(signs);
        return STATUS_OK;
    }
    if (process_stream_fd(signs->proc, PROC_STDOUT) >= 0) {
        ExecStatus st = drain_stdout(signs);
        if (st != STATUS_OK || process_stream_fd(signs->proc, PROC_STDOUT) >= 0) {
            return st;
        }
    }
    if (!process_poll_exit(signs->proc)) {
        return STATUS_OK;
    }
    return finish_refresh(ws, scratch, out_changed);
}

/*
 * picks the first buffer whose refresh is due. a request seen for the first time only arms the
 * debounce delay. buffers without a file name have nothing to diff and are cleared at once.
 */
static bool next_due(Workspace* ws, uint64_t now_ns, uint32_t* out_idx) {
    for (uint32_t i = 1; i < slab_capacity(ws->buffers); i += 1U) {
        if (!slab_is_live(ws->buffers, i)) {
            continue;
        }
        BufferSlot* slot = slot_by_index(ws, i);
        GitSignSlot* sign = &slot->signs;
        if (!sign->stale) {
            continue;
        }
        if (slot->buf.file_path.len == 0) {
            sign->stale = false;
            continue;
        }
        if (sign->due_ns == 0) {
            sign->due_ns = now_ns + GSIGNS_DEBOUNCE_NS;
        }
        if (now_ns >= sign->due_ns) {
            *out_idx = i;
            return true;
        }
    }
    return false;
}

/*
 * invalidates old-coordinate results after a baseline change and requests fresh diffs for every
 * live buffer. a running child is stopped before it can publish signs from the previous setting.
 */
static void refresh_baseline(Workspace* ws, bool* out_changed) {
    GitSigns* signs = &ws->gsigns;
    GitSignBaseline baseline = ws->options.ui.git_sign_baseline;
    if (signs->baseline == baseline) {
        return;
    }
    reset_active(signs);
    signs->baseline = baseline;
    for (uint32_t buffer_index = 1; buffer_index < slab_capacity(ws->buffers); buffer_index += 1U) {
        if (!slab_is_live(ws->buffers, buffer_index)) {
            continue;
        }
        GitSignSlot* sign = &slot_by_index(ws, buffer_index)->signs;
        if (sign->count > 0) {
            sign->count = 0;
            sign->hunks.len = 0;
            *out_changed = true;
        }
        sign->stale = true;
        sign->due_ns = 0;
    }
}

[[nodiscard]] ExecStatus gsigns_service(
    Workspace* ws,
    Arena* scratch,
    uint64_t now_ns,
    bool* out_changed
) {
    assert(ws != nullptr);
    assert(scratch != nullptr);
    assert(out_changed != nullptr);
    *out_changed = false;
    if (!ws->options.ui.git_signs) {
        return STATUS_OK;
    }
    refresh_baseline(ws, out_changed);
    if (ws->gsigns.active) {
        return poll_active(ws, scratch, now_ns, out_changed);
    }
    uint32_t idx = 0;
    if (!next_due(ws, now_ns, &idx)) {
        return STATUS_OK;
    }
    return start_refresh(ws, idx, now_ns);
}

/* stops a refresh serving a buffer that is being removed. */
void gsigns_cancel_buffer(Workspace* ws, uint32_t buffer) {
    assert(ws != nullptr);
    if (ws->gsigns.active && ws->gsigns.buffer == buffer) {
        reset_active(&ws->gsigns);
    }
}

/* jumps to the next or previous changed hunk in the focused buffer. */
[[nodiscard]] ExecStatus gsigns_goto(Workspace* ws, bool forward) {
    assert(ws != nullptr);
    View* view = ws_focused_view(ws);
    const BufferSlot* slot = ws_buffer_const(ws, view->buffer);
    GitHunkList list = gsign_slot_list(&slot->signs);
    if (list.count == 0) {
        ws_set_message(ws, "no git changes");
        return STATUS_OK;
    }
    uint64_t line_idx = 0;
    uint64_t line_start = 0;
    uint64_t head = sel_set_primary(&view->sel).head;
    ExecStatus st = buffer_byte_to_line(&slot->buf, head, &line_idx, &line_start);
    if (st != STATUS_OK) {
        return st;
    }
    uint32_t line = u32_from_u64(min_u64(line_idx + 1U, UINT32_MAX));
    uint32_t pick = forward ? git_hunk_next(&list, line) : git_hunk_prev(&list, line);
    if (pick >= list.count) {
        ws_set_message(ws, forward ? "no next hunk" : "no previous hunk");
        return STATUS_OK;
    }
    uint64_t last_line = buffer_line_count(&slot->buf) - 1U;
    uint64_t target_line = min_u64((uint64_t)list.items[pick].start_line - 1U, last_line);
    uint64_t target = 0;
    st = buffer_line_start(&slot->buf, target_line, &target);
    if (st != STATUS_OK) {
        return st;
    }
    return lcmd_jump_buffer(ws, view->buffer, target);
}
