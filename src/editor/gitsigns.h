/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/types.h"
#include "git/gitdiff.h"
#include "ui/ui_options.h"

#include <stdint.h>

typedef struct Workspace Workspace;

constexpr uint32_t GSIGNS_POLL_CAP = 1;
constexpr int32_t GSIGNS_POLL_MS = 50;
constexpr uint64_t GSIGNS_DEBOUNCE_NS = 150ULL * 1000000ULL;
constexpr uint64_t GSIGNS_TIMEOUT_NS = 5ULL * 1000000000ULL;
constexpr uint64_t GSIGNS_OUT_CAP = 1ULL << 20;

/*
 * the diff signs of one buffer: the regions found by the last finished diff, stored as a flat
 * array. a buffer is stale when its file may have changed on disk or the buffer just gained
 * focus, so a fresh diff is wanted. the due time says when that diff may start; it stays zero
 * until the service has seen the request, which lets a burst of saves and focus changes
 * collapse into one run.
 */
typedef struct {
    GitHunkList* hunks;
    uint32_t count;
    bool stale;
    uint64_t due_ns;
} GitSignSlot;

/*
 * the single refresh in flight. at most one git child runs at a time. it remembers which
 * buffer it serves, collects the child's output up to a fixed cap, and notes when the output
 * was longer than the cap, which discards the result. the baseline records the option used by the
 * last refresh so a change can invalidate an in-flight child and request fresh results.
 */
typedef struct {
    bool active;
    bool overflow;
    uint32_t buffer;
    uint64_t started_ns;
    GitSignBaseline baseline;
    ChildProcess* proc;
    HeapBuf out;
} GitSigns;

/* prepares a slot with no signs that asks for a first diff. */
void gsign_slot_init(GitSignSlot* slot);

/* releases the storage of a slot. */
void gsign_slot_destroy(GitSignSlot* slot);

/* asks for a fresh diff. repeated requests before it starts coalesce into one. */
void gsign_slot_mark_stale(GitSignSlot* slot);

/* views the regions of a slot as a read-only list whose storage stays owned by the slot. */
const GitHunkList* gsign_slot_list(const GitSignSlot* slot);

/* prepares the refresh state with no child running. */
void gsigns_init(GitSigns* signs);

/* stops any running child and releases the refresh state. */
void gsigns_destroy(GitSigns* signs);

/* tells whether a git child is running. */
bool gsigns_has_active(const Workspace* ws);

/* lists the descriptor the poll loop should watch while a child runs. returns how many. */
uint32_t gsigns_poll_fds(const Workspace* ws, PollEntry* out, uint32_t cap);

/*
 * returns how many milliseconds the loop may sleep before the service has work, or -1 when it
 * has none. a running child asks for short naps so its exit is noticed promptly.
 */
int32_t gsigns_poll_timeout_ms(const Workspace* ws, uint64_t now_ns);

/*
 * advances the refresh without ever blocking. it drains the running child, stores the regions
 * in the buffer when the child succeeded, and starts the next due refresh. a missing
 * repository, a missing git program or a failing command leaves the buffer without signs and
 * reports nothing. the changed flag is set when a buffer's regions changed and the screen needs
 * a redraw. the only failure is running out of memory.
 */
[[nodiscard]] ExecStatus gsigns_service(
    Workspace* ws,
    Arena* scratch,
    uint64_t now_ns,
    bool* out_changed
);

/* drops the running refresh when it serves the buffer with the given raw id. */
void gsigns_cancel_buffer(Workspace* ws, uint32_t buffer);

/*
 * moves the primary cursor to the start of the next or previous region of the focused buffer
 * and records the old place in the jump list. shows a message when there is nowhere to go.
 */
[[nodiscard]] ExecStatus gsigns_goto(Workspace* ws, bool forward);
