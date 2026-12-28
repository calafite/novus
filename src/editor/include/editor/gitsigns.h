/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/proc.h"
#include "core/types.h"
#include "git/gitdiff.h"
#include "ui/ui_options.h"

typedef struct Workspace Workspace;

constexpr u32 GSIGNS_POLL_CAP = 1;
constexpr i32 GSIGNS_POLL_MS = 50;
constexpr u64 GSIGNS_DEBOUNCE_NS = 150ULL * 1000000ULL;
constexpr u64 GSIGNS_TIMEOUT_NS = 5ULL * 1000000000ULL;
constexpr u64 GSIGNS_OUT_CAP = 1ULL << 20;

/**
 * diff signs of one buffer stored as a flat hunk list. stale marks buffers
 * whose file may have changed or just gained focus; due_ns holds the earliest
 * start time so bursts of saves and focus switches coalesce into one run.
 */
typedef struct {
    GitHunkList* hunks;
    u32 count;
    bool stale;
    u64 due_ns;
} GitSignSlot;

/**
 * single in-flight git diff refresh. at most one child runs at a time,
 * collecting output up to a fixed cap and recording overflow to discard
 * oversized results. baseline records the option used so changes invalidate
 * in-flight runs.
 */
typedef struct {
    bool active;
    bool overflow;
    u32 buffer;
    u64 started_ns;
    GitSignBaseline baseline;
    ChildProcess* proc;
    ByteBuffer* out;
} GitSigns;

/**
 * initializes a sign slot with no stored hunks and a pending first refresh.
 *
 * @param slot sign slot to initialize, must not be null.
 */
void gsign_slot_init(GitSignSlot* slot);

/**
 * releases the hunk list owned by a sign slot.
 *
 * @param slot sign slot to destroy, must not be null.
 */
void gsign_slot_destroy(GitSignSlot* slot);

/**
 * requests a fresh diff; repeated calls before it starts coalesce into one.
 *
 * @param slot sign slot to mark stale, must not be null.
 */
void gsign_slot_mark_stale(GitSignSlot* slot);

/**
 * returns a read-only view of the hunks owned by a sign slot.
 *
 * @param slot sign slot to inspect, must not be null.
 * @return borrowed hunk list pointer, or null when empty.
 */
[[nodiscard]] const GitHunkList* gsign_slot_list(const GitSignSlot* slot);

/**
 * initializes the refresh controller with no running child process.
 *
 * @param signs refresh controller to initialize, must not be null.
 */
void gsigns_init(GitSigns* signs);

/**
 * stops any running child process and releases the refresh output buffer.
 *
 * @param signs refresh controller to destroy, must not be null.
 */
void gsigns_destroy(GitSigns* signs);

/**
 * reports whether a git refresh child process is currently active.
 *
 * @param workspace workspace to inspect, must not be null.
 * @return true when a child process is running.
 */
[[nodiscard]] bool gsigns_has_active(const Workspace* workspace);

/**
 * populates the poll entry for the active child stdout descriptor.
 *
 * @param workspace workspace to inspect, must not be null.
 * @param out destination poll entry array.
 * @param limit maximum number of entries to write.
 * @return number of poll entries written (zero or one).
 */
[[nodiscard]] u32 gsigns_poll_fds(const Workspace* workspace, PollEntry* out, u32 limit);

/**
 * returns how many milliseconds the poll loop may sleep before git signs
 * has work, or negative one when idle.
 *
 * @param workspace workspace to inspect, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @return timeout in milliseconds, or -1 when no refresh is pending.
 */
[[nodiscard]] i32 gsigns_poll_timeout_ms(const Workspace* workspace, u64 now_ns);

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
);

/**
 * cancels the active refresh if it targets the given raw buffer id.
 *
 * @param workspace workspace to inspect, must not be null.
 * @param buffer raw buffer identifier being closed.
 */
void gsigns_cancel_buffer(Workspace* workspace, u32 buffer);

/**
 * moves the primary cursor to the start of the next or previous hunk in the
 * focused buffer and records the origin in the jump list.
 *
 * @param workspace active workspace, must not be null.
 * @param forward true to jump to the next hunk, false for the previous hunk.
 * @return success or a buffer/jump error.
 */
[[nodiscard]] ExecStatus gsigns_goto(Workspace* workspace, bool forward);
