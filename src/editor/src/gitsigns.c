/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-28
 */
#include "gitsigns.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/proc.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp_cmd.h"
#include "workspace_internal.h"
#include "git/gitdiff.h"
#include "selection/selection.h"

#include <assert.h>

static constexpr u64 GSIGNS_DRAIN_CHUNK = 4096;
static constexpr u64 NS_PER_MS = 1000000ULL;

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
 * initializes a sign slot with no stored hunks and a pending first refresh.
 *
 * @param slot sign slot to initialize, must not be null.
 */
void gsign_slot_init(GitSignSlot* slot) {
    assert(slot != nullptr);

    *slot = (GitSignSlot){ .stale = true };
}

/**
 * releases the hunk list owned by a sign slot.
 *
 * @param slot sign slot to destroy, must not be null.
 */
void gsign_slot_destroy(GitSignSlot* slot) {
    assert(slot != nullptr);

    git_hunk_list_destroy(slot->hunks);
    slot->hunks = nullptr;
    slot->count = 0;
}

/**
 * marks a slot for a debounced refresh without discarding its last result.
 *
 * @param slot sign slot to mark stale, must not be null.
 */
void gsign_slot_mark_stale(GitSignSlot* slot) {
    assert(slot != nullptr);

    slot->stale = true;
}

/**
 * returns a read-only view of a slot's stored hunks.
 *
 * @param slot sign slot to inspect, must not be null.
 * @return borrowed hunk list pointer, or null when empty.
 */
[[nodiscard]] const GitHunkList* gsign_slot_list(const GitSignSlot* slot) {
    assert(slot != nullptr);

    return slot->hunks;
}

/**
 * initializes the single-child refresh controller and its output buffer.
 *
 * @param signs refresh controller to initialize, must not be null.
 */
void gsigns_init(GitSigns* signs) {
    assert(signs != nullptr);

    *signs = (GitSigns){ .proc = nullptr };
}

/**
 * terminates the running child, if any, and resets refresh state to idle.
 *
 * @param signs refresh controller to reset, must not be null.
 */
static void reset_active(GitSigns* signs) {
    if (signs->active) {
        process_terminate(signs->proc, PROC_TERM_GRACE_MS);
    }
    process_destroy(signs->proc);
    signs->proc = nullptr;
    signs->active = false;
    signs->overflow = false;
    byte_buffer_clear(signs->out);
}

/**
 * stops any running child and releases the refresh output buffer.
 *
 * @param signs refresh controller to destroy, must not be null.
 */
void gsigns_destroy(GitSigns* signs) {
    assert(signs != nullptr);

    reset_active(signs);
    byte_buffer_destroy(signs->out);
    signs->out = nullptr;
}

/**
 * reports whether the workspace has a child refresh in flight.
 *
 * @param workspace workspace to inspect, must not be null.
 * @return true when a child process is running.
 */
[[nodiscard]] bool gsigns_has_active(const Workspace* workspace) {
    assert(workspace != nullptr);

    return workspace->gsigns.active;
}

/**
 * writes the running child's stdout descriptor into the poll list when
 * capacity allows.
 *
 * @param workspace workspace to inspect, must not be null.
 * @param out destination poll entry array.
 * @param limit maximum number of entries to write.
 * @return number of poll entries written (zero or one).
 */
[[nodiscard]] u32 gsigns_poll_fds(const Workspace* workspace, PollEntry* out, u32 limit) {
    assert(workspace != nullptr);

    const GitSigns* signs = &workspace->gsigns;
    const i32 stdout_fd = process_stream_fd(signs->proc, PROC_STDOUT);
    if (!signs->active || limit == 0) {
        return 0;
    }
    if (stdout_fd < 0) {
        return 0;
    }
    out[0] = (PollEntry){
        .fd = stdout_fd,
        .events = PROC_POLL_IN,
        .revents = 0,
        .tag = static_cast(u32, PROC_STDOUT),
    };
    return 1;
}

/**
 * looks up a live buffer slot by its slab index.
 *
 * @param workspace workspace owning the buffer slab.
 * @param index live slab index.
 * @return mutable buffer slot pointer.
 */
[[nodiscard]] static BufferSlot* slot_by_index(Workspace* workspace, u32 index) {
    return session_buffer_mut(workspace->session, (BufferId){ .raw = index });
}

/**
 * looks up a live buffer slot by its slab index without mutation.
 *
 * @param workspace workspace owning the buffer slab.
 * @param index live slab index.
 * @return read-only buffer slot pointer.
 */
[[nodiscard]] static const BufferSlot* slot_by_index_const(const Workspace* workspace, u32 index) {
    return session_buffer_ref(workspace->session, (BufferId){ .raw = index });
}

/**
 * returns the nearest refresh deadline or the poll interval for an active child.
 *
 * @param workspace workspace to inspect, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @return timeout in milliseconds, or -1 when no refresh is pending.
 */
[[nodiscard]] i32 gsigns_poll_timeout_ms(const Workspace* workspace, u64 now_ns) {
    assert(workspace != nullptr);

    if (!workspace->options.ui.git_signs) {
        return -1;
    }
    if (workspace->gsigns.baseline != workspace->options.ui.git_sign_baseline) {
        return 0;
    }
    if (workspace->gsigns.active) {
        return GSIGNS_POLL_MS;
    }
    i32 best = -1;
    for (u32 index = 1; index < session_buffer_cap(workspace->session); index += 1U) {
        if (!session_buffer_live(workspace->session, index)) {
            continue;
        }
        const GitSignSlot* sign = &slot_by_index_const(workspace, index)->signs;
        if (!sign->stale) {
            continue;
        }
        i32 wait = 0;
        if (sign->due_ns > now_ns) {
            wait = i32_from_u64((sign->due_ns - now_ns + NS_PER_MS - 1U) / NS_PER_MS);
        }
        if (best < 0 || wait < best) {
            best = wait;
        }
    }
    return best;
}

/**
 * appends a null-terminated string to a growable byte buffer.
 *
 * @param out destination byte buffer.
 * @param text null-terminated text to append.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus append_cstr(ByteBuffer* out, const char* text) {
    return byte_buffer_append(out, slice_from_cstr(text));
}

/**
 * appends text as one single-quoted shell word, escaping embedded quotes.
 *
 * @param out destination byte buffer.
 * @param text raw text slice to quote.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus append_quoted(ByteBuffer* out, ByteSlice text) {
    ExecStatus status = append_cstr(out, "'");
    for (u64 index = 0; status == STATUS_OK && index < text.len; index += 1U) {
        if (text.ptr[index] == '\'') {
            status = append_cstr(out, "'\\''");
        } else {
            status = byte_buffer_append(out, slice_from_parts(&text.ptr[index], 1));
        }
    }
    if (status == STATUS_OK) {
        status = append_cstr(out, "'");
    }
    return status;
}

/**
 * splits a path into the directory git should run in and the base file name.
 *
 * @param path full or relative file path.
 * @param folder destination for the directory slice.
 * @param name destination for the base file name slice.
 */
static void split_path(ByteSlice path, ByteSlice* folder, ByteSlice* name) {
    u64 cut = path.len;
    while (cut > 0 && path.ptr[cut - 1U] != '/') {
        cut -= 1U;
    }
    *name = slice_drop(path, cut);
    if (cut == 0) {
        *folder = slice_from_cstr(".");
    } else if (cut == 1U) {
        *folder = slice_from_cstr("/");
    } else {
        *folder = slice_take(path, cut - 1U);
    }
}

/**
 * builds the shell command for diffing one file with optional locks disabled
 * and stderr silenced so missing git remains quiet.
 *
 * @param command destination buffer receiving the shell command.
 * @param path file path to diff.
 * @param baseline comparison baseline for git diff.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus build_command(
    ByteBuffer* command,
    ByteSlice path,
    GitSignBaseline baseline
) {
    ByteSlice folder = slice_empty();
    ByteSlice name = slice_empty();
    split_path(path, &folder, &name);
    ExecStatus status = append_cstr(command, "exec 2>/dev/null; GIT_OPTIONAL_LOCKS=0 git -C ");
    if (status == STATUS_OK) {
        status = append_quoted(command, folder);
    }
    if (status == STATUS_OK) {
        status = append_cstr(command, " diff --no-ext-diff --no-color -U0");
    }
    if (status == STATUS_OK && baseline == GIT_SIGN_BASELINE_HEAD) {
        status = append_cstr(command, " HEAD");
    }
    if (status == STATUS_OK) {
        status = append_cstr(command, " -- ");
    }
    if (status == STATUS_OK) {
        status = append_quoted(command, name);
    }
    return status;
}

/**
 * spawns the diff child for one buffer and clears its stale mark. spawn
 * failures other than out-of-memory leave the buffer without signs.
 *
 * @param workspace workspace owning the buffer and refresh controller.
 * @param index slab index of the buffer to refresh.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus start_refresh(Workspace* workspace, u32 index, u64 now_ns) {
    BufferSlot* slot = slot_by_index(workspace, index);
    const ByteSlice path = buffer_file_path(slot->buf);
    GitSigns* signs = &workspace->gsigns;
    const GitSignBaseline baseline = workspace->options.ui.git_sign_baseline;
    ByteBuffer* command = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &command);
    if (status == STATUS_OK) {
        status = build_command(command, path, baseline);
    }
    if (status == STATUS_OK) {
        status = process_spawn(workspace->allocator, byte_buffer_slice(command), &signs->proc);
    }
    byte_buffer_destroy(command);
    slot->signs.stale = false;
    slot->signs.due_ns = 0;
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    if (status != STATUS_OK) {
        signs->proc = nullptr;
        git_hunk_list_destroy(slot->signs.hunks);
        slot->signs.hunks = nullptr;
        slot->signs.count = 0;
        return STATUS_OK;
    }
    process_close_stream(signs->proc, PROC_STDIN);
    process_close_stream(signs->proc, PROC_STDERR);
    signs->active = true;
    signs->overflow = false;
    signs->buffer = index;
    signs->started_ns = now_ns;
    signs->baseline = baseline;
    byte_buffer_clear(signs->out);
    return STATUS_OK;
}

/**
 * drains available bytes from the child stdout without blocking, flagging
 * overflow once output exceeds the cap.
 *
 * @param signs refresh controller owning the running child.
 * @param allocator allocator used when creating the output buffer.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus drain_stdout(GitSigns* signs, Allocator allocator) {
    u8 chunk[GSIGNS_DRAIN_CHUNK];
    for (;;) {
        const ProcIo io = process_read(signs->proc, PROC_STDOUT, chunk, sizeof(chunk));
        switch (io.status) {
        case PROC_IO_OK:
            if (byte_buffer_length(signs->out) + io.count > GSIGNS_OUT_CAP) {
                signs->overflow = true;
            } else {
                TRY(ensure_buf(&signs->out, allocator));
                const ExecStatus status =
                    byte_buffer_append(signs->out, slice_from_parts(chunk, io.count));
                if (status != STATUS_OK) {
                    return status;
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

/**
 * reports whether two hunk descriptors cover the same lines and change kind.
 *
 * @param left first hunk descriptor.
 * @param right second hunk descriptor.
 * @return true when all fields match.
 */
[[nodiscard]] static bool hunk_eq(GitHunk left, GitHunk right) {
    if (left.start_line != right.start_line || left.line_count != right.line_count) {
        return false;
    }
    return left.kind == right.kind;
}

/**
 * reports whether a slot already holds the same hunk regions as fresh.
 *
 * @param sign existing sign slot.
 * @param fresh newly parsed hunk list, may be null.
 * @return true when counts and every hunk entry match.
 */
[[nodiscard]] static bool same_hunks(const GitSignSlot* sign, const GitHunkList* fresh) {
    const u32 fresh_count = git_hunk_list_count(fresh);
    if (sign->count != fresh_count) {
        return false;
    }
    const GitHunkList* previous = gsign_slot_list(sign);
    for (u32 index = 0; index < fresh_count; index += 1U) {
        if (!hunk_eq(git_hunk_list_at(previous, index), git_hunk_list_at(fresh, index))) {
            return false;
        }
    }
    return true;
}

/**
 * replaces a slot's hunk list, taking ownership of fresh and marking changed
 * only when the new regions differ from the existing ones.
 *
 * @param sign target sign slot.
 * @param fresh newly parsed hunk list transferred to the slot, may be null.
 * @param out_changed set true when the slot contents changed.
 */
static void store_hunks(GitSignSlot* sign, GitHunkList* fresh, bool* out_changed) {
    if (same_hunks(sign, fresh)) {
        git_hunk_list_destroy(fresh);
        return;
    }
    git_hunk_list_destroy(sign->hunks);
    sign->hunks = fresh;
    sign->count = git_hunk_list_count(fresh);
    *out_changed = true;
}

/**
 * finishes an exited child process, storing parsed hunks on clean exit or
 * clearing signs on failure when the buffer is still live.
 *
 * @param workspace workspace owning buffers and refresh controller.
 * @param out_changed set true when stored hunks changed.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus finish_refresh(Workspace* workspace, bool* out_changed) {
    GitSigns* signs = &workspace->gsigns;
    const ProcExit exit_info = process_exit_status(signs->proc);
    const u32 index = signs->buffer;
    const bool exited_ok = exit_info.kind == PROC_EXIT_NORMAL && exit_info.value == 0;
    const bool valid = exited_ok && !signs->overflow;
    GitHunkList* fresh = nullptr;
    ExecStatus status = STATUS_OK;
    if (valid && session_buffer_live(workspace->session, index)) {
        status = git_diff_parse(workspace->allocator, byte_buffer_slice(signs->out), &fresh);
        if (status == STATUS_OK) {
            store_hunks(&slot_by_index(workspace, index)->signs, fresh, out_changed);
        }
    } else if (session_buffer_live(workspace->session, index)) {
        store_hunks(&slot_by_index(workspace, index)->signs, nullptr, out_changed);
    }
    process_destroy(signs->proc);
    signs->proc = nullptr;
    signs->active = false;
    byte_buffer_clear(signs->out);
    return status;
}

/**
 * advances an active refresh: terminates timed-out children, drains stdout,
 * and finalizes once the child exits.
 *
 * @param workspace workspace owning the refresh controller.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param out_changed set true when stored hunks changed.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus poll_active(Workspace* workspace, u64 now_ns, bool* out_changed) {
    GitSigns* signs = &workspace->gsigns;
    if (now_ns > signs->started_ns && now_ns - signs->started_ns > GSIGNS_TIMEOUT_NS) {
        reset_active(signs);
        return STATUS_OK;
    }
    if (process_stream_fd(signs->proc, PROC_STDOUT) >= 0) {
        const ExecStatus status = drain_stdout(signs, workspace->allocator);
        if (status != STATUS_OK || process_stream_fd(signs->proc, PROC_STDOUT) >= 0) {
            return status;
        }
    }
    if (!process_poll_exit(signs->proc)) {
        return STATUS_OK;
    }
    return finish_refresh(workspace, out_changed);
}

/**
 * selects the first buffer whose debounced refresh deadline has elapsed,
 * arming due_ns when first observed and clearing unnamed buffers immediately.
 *
 * @param workspace workspace owning the buffer slab.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param out_index destination for the selected slab index.
 * @return true when a buffer is ready to refresh.
 */
[[nodiscard]] static bool next_due(Workspace* workspace, u64 now_ns, u32* out_index) {
    for (u32 index = 1; index < session_buffer_cap(workspace->session); index += 1U) {
        if (!session_buffer_live(workspace->session, index)) {
            continue;
        }
        BufferSlot* slot = slot_by_index(workspace, index);
        GitSignSlot* sign = &slot->signs;
        if (!sign->stale) {
            continue;
        }
        if (buffer_file_path(slot->buf).len == 0) {
            sign->stale = false;
            continue;
        }
        if (sign->due_ns == 0) {
            sign->due_ns = now_ns + GSIGNS_DEBOUNCE_NS;
        }
        if (now_ns >= sign->due_ns) {
            *out_index = index;
            return true;
        }
    }
    return false;
}

/**
 * clears stale-coordinate hunks and cancels any active child when the git
 * sign baseline option changes, queuing fresh diffs for all live buffers.
 *
 * @param workspace workspace owning buffers and options.
 * @param out_changed set true when any visible hunk list was cleared.
 */
static void refresh_baseline(Workspace* workspace, bool* out_changed) {
    GitSigns* signs = &workspace->gsigns;
    const GitSignBaseline baseline = workspace->options.ui.git_sign_baseline;
    if (signs->baseline == baseline) {
        return;
    }
    reset_active(signs);
    signs->baseline = baseline;
    for (u32 index = 1; index < session_buffer_cap(workspace->session); index += 1U) {
        if (!session_buffer_live(workspace->session, index)) {
            continue;
        }
        GitSignSlot* sign = &slot_by_index(workspace, index)->signs;
        if (sign->count > 0) {
            git_hunk_list_destroy(sign->hunks);
            sign->hunks = nullptr;
            sign->count = 0;
            *out_changed = true;
        }
        sign->stale = true;
        sign->due_ns = 0;
    }
}

/**
 * advances git sign refresh without blocking: drains the running child, stores
 * parsed hunks when successful, and starts the next due refresh.
 *
 * @param workspace workspace owning buffers and refresh state, must not be null.
 * @param scratch temporary arena, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param out_changed set true when stored hunks changed and redraw is needed.
 * @return success or out-of-memory.
 */
[[nodiscard]] ExecStatus gsigns_service(
    Workspace* workspace,
    Arena* scratch,
    u64 now_ns,
    bool* out_changed
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    assert(out_changed != nullptr);
    static_cast(void, scratch);

    *out_changed = false;
    if (!workspace->options.ui.git_signs) {
        return STATUS_OK;
    }
    refresh_baseline(workspace, out_changed);
    if (workspace->gsigns.active) {
        return poll_active(workspace, now_ns, out_changed);
    }
    u32 index = 0;
    if (!next_due(workspace, now_ns, &index)) {
        return STATUS_OK;
    }
    return start_refresh(workspace, index, now_ns);
}

/**
 * cancels the active refresh if it targets the given raw buffer id.
 *
 * @param workspace workspace to inspect, must not be null.
 * @param buffer raw buffer identifier being closed.
 */
void gsigns_cancel_buffer(Workspace* workspace, u32 buffer) {
    assert(workspace != nullptr);

    if (workspace->gsigns.active && workspace->gsigns.buffer == buffer) {
        reset_active(&workspace->gsigns);
    }
}

/**
 * moves the primary cursor to the start of the next or previous hunk in the
 * focused buffer and records the origin in the jump list.
 *
 * @param workspace active workspace, must not be null.
 * @param forward true to jump to the next hunk, false for the previous hunk.
 * @return success or a buffer/jump error.
 */
[[nodiscard]] ExecStatus gsigns_goto(Workspace* workspace, bool forward) {
    assert(workspace != nullptr);

    View* view = ws_focused_view(workspace);
    const BufferSlot* slot = ws_buffer_const(workspace, view->buffer);
    const GitHunkList* list = gsign_slot_list(&slot->signs);
    const u32 count = git_hunk_list_count(list);
    if (count == 0) {
        ws_set_message(workspace, "no git changes");
        return STATUS_OK;
    }
    u64 line_idx = 0;
    u64 line_start = 0;
    const u64 head = sel_set_primary(view->sel).head;
    ExecStatus status = buffer_line_at(slot->buf, head, &line_idx, &line_start);
    if (status != STATUS_OK) {
        return status;
    }
    const u32 line = u32_from_u64(min_u64(line_idx + 1U, UINT32_MAX));
    u32 pick = 0;
    const char* empty_msg = "no previous hunk";
    if (forward) {
        pick = git_hunk_next(list, line);
        empty_msg = "no next hunk";
    } else {
        pick = git_hunk_prev(list, line);
    }
    if (pick >= count) {
        ws_set_message(workspace, empty_msg);
        return STATUS_OK;
    }
    const u64 last_line = buffer_line_count(slot->buf) - 1U;
    const u64 hunk_line = static_cast(u64, git_hunk_list_at(list, pick).start_line) - 1U;
    const u64 target_line = min_u64(hunk_line, last_line);
    u64 target = 0;
    status = buffer_line_start(slot->buf, target_line, &target);
    if (status != STATUS_OK) {
        return status;
    }
    return lcmd_jump_buffer(workspace, view->buffer, target);
}
