/*
 * author: Walter Linhares
 * created: 2026-09-26
 * modified: 2026-12-27
 */
#include "editor/app.h"

#include "config/config.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/clock.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/scheduler.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/config_bridge.h"
#include "editor/editor.h"
#include "editor/filter.h"
#include "editor/gitsigns.h"
#include "editor/grammar_install.h"
#include "editor/job.h"
#include "editor/relex.h"
#include "editor/render.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "term/grid.h"
#include "term/input.h"
#include "term/layout.h"
#include "term/tty.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t FRAME_ARENA_BLOCK = 1ULL << 20;
constexpr uint64_t NS_PER_MS = 1000000ULL;
constexpr uint64_t ESC_TIMEOUT_NS = 30ULL * NS_PER_MS;
constexpr uint16_t INITIAL_ROWS = 24;
constexpr uint16_t INITIAL_COLS = 80;
constexpr uint32_t FILTER_POLL_CAP = 3U * FILTER_JOBS_MAX;
constexpr uint32_t APP_POLL_CAP = FILTER_POLL_CAP + LSP_POLL_CAP + GINST_POLL_CAP + GSIGNS_POLL_CAP;

static_assert(APP_POLL_CAP <= PROC_POLL_MAX - 2U, "filter and lsp descriptors must fit one poll");

/**
 * tracks startup progress so teardown releases acquired resources in reverse order.
 */
typedef enum {
    INIT_NONE = 0,
    INIT_BASE,
    INIT_EDITOR,
    INIT_TTY,
    INIT_COMPOSER,
} InitStage;

typedef struct {
    Arena* frame;
    Workspace ws;
    TtySession* tty;
    InputParser* parser;
    ScreenComposer* comp;
    ByteBuffer* ansi;
    TaskScheduler* sched;
    uint64_t esc_deadline_ns;
} App;

/**
 * drains all queued input events and dispatches them to the editor until the
 * parser buffer is empty or quit is requested. arms or clears the escape key
 * deadline depending on whether an incomplete escape prefix remains.
 *
 * @param app active application state, must not be null.
 * @return success on completion, or the first parser or editor dispatch error.
 */
[[nodiscard]] static ExecStatus drain_events(App* app) {
    assert(app != nullptr);

    while (true) {
        InputEvent event = { 0 };
        bool has_event = false;
        ExecStatus status = input_parser_next(app->parser, &event, &has_event);
        if (status != STATUS_OK) {
            return status;
        }
        if (!has_event) {
            break;
        }
        status = editor_handle_event(&app->ws, &event, fs_monotonic_ns(), app->frame);
        if (status != STATUS_OK) {
            return status;
        }
        if (app->ws.quit_requested) {
            return STATUS_OK;
        }
    }

    const bool pending_escape = input_parser_has_pending_esc(app->parser);
    if (!pending_escape) {
        app->esc_deadline_ns = 0;
        return STATUS_OK;
    }
    if (app->esc_deadline_ns == 0) {
        app->esc_deadline_ns = fs_monotonic_ns() + ESC_TIMEOUT_NS;
    }
    return STATUS_OK;
}

/**
 * dispatches a pending standalone escape key once its disambiguation deadline
 * has elapsed. returns immediately when no escape deadline is active or the
 * deadline has not yet passed.
 *
 * @param app active application state, must not be null.
 * @return success if nothing was due or dispatch succeeded, otherwise an error.
 */
[[nodiscard]] static ExecStatus flush_pending_esc(App* app) {
    assert(app != nullptr);

    if (app->esc_deadline_ns == 0) {
        return STATUS_OK;
    }
    const uint64_t now_ns = fs_monotonic_ns();
    const bool deadline_reached = now_ns >= app->esc_deadline_ns;
    if (!deadline_reached) {
        return STATUS_OK;
    }

    app->esc_deadline_ns = 0;
    InputEvent event = { 0 };
    bool has_event = false;
    const ExecStatus status = input_parser_flush_esc_timeout(app->parser, &event, &has_event);
    if (status != STATUS_OK || !has_event) {
        return status;
    }
    return editor_handle_event(&app->ws, &event, now_ns, app->frame);
}

/**
 * selects the shorter of two poll timeouts in milliseconds. negative values
 * represent an unbounded wait and lose to any finite timeout.
 *
 * @param first_ms first candidate timeout in milliseconds, or negative for unbounded.
 * @param second_ms second candidate timeout in milliseconds, or negative for unbounded.
 * @return the earlier timeout in milliseconds, or negative if both are unbounded.
 */
static int32_t earliest_timeout(int32_t first_ms, int32_t second_ms) {
    if (first_ms < 0) {
        return second_ms;
    }
    if (second_ms < 0) {
        return first_ms;
    }
    return first_ms < second_ms ? first_ms : second_ms;
}

/**
 * reports whether the status clock is currently shown in the interface.
 *
 * @param workspace workspace to inspect, must not be null.
 * @return true when both the clock and powerline bar are enabled.
 */
static bool clock_visible(const Workspace* workspace) {
    assert(workspace != nullptr);

    return workspace->options.ui.clock && workspace->options.ui.powerline;
}

/**
 * refreshes the cached local minute for the status clock when visible. leaves
 * the cached value unchanged if reading the local clock fails.
 *
 * @param workspace workspace whose cached minute may change, must not be null.
 * @return true if the visible minute changed and a redraw is required.
 */
static bool refresh_clock(Workspace* workspace) {
    assert(workspace != nullptr);

    if (!clock_visible(workspace)) {
        return false;
    }
    uint16_t minute = 0;
    const ExecStatus clock_status = clock_local_minute_of_day(&minute);
    if (clock_status != STATUS_OK) {
        return false;
    }
    const int32_t current_minute = (int32_t)minute;
    if (current_minute == workspace->clock_minute) {
        return false;
    }
    workspace->clock_minute = current_minute;
    return true;
}

/**
 * computes the next poll wait duration in milliseconds across all active
 * subsystems, background tasks, idle timers, the status clock, and any pending
 * escape deadline. returns zero immediately when cooperative work is queued.
 *
 * @param app active application state, must not be null.
 * @return wait duration in milliseconds, or negative for an unbounded wait.
 */
static int32_t poll_timeout_ms(const App* app) {
    assert(app != nullptr);

    const bool immediate_work = scheduler_has_active(app->sched) || editor_has_jobs(&app->ws)
                                || editor_has_syntax_work(&app->ws);
    if (immediate_work) {
        return 0;
    }

    const uint64_t now_ns = fs_monotonic_ns();
    int32_t timeout_ms = editor_poll_timeout_ms(&app->ws);
    timeout_ms = earliest_timeout(timeout_ms, lsp_poll_timeout_ms(&app->ws.lsp));
    timeout_ms = earliest_timeout(timeout_ms, ginst_poll_timeout_ms(&app->ws));
    timeout_ms = earliest_timeout(timeout_ms, gsigns_poll_timeout_ms(&app->ws, now_ns));
    timeout_ms = earliest_timeout(
        timeout_ms, config_format_timeout_ms(config_bridge_port_const(&app->ws), now_ns)
    );
    if (clock_visible(&app->ws)) {
        const int32_t clock_ms = i32_from_u64(clock_ms_until_next_minute());
        timeout_ms = earliest_timeout(timeout_ms, clock_ms);
    }

    const int32_t idle_ms = earliest_timeout(editor_idle_timeout_ms(&app->ws, now_ns), timeout_ms);
    if (app->esc_deadline_ns == 0) {
        return idle_ms;
    }

    int32_t escape_ms = 0;
    if (now_ns < app->esc_deadline_ns) {
        const uint64_t remaining_ns = app->esc_deadline_ns - now_ns;
        const uint64_t rounded_ms = (remaining_ns + (NS_PER_MS - 1ULL)) / NS_PER_MS;
        escape_ms = i32_from_u64(rounded_ms);
    }
    return earliest_timeout(idle_ms, escape_ms);
}

/**
 * writes queued raw terminal output from the workspace and clears the buffer
 * regardless of write outcome.
 *
 * @param app active application state, must not be null.
 * @return success when nothing was queued or the write completed, else an error.
 */
[[nodiscard]] static ExecStatus flush_editor_output(App* app) {
    assert(app != nullptr);

    const ByteSlice output = ws_output(&app->ws);
    if (output.len == 0) {
        return STATUS_OK;
    }
    const ExecStatus status = tty_write_all(app->tty, output);
    ws_clear_output(&app->ws);
    return status;
}

/**
 * flushes pending raw workspace output, renders the workspace into the back
 * screen buffer, encodes terminal escape sequences, and writes the frame.
 *
 * @param app active application state, must not be null.
 * @return success when the frame is written, or the first render or write error.
 */
[[nodiscard]] static ExecStatus render_frame(App* app) {
    assert(app != nullptr);

    ExecStatus status = flush_editor_output(app);
    if (status != STATUS_OK) {
        return status;
    }
    composer_begin_frame(app->comp);
    RenderCursor cursor = { 0 };
    status = render_workspace(&app->ws, composer_back(app->comp), app->frame, &cursor);
    if (status != STATUS_OK) {
        return status;
    }
    CursorSpec spec = {
        .row = cursor.row,
        .column = cursor.col,
        .shape = render_cursor_shape(&app->ws),
        .visible = cursor.visible,
    };
    status = composer_flush(app->comp, spec, app->ansi);
    if (status != STATUS_OK) {
        return status;
    }
    return tty_write_all(app->tty, byte_buffer_slice(app->ansi));
}

/**
 * propagates the current terminal dimensions to both the workspace layout and
 * the screen composer.
 *
 * @param app active application state, must not be null.
 * @return success on resize, or a composer allocation error.
 */
[[nodiscard]] static ExecStatus apply_resize(App* app) {
    assert(app != nullptr);

    ws_resize(&app->ws, tty_rows(app->tty), tty_cols(app->tty));
    return composer_resize(app->comp, tty_rows(app->tty), tty_cols(app->tty));
}

/**
 * synchronizes terminal mouse mode, refreshes the clock, renders a frame when
 * dirty, and ticks active language servers after presentation.
 *
 * @param app active application state, must not be null.
 * @param needs_render dirty flag cleared on render and set on clock change.
 * @return success on completion, or the first terminal, render, or server error.
 */
[[nodiscard]] static ExecStatus present_frame(App* app, bool* needs_render) {
    assert(app != nullptr);
    assert(needs_render != nullptr);

    ExecStatus status = tty_set_mouse(app->tty, app->ws.options.ui.mouse);
    if (status != STATUS_OK) {
        return status;
    }

    const bool clock_changed = refresh_clock(&app->ws);
    if (clock_changed) {
        *needs_render = true;
    }
    if (!*needs_render) {
        return STATUS_OK;
    }

    status = render_frame(app);
    if (status != STATUS_OK) {
        return status;
    }
    *needs_render = false;

    if (!lsp_has_servers(&app->ws.lsp)) {
        return STATUS_OK;
    }
    return lsp_tick(&app->ws.lsp);
}

/**
 * gathers poll descriptors from all asynchronous subsystems into a single
 * contiguous array while verifying each subsystem stays within its budget.
 *
 * @param app active application state, must not be null.
 * @param entries destination buffer with capacity for all subsystem descriptors.
 * @param filter_count output count of leading filter descriptors, must not be null.
 * @return total number of populated poll descriptors.
 */
static uint32_t collect_descriptors(App* app, PollEntry* entries, uint32_t* filter_count) {
    assert(app != nullptr);
    assert(entries != nullptr);
    assert(filter_count != nullptr);

    uint32_t count = editor_poll_fds(&app->ws, entries, FILTER_POLL_CAP);
    assert(count <= FILTER_POLL_CAP);
    *filter_count = count;

    const uint32_t lsp_count = lsp_poll_fds(&app->ws.lsp, entries + count, LSP_POLL_CAP);
    assert(lsp_count <= LSP_POLL_CAP);
    count += lsp_count;

    const uint32_t installer_count = ginst_poll_fds(&app->ws, entries + count, GINST_POLL_CAP);
    assert(installer_count <= GINST_POLL_CAP);
    count += installer_count;

    const uint32_t signs_count = gsigns_poll_fds(&app->ws, entries + count, GSIGNS_POLL_CAP);
    assert(signs_count <= GSIGNS_POLL_CAP);
    count += signs_count;

    assert(count <= APP_POLL_CAP);
    return count;
}

/**
 * services asynchronous filter, grammar installer, language server, git signs,
 * and format-on-save subsystems after a poll completes.
 *
 * @param app active application state, must not be null.
 * @param entries poll entries returned by the poll wait, must not be null.
 * @param filter_count number of leading entries belonging to filters.
 * @param needs_render dirty flag set when any subsystem updates visible state.
 * @return success on completion, or the first subsystem service error.
 */
[[nodiscard]] static ExecStatus service_subsystems(
    App* app,
    PollEntry* entries,
    uint32_t filter_count,
    bool* needs_render
) {
    assert(app != nullptr);
    assert(entries != nullptr);
    assert(needs_render != nullptr);

    if (editor_has_filter(&app->ws)) {
        bool changed = false;
        const ExecStatus status = editor_handle_poll(&app->ws, entries, filter_count, &changed);
        *needs_render = *needs_render || changed;
        if (status != STATUS_OK) {
            return status;
        }
    }

    if (ginst_has_active(&app->ws)) {
        bool changed = false;
        const ExecStatus status = ginst_handle_poll(&app->ws, app->frame, &changed);
        *needs_render = *needs_render || changed;
        if (status != STATUS_OK) {
            return status;
        }
    }

    if (lsp_has_servers(&app->ws.lsp)) {
        bool changed = false;
        const ExecStatus status = lsp_handle_poll(&app->ws.lsp, &changed);
        *needs_render = *needs_render || changed;
        if (status != STATUS_OK) {
            return status;
        }
    }

    bool signs_changed = false;
    ExecStatus status = gsigns_service(&app->ws, app->frame, fs_monotonic_ns(), &signs_changed);
    *needs_render = *needs_render || signs_changed;
    if (status != STATUS_OK) {
        return status;
    }

    const bool format_active = format_state_phase(app->ws.fmtsave) != FMTSAVE_IDLE;
    if (!format_active) {
        return STATUS_OK;
    }

    status = config_format_service(config_bridge_port(&app->ws), app->frame, fs_monotonic_ns());
    const bool format_finished = format_state_phase(app->ws.fmtsave) == FMTSAVE_IDLE;
    if (format_finished) {
        *needs_render = true;
    }
    return status;
}

/**
 * handles terminal resize notifications, raw input reads, pending escape key
 * timeouts, and idle poll timeouts.
 *
 * @param app active application state, must not be null.
 * @param flags poll readiness bitmask returned by the terminal poll.
 * @param needs_render dirty flag set when terminal activity requires a redraw.
 * @return success on completion, or the first terminal or editor error.
 */
[[nodiscard]] static ExecStatus service_terminal(App* app, uint32_t flags, bool* needs_render) {
    assert(app != nullptr);
    assert(needs_render != nullptr);

    const bool was_resized = (flags & TTY_POLL_RESIZED) != 0;
    if (was_resized) {
        const ExecStatus status = apply_resize(app);
        *needs_render = true;
        if (status != STATUS_OK) {
            return status;
        }
    }

    const bool has_input = (flags & TTY_POLL_INPUT) != 0;
    if (has_input) {
        app->esc_deadline_ns = 0;
        *needs_render = true;
        ExecStatus status = tty_read_input(app->tty, app->parser);
        if (status != STATUS_OK) {
            return status;
        }
        status = drain_events(app);
        if (status != STATUS_OK) {
            return status;
        }
    }

    ExecStatus status = flush_pending_esc(app);
    if (status != STATUS_OK) {
        return status;
    }

    const bool timed_out = (flags & TTY_POLL_TIMEOUT) != 0;
    if (!timed_out) {
        return STATUS_OK;
    }

    const bool was_open = ws_focused_buffer_const(&app->ws)->group_open;
    const bool was_popup = app->ws.comp.open;
    status = editor_tick(&app->ws, fs_monotonic_ns());
    if (status != STATUS_OK) {
        return status;
    }

    const bool closed_group = was_open && !ws_focused_buffer_const(&app->ws)->group_open;
    const bool popup_changed = was_popup != app->ws.comp.open;
    if (closed_group || popup_changed) {
        *needs_render = true;
    }
    return STATUS_OK;
}

/**
 * advances time-bounded cooperative background jobs, syntax highlighting work,
 * and scheduled tasks for one event loop iteration.
 *
 * @param app active application state, must not be null.
 * @param needs_render dirty flag set when background progress requires a redraw.
 * @return success on completion, or the first job or syntax error.
 */
[[nodiscard]] static ExecStatus step_work(App* app, bool* needs_render) {
    assert(app != nullptr);
    assert(needs_render != nullptr);

    if (editor_has_jobs(&app->ws)) {
        const ExecStatus status =
            editor_run_jobs(&app->ws, fs_monotonic_ns(), DEFAULT_STEP_BUDGET_NS);
        *needs_render = true;
        if (status != STATUS_OK) {
            return status;
        }
    }

    if (editor_has_syntax_work(&app->ws)) {
        const ExecStatus status =
            editor_run_syntax(&app->ws, fs_monotonic_ns(), DEFAULT_STEP_BUDGET_NS);
        *needs_render = true;
        if (status != STATUS_OK) {
            return status;
        }
    }

    if (scheduler_has_active(app->sched)) {
        const bool ran_tasks = scheduler_run_tick(app->sched, DEFAULT_STEP_BUDGET_NS) > 0;
        if (ran_tasks) {
            *needs_render = true;
        }
    }

    return STATUS_OK;
}

/**
 * runs the main interactive editor loop until quit is requested or a fatal
 * error occurs. each iteration resets the frame arena, presents pending
 * updates, polls terminal and subsystem descriptors, and steps background work.
 *
 * @param app fully initialized application state, must not be null.
 * @return success on normal quit, or the first unrecoverable runtime error.
 */
[[nodiscard]] static ExecStatus event_loop(App* app) {
    assert(app != nullptr);

    bool needs_render = true;
    ExecStatus status = drain_events(app);
    while (status == STATUS_OK && !app->ws.quit_requested) {
        arena_reset(app->frame);

        status = present_frame(app, &needs_render);
        if (status != STATUS_OK) {
            break;
        }

        PollEntry entries[APP_POLL_CAP];
        uint32_t filter_count = 0;
        const uint32_t poll_count = collect_descriptors(app, entries, &filter_count);
        const int32_t timeout_ms = poll_timeout_ms(app);

        uint32_t flags = 0;
        status = tty_poll(app->tty, entries, poll_count, timeout_ms, &flags);
        if (status != STATUS_OK) {
            break;
        }

        status = service_subsystems(app, entries, filter_count, &needs_render);
        if (status != STATUS_OK) {
            break;
        }

        status = service_terminal(app, flags, &needs_render);
        if (status != STATUS_OK) {
            break;
        }

        status = step_work(app, &needs_render);
    }
    return status;
}

/**
 * decides whether a configuration load failure must abort startup. out of
 * memory errors are always fatal, while missing or unreadable files abort only
 * when a startup config file was explicitly requested.
 *
 * @param status status returned by configuration loading.
 * @param explicit_config true when the caller provided a startup config path.
 * @return true if startup must abort with this status.
 */
static bool config_fatal(ExecStatus status, bool explicit_config) {
    switch (status) {
    case STATUS_ERR_OOM:
        return true;
    case STATUS_ERR_NOT_FOUND:
    case STATUS_ERR_IO:
        return explicit_config;
    default:
        return false;
    }
}

/**
 * configures crash path reporting, negotiates terminal capabilities, applies
 * detected display width mode unless overridden, and sizes the workspace.
 *
 * @param app application state with an open terminal, must not be null.
 * @param first_path first opened file path for crash diagnostics, may be empty.
 * @return success on completion, or a terminal negotiation error.
 */
[[nodiscard]] static ExecStatus setup_terminal(App* app, ByteSlice first_path) {
    assert(app != nullptr);

    tty_set_sigbus_path(first_path);
    const ExecStatus status = tty_negotiate(app->tty, app->parser);
    if (status != STATUS_OK) {
        return status;
    }

    const bool width_overridden = app->ws.options.width_mode_overridden;
    if (!width_overridden) {
        ws_set_width_mode(&app->ws, tty_width_mode(app->tty));
    }
    ws_resize(&app->ws, tty_rows(app->tty), tty_cols(app->tty));
    return STATUS_OK;
}

/**
 * initializes all application subsystems in dependency order and records the
 * highest completed stage so partial startup can be unwound cleanly.
 *
 * @param app zero-initialized application state, must not be null.
 * @param stage output progress tracker updated after each resource acquisition.
 * @param paths initial file paths to open, required when at least one path is provided.
 * @param count number of initial file paths.
 * @param rc_path optional explicit startup config path.
 * @param languages_path optional explicit languages config path.
 * @param skip_rc true to skip loading the startup config file.
 * @param skip_languages true to skip loading the languages config file.
 * @return success when all subsystems are ready, or the first startup error.
 */
[[nodiscard]] static ExecStatus init_app(
    App* app,
    InitStage* stage,
    const ByteSlice* paths,
    uint32_t count,
    ByteSlice rc_path,
    ByteSlice languages_path,
    bool skip_rc,
    bool skip_languages
) {
    assert(app != nullptr);
    assert(stage != nullptr);
    assert(count == 0 || paths != nullptr);

    ExecStatus status = arena_create(FRAME_ARENA_BLOCK, &app->frame);
    if (status != STATUS_OK) {
        return status;
    }
    status = input_parser_create(allocator_heap(), &app->parser);
    if (status != STATUS_OK) {
        arena_destroy(app->frame);
        app->frame = nullptr;
        return status;
    }
    status = byte_buffer_create(allocator_heap(), 0, &app->ansi);
    if (status != STATUS_OK) {
        input_parser_destroy(app->parser);
        app->parser = nullptr;
        arena_destroy(app->frame);
        app->frame = nullptr;
        return status;
    }
    status = scheduler_create(allocator_heap(), &app->sched);
    if (status != STATUS_OK) {
        byte_buffer_destroy(app->ansi);
        app->ansi = nullptr;
        input_parser_destroy(app->parser);
        app->parser = nullptr;
        arena_destroy(app->frame);
        app->frame = nullptr;
        return status;
    }
    *stage = INIT_BASE;

    status = ws_open_all(&app->ws, app->frame, paths, count, INITIAL_ROWS, INITIAL_COLS);
    if (status != STATUS_OK) {
        return status;
    }
    *stage = INIT_EDITOR;
    arena_reset(app->frame);

    const ConfigLoadSpec load_spec = {
        .languages_path = languages_path,
        .rc_path = rc_path,
        .skip_rc = skip_rc,
        .skip_languages = skip_languages,
    };
    status = config_load(config_bridge_port(&app->ws), app->frame, &load_spec);
    const bool explicit_config = rc_path.len > 0;
    if (config_fatal(status, explicit_config)) {
        return status;
    }
    arena_reset(app->frame);

    status = tty_create(allocator_heap(), &app->tty);
    if (status != STATUS_OK) {
        return status;
    }
    status = tty_open(app->tty);
    if (status != STATUS_OK) {
        tty_destroy(app->tty);
        app->tty = nullptr;
        return status;
    }
    *stage = INIT_TTY;

    const ByteSlice first_path = count > 0 ? paths[0] : slice_empty();
    status = setup_terminal(app, first_path);
    if (status != STATUS_OK) {
        return status;
    }

    status = composer_create(allocator_heap(), tty_rows(app->tty), tty_cols(app->tty), &app->comp);
    if (status != STATUS_OK) {
        return status;
    }
    *stage = INIT_COMPOSER;
    return STATUS_OK;
}

/**
 * releases all initialized application resources in strict reverse startup
 * order based on the highest initialization stage reached.
 *
 * @param app application state to tear down, must not be null.
 * @param stage highest initialization stage completed before teardown.
 */
static void destroy_app(App* app, InitStage stage) {
    assert(app != nullptr);

    switch (stage) {
    case INIT_COMPOSER:
        composer_destroy(app->comp);
        app->comp = nullptr;
        [[fallthrough]];
    case INIT_TTY:
        tty_destroy(app->tty);
        app->tty = nullptr;
        [[fallthrough]];
    case INIT_EDITOR:
        lsp_shutdown_all(&app->ws.lsp, LSP_SHUTDOWN_MS);
        ws_destroy(&app->ws);
        [[fallthrough]];
    case INIT_BASE:
        scheduler_destroy(app->sched);
        app->sched = nullptr;
        byte_buffer_destroy(app->ansi);
        app->ansi = nullptr;
        input_parser_destroy(app->parser);
        app->parser = nullptr;
        arena_destroy(app->frame);
        app->frame = nullptr;
        break;
    case INIT_NONE:
        break;
    }
}

/**
 * initializes the editor with explicit configuration options, runs the
 * interactive event loop, and guarantees deterministic cleanup of all acquired
 * resources on both normal exit and startup or runtime failure.
 *
 * @param paths initial file paths to open, required when at least one path is provided.
 * @param count number of initial file paths.
 * @param rc_path optional explicit startup config path.
 * @param languages_path optional explicit languages config path.
 * @param skip_rc true to skip loading the startup config file.
 * @param skip_languages true to skip loading the languages config file.
 * @return success on normal quit, or the first fatal startup or runtime error.
 */
[[nodiscard]] ExecStatus app_run_with_config(
    const ByteSlice* paths,
    uint32_t count,
    ByteSlice rc_path,
    ByteSlice languages_path,
    bool skip_rc,
    bool skip_languages
) {
    assert(count == 0 || paths != nullptr);

    App app = { 0 };
    InitStage stage = INIT_NONE;
    ExecStatus status =
        init_app(&app, &stage, paths, count, rc_path, languages_path, skip_rc, skip_languages);
    if (status == STATUS_OK) {
        status = event_loop(&app);
    }
    destroy_app(&app, stage);
    return status;
}

/**
 * runs the editor using default configuration discovery and loading behavior.
 *
 * @param paths initial file paths to open, required when at least one path is provided.
 * @param count number of initial file paths.
 * @return success on normal quit, or the first fatal startup or runtime error.
 */
[[nodiscard]] ExecStatus app_run(const ByteSlice* paths, uint32_t count) {
    return app_run_with_config(paths, count, slice_empty(), slice_empty(), false, false);
}
