#pragma once

#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/job.h"
#include "editor/workspace.h"

#include <stdint.h>

constexpr uint32_t FILTER_JOBS_MAX = 128;
constexpr uint32_t FILTER_STDERR_CAP = 4096;
constexpr uint64_t FILTER_OUTPUT_CAP = 512ULL * 1024ULL * 1024ULL;
constexpr int32_t FILTER_REAP_POLL_MS = 5;

static_assert(3U * FILTER_JOBS_MAX <= PROC_POLL_MAX - 2U);

/*
 * Shell filters over the selections of the focused view, run as child processes driven by the
 * host's poll loop. PIPE sends each selection's bytes to `/bin/sh -c command` and replaces the
 * selection by its stdout. INSERT_OUTPUT and APPEND_OUTPUT run the command once per selection
 * with empty stdin and insert its stdout before the selection's start, respectively after its
 * end, leaving the selection's own bytes alone. The inserted or replacing text becomes the new
 * selection of the issuing view.
 *
 * The filter batch is independent of the user Job slot: it is I/O bound, so it never competes
 * for the step budget and a search or :s may run while it does. Only one batch exists at a
 * time; starting another while it runs reports a message instead.
 *
 * Every child of a batch must exit with status zero. The first failure (non-zero status, a
 * signal, a spawn error, or output beyond FILTER_OUTPUT_CAP) kills the rest, discards the whole
 * batch and shows the failing child's first stderr line. When all succeeded, the outputs are
 * applied to the remapped targets as one undo group, as soon as no insert group is open on the
 * buffer. Targets whose text was deleted entirely are dropped and counted in the final message.
 */
[[nodiscard]] ExecStatus filter_prompt_open(Workspace* ws, PromptKind kind);
[[nodiscard]] ExecStatus filter_prompt_confirm(Workspace* ws);

/* Starts a batch over the focused view's selections. */
[[nodiscard]] ExecStatus filter_start(Workspace* ws, FilterKind kind, ByteSlice command);

/*
 * Formats the whole focused buffer through `/bin/sh -c command`: the text goes to stdin and
 * stdout replaces it, as the smallest edit that changes it, when the child exits with zero and
 * the buffer did not change meanwhile. *out_started is false (with STATUS_OK) when nothing was
 * started: no command, a filter already running, an empty buffer or an open insert group.
 * config_format_done reports the end of the run.
 */
[[nodiscard]] ExecStatus filter_start_format(Workspace* ws, ByteSlice command, bool* out_started);

/* Kills and reaps every child and discards the batch. */
void filter_cancel(Workspace* ws);
void filter_cancel_buffer(Workspace* ws, BufferId buffer);
void filter_view_gone(Workspace* ws, ViewId view);
void filter_destroy(Workspace* ws);

[[nodiscard]] ExecStatus filter_remap_changes(
    Workspace* ws,
    BufferId buffer,
    const ChangeSet* changes
);
[[nodiscard]] ExecStatus filter_remap_steps(
    Workspace* ws,
    BufferId buffer,
    const UndoStep* steps,
    uint64_t count
);

/* Targets settled (finished or dropped) and the total, for the status bar. */
void filter_progress(const Workspace* ws, uint64_t* out_done, uint64_t* out_total);

/*
 * Poll integration, called once per host loop iteration while editor_has_filter holds.
 * editor_poll_fds lists the descriptors worth waiting on (at most cap entries; tags route a
 * ready entry back to its stream), editor_poll_timeout_ms is how long the host may sleep (-1
 * for as long as it likes), and editor_handle_poll services ready descriptors, reaps exited
 * children, starts queued targets and applies a finished batch. The entries passed to
 * editor_handle_poll may be stale (the batch may have been cancelled since they were polled):
 * stale ones are ignored. *out_changed tells the host the visible state changed.
 */
bool editor_has_filter(const Workspace* ws);
uint32_t editor_poll_fds(const Workspace* ws, PollEntry* out, uint32_t cap);
int32_t editor_poll_timeout_ms(const Workspace* ws);
[[nodiscard]] ExecStatus editor_handle_poll(
    Workspace* ws,
    const PollEntry* ready,
    uint32_t count,
    bool* out_changed
);
