/*
 * author: Walter Linhares
 * created: 2026-09-26
 * modified: 2027-01-01
 */
#include "editor/app.h"

#include "app_port.h"
#include "config/config.h"
#include "config/toml_doc.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/clock.h"
#include "core/fs.h"
#include "core/proc.h"
#include "core/scheduler.h"
#include "core/slice.h"
#include "core/types.h"
#include "config_bridge.h"
#include "editor.h"
#include "filter.h"
#include "gitsigns.h"
#include "grammar_install.h"
#include "job.h"
#include "relex.h"
#include "render.h"
#include "script_bridge.h"
#include "workspace_internal.h"
#include "grammar/grammar.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "term/input.h"
#include "term/layout.h"
#include "term/tty.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#ifndef NOVUS_VERSION
#define NOVUS_VERSION "unknown"
#endif

static constexpr u64 FRAME_ARENA_BLOCK = 1ULL << 20;
static constexpr u64 ARGS_MIN_BLOCK = 4096ULL;
static constexpr u64 NS_PER_MS = 1000000ULL;
static constexpr u64 ESC_TIMEOUT_NS = 30ULL * NS_PER_MS;
static constexpr u16 INITIAL_ROWS = 24U;
static constexpr u16 INITIAL_COLS = 80U;
static constexpr u32 FILTER_POLL_CAP = 3U * FILTER_JOBS_MAX;
static constexpr u32 APP_POLL_CAP =
    FILTER_POLL_CAP + LSP_POLL_CAP + GINST_POLL_CAP + GSIGNS_POLL_CAP;

static_assert(APP_POLL_CAP <= PROC_POLL_MAX - 2U, "filter and lsp descriptors must fit one poll");

/**
 * tracks startup progress so teardown releases acquired resources in reverse order.
 */
typedef enum : u8 {
    INIT_NONE = 0,
    INIT_BASE,
    INIT_EDITOR,
    INIT_TTY,
    INIT_COMPOSER,
} InitStage;

typedef struct {
    AppHostPort host;
    Arena* frame;
    Workspace* ws;
    InputParser* parser;
    ScreenComposer* comp;
    ByteBuffer* ansi;
    TaskScheduler* sched;
    u64 esc_deadline_ns;
    bool resize_due;
} App;

typedef struct {
    TtySession* tty;
} TtyHostState;

typedef struct {
    ByteSlice* paths;
    u32 path_count;
    ByteSlice rc_path;
    ByteSlice languages_path;
    bool skip_rc;
    bool has_languages_flag;
    bool skip_languages_flag;
    bool show_help;
    bool show_version;
    bool end_of_flags;
    const char* error_message;
} CliState;

typedef struct {
    AppConfig config;
    bool show_help;
    bool show_version;
    const char* error_message;
} CliResult;

/**
 * read the current monotonic timestamp in nanoseconds from the active host.
 *
 * @param app active application state, must not be null.
 * @return monotonic timestamp in nanoseconds.
 */
[[nodiscard]] static u64 host_now_ns(const App* app) {
    assert(app != nullptr);
    return app->host.clock.now_ns(app->host.context);
}

/**
 * drain queued input events and dispatch them to the editor until empty or quit.
 *
 * arms or clears the standalone escape key deadline depending on whether an
 * incomplete escape prefix remains in the parser.
 *
 * @param app active application state, must not be null.
 * @param needs_render dirty flag set when an event ran out of memory.
 * @return success on completion, or the first parser or editor dispatch error.
 */
[[nodiscard]] static ExecStatus drain_events(App* app, bool* needs_render) {
    assert(app != nullptr);
    assert(needs_render != nullptr);

    while (true) {
        InputEvent event = { 0 };
        bool has_event = false;
        const ExecStatus parsed = input_parser_next(app->parser, &event, &has_event);
        TRY(editor_absorb_oom(app->ws, parsed, needs_render));
        if (!has_event) {
            break;
        }
        const ExecStatus handled =
            editor_handle_event(app->ws, &event, host_now_ns(app), app->frame);
        TRY(editor_absorb_oom(app->ws, handled, needs_render));
        if (ws_quit_requested(app->ws)) {
            return STATUS_OK;
        }
    }

    if (!input_parser_pending_esc(app->parser)) {
        app->esc_deadline_ns = 0U;
        return STATUS_OK;
    }
    if (app->esc_deadline_ns == 0U) {
        app->esc_deadline_ns = host_now_ns(app) + ESC_TIMEOUT_NS;
    }
    return STATUS_OK;
}

/**
 * dispatch a pending standalone escape key once its disambiguation deadline has elapsed.
 *
 * @param app active application state, must not be null.
 * @param needs_render dirty flag set when a standalone escape key is dispatched.
 * @return success if nothing was due or dispatch succeeded, otherwise an error.
 */
[[nodiscard]] static ExecStatus flush_pending_esc(App* app, bool* needs_render) {
    assert(app != nullptr);
    assert(needs_render != nullptr);

    const u64 now_ns = host_now_ns(app);
    if (app->esc_deadline_ns == 0U || now_ns < app->esc_deadline_ns) {
        return STATUS_OK;
    }

    app->esc_deadline_ns = 0U;
    InputEvent event = { 0 };
    bool has_event = false;
    TRY(input_parser_flush_esc(app->parser, &event, &has_event));
    if (!has_event) {
        return STATUS_OK;
    }
    *needs_render = true;
    const ExecStatus status = editor_handle_event(app->ws, &event, now_ns, app->frame);
    return editor_absorb_oom(app->ws, status, needs_render);
}

/**
 * select the shorter of two poll timeouts in milliseconds; negative values
 * represent an unbounded wait and yield to any finite timeout.
 *
 * @param first_ms first candidate timeout in milliseconds, or negative for unbounded.
 * @param second_ms second candidate timeout in milliseconds, or negative for unbounded.
 * @return earlier timeout in milliseconds, or negative if both are unbounded.
 */
[[nodiscard]] static i32 earliest_timeout(i32 first_ms, i32 second_ms) {
    if (first_ms < 0) {
        return second_ms;
    }
    if (second_ms < 0 || first_ms < second_ms) {
        return first_ms;
    }
    return second_ms;
}

/**
 * report whether the status clock is currently shown in the interface.
 *
 * @param workspace workspace to inspect, must not be null.
 * @return true when both the clock and powerline bar are enabled.
 */
[[nodiscard]] static bool clock_visible(const Workspace* workspace) {
    assert(workspace != nullptr);

    const WsOptions* options = ws_options(workspace);
    return options->ui.clock && options->ui.powerline;
}

/**
 * refresh the cached local minute for the status clock when visible.
 *
 * @param workspace workspace whose cached minute may change, must not be null.
 * @return true if the visible minute changed and a redraw is required.
 */
[[nodiscard]] static bool refresh_clock(Workspace* workspace) {
    assert(workspace != nullptr);

    if (!clock_visible(workspace)) {
        return false;
    }
    u16 minute = 0U;
    if (clock_local_minute(&minute) != STATUS_OK) {
        return false;
    }
    const i32 current_minute = static_cast(i32, minute);
    if (current_minute == ws_clock_minute(workspace)) {
        return false;
    }
    ws_set_clock_minute(workspace, current_minute);
    return true;
}

/**
 * report whether cooperative background tasks, jobs, or syntax work are queued.
 *
 * @param app active application state, must not be null.
 * @return true when the next poll should return immediately.
 */
[[nodiscard]] static bool has_immediate_work(const App* app) {
    if (scheduler_has_active(app->sched) || editor_has_jobs(app->ws)) {
        return true;
    }
    return editor_has_syntax_work(app->ws);
}

/**
 * compute the next poll wait duration in milliseconds across all active
 * subsystems, background tasks, idle timers, clock, and escape deadline.
 *
 * @param app active application state, must not be null.
 * @return wait duration in milliseconds, or negative for an unbounded wait.
 */
[[nodiscard]] static i32 poll_timeout_ms(const App* app) {
    assert(app != nullptr);

    if (has_immediate_work(app)) {
        return 0;
    }

    const u64 now_ns = host_now_ns(app);
    i32 timeout_ms = editor_poll_timeout_ms(app->ws);
    timeout_ms = earliest_timeout(timeout_ms, lsp_poll_timeout_ms(ws_lsp(app->ws)));
    timeout_ms = earliest_timeout(timeout_ms, ginst_poll_timeout_ms(app->ws));
    timeout_ms = earliest_timeout(timeout_ms, gsigns_poll_timeout_ms(app->ws, now_ns));
    timeout_ms = earliest_timeout(
        timeout_ms, config_format_timeout_ms(config_bridge_port_const(app->ws), now_ns)
    );
    if (clock_visible(app->ws)) {
        timeout_ms = earliest_timeout(timeout_ms, narrow_i32(clock_minute_wait()));
    }

    const i32 idle_ms = earliest_timeout(editor_idle_timeout_ms(app->ws, now_ns), timeout_ms);
    if (app->esc_deadline_ns == 0U) {
        return idle_ms;
    }

    i32 escape_ms = 0;
    if (now_ns < app->esc_deadline_ns) {
        const u64 rounded_ms = (app->esc_deadline_ns - now_ns + NS_PER_MS - 1ULL) / NS_PER_MS;
        escape_ms = narrow_i32(rounded_ms);
    }
    return earliest_timeout(idle_ms, escape_ms);
}

/**
 * write queued raw terminal output from the workspace and clear the buffer.
 *
 * @param app active application state, must not be null.
 * @return success when nothing was queued or write completed, else an error.
 */
[[nodiscard]] static ExecStatus flush_editor_output(App* app) {
    assert(app != nullptr);

    const ByteSlice output = ws_output(app->ws);
    if (output.len == 0U) {
        return STATUS_OK;
    }
    const ExecStatus status = app->host.io.write_all(app->host.context, output);
    ws_clear_output(app->ws);
    return status;
}

/**
 * flush raw output, render the workspace into the back screen buffer, encode
 * ANSI sequences, and write the frame to the terminal.
 *
 * @param app active application state, must not be null.
 * @return success when the frame is written, or the first render or write error.
 */
[[nodiscard]] static ExecStatus render_frame(App* app) {
    assert(app != nullptr);

    TRY(flush_editor_output(app));
    composer_begin_frame(app->comp);
    RenderCursor cursor = { 0 };
    TRY(render_workspace(app->ws, composer_back(app->comp), app->frame, &cursor));
    CursorSpec spec = {
        .row = cursor.row,
        .column = cursor.col,
        .shape = render_cursor_shape(app->ws),
        .visible = cursor.visible,
    };
    TRY(composer_flush(app->comp, spec, app->ansi));
    return app->host.io.write_all(app->host.context, byte_buffer_slice(app->ansi));
}

/**
 * give the workspace and the screen composer the terminal dimensions. without
 * memory both keep their old size and the resize stays due.
 *
 * @param app active application state, must not be null.
 * @return success on resize, or a composer allocation error.
 */
[[nodiscard]] static ExecStatus apply_resize(App* app) {
    assert(app != nullptr);

    const u16 rows = app->host.term.rows(app->host.context);
    const u16 cols = app->host.term.cols(app->host.context);
    TRY(composer_resize(app->comp, rows, cols));
    ws_resize(app->ws, rows, cols);
    app->resize_due = false;
    return STATUS_OK;
}

/**
 * synchronize mouse mode, refresh clock, render when dirty, and tick LSP.
 *
 * @param app active application state, must not be null.
 * @param needs_render dirty flag cleared on render and set on clock change.
 * @return success on completion, or the first terminal, render, or server error.
 */
[[nodiscard]] static ExecStatus present_frame(App* app, bool* needs_render) {
    assert(app != nullptr);
    assert(needs_render != nullptr);

    TRY(app->host.term.set_mouse(app->host.context, ws_options(app->ws)->ui.mouse));
    *needs_render = refresh_clock(app->ws) || *needs_render;
    if (!*needs_render) {
        return STATUS_OK;
    }
    TRY(render_frame(app));
    *needs_render = false;
    Lsp* lsp = ws_lsp(app->ws);
    if (!lsp_has_servers(lsp)) {
        return STATUS_OK;
    }
    return lsp_tick(lsp);
}

/**
 * gather poll descriptors from all asynchronous subsystems into entries.
 *
 * @param app active application state, must not be null.
 * @param entries destination buffer with capacity for all subsystem descriptors.
 * @param filter_count output count of leading filter descriptors, must not be null.
 * @return total number of populated poll descriptors.
 */
[[nodiscard]] static u32 collect_descriptors(App* app, PollEntry* entries, u32* filter_count) {
    assert(app != nullptr);
    assert(entries != nullptr);
    assert(filter_count != nullptr);

    u32 count = editor_poll_fds(app->ws, entries, FILTER_POLL_CAP);
    assert(count <= FILTER_POLL_CAP);
    *filter_count = count;

    const u32 lsp_count = lsp_poll_fds(ws_lsp(app->ws), entries + count, LSP_POLL_CAP);
    assert(lsp_count <= LSP_POLL_CAP);
    count += lsp_count;

    const u32 installer_count = ginst_poll_fds(app->ws, entries + count, GINST_POLL_CAP);
    assert(installer_count <= GINST_POLL_CAP);
    count += installer_count;

    const u32 signs_count = gsigns_poll_fds(app->ws, entries + count, GSIGNS_POLL_CAP);
    assert(signs_count <= GSIGNS_POLL_CAP);
    count += signs_count;

    assert(count <= APP_POLL_CAP);
    return count;
}

/**
 * service asynchronous filter, grammar installer, LSP, git signs, and
 * format-on-save subsystems after a poll completes.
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
    u32 filter_count,
    bool* needs_render
) {
    assert(app != nullptr);
    assert(entries != nullptr);
    assert(needs_render != nullptr);

    Workspace* workspace = app->ws;
    bool changed = false;
    if (editor_has_filter(workspace)) {
        const ExecStatus status = editor_handle_poll(workspace, entries, filter_count, &changed);
        *needs_render = *needs_render || changed;
        TRY(editor_absorb_oom(workspace, status, needs_render));
    }
    if (ginst_has_active(workspace)) {
        const ExecStatus status = ginst_handle_poll(workspace, app->frame, &changed);
        *needs_render = *needs_render || changed;
        TRY(editor_absorb_oom(workspace, status, needs_render));
    }
    Lsp* lsp = ws_lsp(workspace);
    if (lsp_has_servers(lsp)) {
        const ExecStatus status = lsp_handle_poll(lsp, &changed);
        *needs_render = *needs_render || changed;
        TRY(editor_absorb_oom(workspace, status, needs_render));
    }
    ExecStatus status = gsigns_service(workspace, app->frame, host_now_ns(app), &changed);
    *needs_render = *needs_render || changed;
    TRY(editor_absorb_oom(workspace, status, needs_render));
    if (ws_format_idle(app->ws)) {
        return STATUS_OK;
    }
    status = config_format_service(config_bridge_port(app->ws), app->frame, host_now_ns(app));
    *needs_render = *needs_render || ws_format_idle(workspace);
    return editor_absorb_oom(workspace, status, needs_render);
}

/**
 * handle terminal resize notifications, raw input reads, pending escape
 * timeouts, and idle poll timeouts.
 *
 * @param app active application state, must not be null.
 * @param flags poll readiness bitmask returned by the terminal poll.
 * @param needs_render dirty flag set when terminal activity requires a redraw.
 * @return success on completion, or the first terminal or editor error.
 */
[[nodiscard]] static ExecStatus service_terminal(App* app, u32 flags, bool* needs_render) {
    assert(app != nullptr);
    assert(needs_render != nullptr);

    app->resize_due = app->resize_due || (flags & TTY_POLL_RESIZED) != 0U;
    if (app->resize_due) {
        *needs_render = true;
        TRY(editor_absorb_oom(app->ws, apply_resize(app), needs_render));
    }
    if ((flags & TTY_POLL_INPUT) != 0U) {
        app->esc_deadline_ns = 0U;
        *needs_render = true;
        const ExecStatus status = app->host.io.read_input(app->host.context, app->parser);
        TRY(editor_absorb_oom(app->ws, status, needs_render));
        TRY(drain_events(app, needs_render));
    }
    TRY(flush_pending_esc(app, needs_render));
    if ((flags & TTY_POLL_TIMEOUT) == 0U) {
        return STATUS_OK;
    }
    const bool was_open = ws_focused_group_open(app->ws);
    const bool was_popup = ws_comp_open(app->ws);
    const ExecStatus ticked = editor_tick(app->ws, host_now_ns(app));
    TRY(editor_absorb_oom(app->ws, ticked, needs_render));
    const bool closed_group = was_open && !ws_focused_group_open(app->ws);
    if (closed_group || was_popup != ws_comp_open(app->ws)) {
        *needs_render = true;
    }
    return STATUS_OK;
}

/**
 * advance time-bounded cooperative background jobs, syntax work, and tasks.
 *
 * @param app active application state, must not be null.
 * @param needs_render dirty flag set when background progress requires a redraw.
 * @return success on completion, or the first job or syntax error.
 */
[[nodiscard]] static ExecStatus step_work(App* app, bool* needs_render) {
    assert(app != nullptr);
    assert(needs_render != nullptr);

    if (editor_has_jobs(app->ws)) {
        *needs_render = true;
        const ExecStatus status =
            editor_run_jobs(app->ws, host_now_ns(app), DEFAULT_STEP_BUDGET_NS);
        TRY(editor_absorb_oom(app->ws, status, needs_render));
    }
    if (editor_has_syntax_work(app->ws)) {
        *needs_render = true;
        const ExecStatus status =
            editor_run_syntax(app->ws, host_now_ns(app), DEFAULT_STEP_BUDGET_NS);
        TRY(editor_absorb_oom(app->ws, status, needs_render));
    }
    const bool has_tasks = scheduler_has_active(app->sched);
    if (has_tasks && scheduler_run_tick(app->sched, DEFAULT_STEP_BUDGET_NS) > 0U) {
        *needs_render = true;
    }
    return STATUS_OK;
}

/**
 * run the main interactive editor loop until quit is requested or error occurs.
 *
 * once the first frame is shown, a frame that runs out of memory is drawn again on the next turn.
 *
 * @param app fully initialized application state, must not be null.
 * @return success on normal quit, or the first unrecoverable runtime error.
 */
[[nodiscard]] static ExecStatus event_loop(App* app) {
    assert(app != nullptr);

    bool needs_render = true;
    bool has_frame = false;
    ExecStatus status = drain_events(app, &needs_render);
    while (status == STATUS_OK && !ws_quit_requested(app->ws)) {
        arena_reset(app->frame);
        status = present_frame(app, &needs_render);
        if (has_frame) {
            status = editor_absorb_oom(app->ws, status, &needs_render);
        }
        if (status != STATUS_OK) {
            break;
        }
        has_frame = true;
        PollEntry entries[APP_POLL_CAP];
        u32 filter_count = 0U;
        const u32 poll_count = collect_descriptors(app, entries, &filter_count);
        u32 flags = 0U;
        status =
            app->host.io.poll(app->host.context, entries, poll_count, poll_timeout_ms(app), &flags);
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
 * decide whether a configuration load failure must abort startup.
 *
 * @param status status returned by configuration loading.
 * @param explicit_config true when the caller provided a startup config path.
 * @return true if startup must abort with this status.
 */
[[nodiscard]] static bool config_fatal(ExecStatus status, bool explicit_config) {
    switch (status) {
    case STATUS_ERR_OOM:
        return true;
    case STATUS_ERR_NOT_FOUND:
    case STATUS_ERR_IO:
        return explicit_config;
    case STATUS_OK:
    case STATUS_ERR_INVALID:
    case STATUS_ERR_OVERFLOW:
    case STATUS_ERR_BUSY:
    case STATUS_ERR_CONFLICT:
    case STATUS_ERR_UNSUPPORTED:
        return false;
    }
    return false;
}

/**
 * configure crash path reporting, negotiate terminal capabilities, apply
 * detected display width mode unless overridden, and size the workspace.
 *
 * @param app application state with an open terminal, must not be null.
 * @param first_path first opened file path for crash diagnostics, may be empty.
 * @return success on completion, or a terminal negotiation error.
 */
[[nodiscard]] static ExecStatus setup_terminal(App* app, ByteSlice first_path) {
    assert(app != nullptr);

    app->host.term.set_sigbus(app->host.context, first_path);
    TRY(app->host.term.negotiate(app->host.context, app->parser));
    if (!ws_options(app->ws)->width_mode_overridden) {
        ws_set_width(app->ws, app->host.term.width_mode(app->host.context));
    }
    const u16 rows = app->host.term.rows(app->host.context);
    const u16 cols = app->host.term.cols(app->host.context);
    ws_resize(app->ws, rows, cols);
    return STATUS_OK;
}

/**
 * allocate foundational frame arena, input parser, output buffer, and scheduler.
 *
 * @param app application state with a valid host port.
 * @return success when all base resources are initialized, or allocation error.
 */
[[nodiscard]] static ExecStatus init_base(App* app) {
    TRY(arena_create(FRAME_ARENA_BLOCK, &app->frame));
    ExecStatus status = input_parser_create(app->host.allocator, &app->parser);
    if (status == STATUS_OK) {
        status = byte_buffer_create(app->host.allocator, 0U, &app->ansi);
    }
    if (status == STATUS_OK) {
        status = scheduler_create(app->host.allocator, &app->sched);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(app->ansi);
        app->ansi = nullptr;
        input_parser_destroy(app->parser);
        app->parser = nullptr;
        arena_destroy(app->frame);
        app->frame = nullptr;
    }
    return status;
}

/**
 * report whether empty startup can show the hint without hiding a file,
 * user content or an earlier startup error.
 *
 * @param app active application with an initialized workspace.
 * @param path_count number of command-line paths.
 * @return true when every open buffer is empty and no startup error is shown.
 */
[[nodiscard]] static bool app_can_show_hint(const App* app, u32 path_count) {
    if (path_count != 0U || !ws_options(app->ws)->ui.first_run_hint) {
        return false;
    }
    for (BufferId id = session_next_buffer(app->ws->session, BUFFER_NULL); !buffer_id_is_null(id);
         id = session_next_buffer(app->ws->session, id)) {
        const BufferSlot* buffer = session_buffer_ref(app->ws->session, id);
        if (buffer_file_path(buffer->buf).len != 0U || buffer_total_bytes(buffer->buf) != 0U) {
            return false;
        }
    }
    return !app->ws->msg_log->message_is_error;
}

/**
 * initialize all application subsystems in dependency order and record the
 * highest completed stage for deterministic reverse teardown.
 *
 * @param app application state with a valid host port, must not be null.
 * @param stage output progress tracker updated after each acquisition.
 * @param config startup paths and configuration overrides, must not be null.
 * @return success when all subsystems are ready, or the first startup error.
 */
[[nodiscard]] static ExecStatus init_app(App* app, InitStage* stage, const AppConfig* config) {
    assert(app != nullptr);
    assert(stage != nullptr);
    assert(config != nullptr);
    assert(config->path_count == 0U || config->paths != nullptr);

    TRY(init_base(app));
    *stage = INIT_BASE;

    const WsOpenSpec open_spec = {
        .paths = config->paths,
        .count = config->path_count,
        .rows = INITIAL_ROWS,
        .cols = INITIAL_COLS,
    };
    TRY(ws_create(app->host.allocator, app->frame, open_spec, &app->ws));
    *stage = INIT_EDITOR;
    arena_reset(app->frame);

    const ConfigLoadSpec load_spec = {
        .languages_path = config->languages_path,
        .rc_path = config->rc_path,
        .skip_rc = config->skip_rc,
        .skip_languages = config->skip_languages,
    };
    ExecStatus status = config_load(config_bridge_port(app->ws), app->frame, &load_spec);
    if (config_fatal(status, config->rc_path.len > 0U)) {
        return status;
    }
    arena_reset(app->frame);
    if (!config->skip_rc) {
        status = script_bridge_load_startup(app->ws, app->frame);
        if (status == STATUS_ERR_OOM) {
            return status;
        }
        arena_reset(app->frame);
    }

    TRY(app->host.term.open(app->host.context, app->host.allocator));
    *stage = INIT_TTY;

    ByteSlice first_path = slice_empty();
    if (config->path_count > 0U) {
        first_path = config->paths[0];
    }
    TRY(setup_terminal(app, first_path));
    if (app_can_show_hint(app, config->path_count)) {
        ws_set_message(app->ws, ":? help, :q quit");
    }
    const u16 rows = app->host.term.rows(app->host.context);
    const u16 cols = app->host.term.cols(app->host.context);
    TRY(composer_create(app->host.allocator, rows, cols, &app->comp));
    *stage = INIT_COMPOSER;
    return STATUS_OK;
}

/**
 * release initialized application resources in strict reverse startup order.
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
        app->host.term.close(app->host.context);
        [[fallthrough]];
    case INIT_EDITOR:
        lsp_shutdown_all(ws_lsp(app->ws), LSP_SHUTDOWN_MS);
        ws_destroy(app->ws);
        app->ws = nullptr;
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
 * open and initialize the POSIX terminal backing the default host port.
 *
 * @param context pointer to TtyHostState, must not be null.
 * @param allocator allocator owning the terminal session handle.
 * @return success when opened, or the first creation or device open error.
 */
[[nodiscard]] static ExecStatus tty_host_open(void* context, Allocator allocator) {
    TtyHostState* state = static_cast(TtyHostState*, context);
    TRY(tty_create(allocator, &state->tty));
    const ExecStatus status = tty_open(state->tty);
    if (status != STATUS_OK) {
        tty_destroy(state->tty);
        state->tty = nullptr;
        return status;
    }
    return STATUS_OK;
}

/**
 * close and release the POSIX terminal owned by the default host port.
 *
 * @param context pointer to TtyHostState, must not be null.
 */
static void tty_host_close(void* context) {
    TtyHostState* state = static_cast(TtyHostState*, context);
    tty_destroy(state->tty);
    state->tty = nullptr;
}

/**
 * report whether standard streams are attached to interactive terminals.
 *
 * @param context unused host context pointer.
 * @return true when both stdin and stdout refer to interactive terminals.
 */
[[nodiscard]] static bool tty_host_interactive(void* context) {
    static_cast(void, context);
    return tty_is_interactive();
}

/**
 * record the file path emitted on SIGBUS crash diagnostics.
 *
 * @param context unused host context pointer.
 * @param path first opened file path slice.
 */
static void tty_host_sigbus(void* context, ByteSlice path) {
    static_cast(void, context);
    tty_set_sigbus(path);
}

/**
 * negotiate alternate screen and terminal capabilities on the POSIX TTY.
 *
 * @param context pointer to TtyHostState, must not be null.
 * @param parser input parser receiving capability query replies.
 * @return success on completion, or the first I/O or parser error.
 */
[[nodiscard]] static ExecStatus tty_host_negotiate(void* context, InputParser* parser) {
    TtyHostState* state = static_cast(TtyHostState*, context);
    return tty_negotiate(state->tty, parser);
}

/**
 * return the current row count of the POSIX terminal session.
 *
 * @param context pointer to TtyHostState, must not be null.
 * @return terminal row count.
 */
[[nodiscard]] static u16 tty_host_rows(void* context) {
    TtyHostState* state = static_cast(TtyHostState*, context);
    return tty_rows(state->tty);
}

/**
 * return the current column count of the POSIX terminal session.
 *
 * @param context pointer to TtyHostState, must not be null.
 * @return terminal column count.
 */
[[nodiscard]] static u16 tty_host_cols(void* context) {
    TtyHostState* state = static_cast(TtyHostState*, context);
    return tty_cols(state->tty);
}

/**
 * return the negotiated Unicode display width mode of the POSIX terminal.
 *
 * @param context pointer to TtyHostState, must not be null.
 * @return negotiated width mode.
 */
[[nodiscard]] static WidthMode tty_host_width(void* context) {
    TtyHostState* state = static_cast(TtyHostState*, context);
    return tty_width_mode(state->tty);
}

/**
 * enable or disable SGR mouse reporting on the POSIX terminal session.
 *
 * @param context pointer to TtyHostState, must not be null.
 * @param enabled true to enable mouse reporting, false to disable.
 * @return success on completion, or STATUS_ERR_IO on write failure.
 */
[[nodiscard]] static ExecStatus tty_host_mouse(void* context, bool enabled) {
    TtyHostState* state = static_cast(TtyHostState*, context);
    return tty_set_mouse(state->tty, enabled);
}

/**
 * write all bytes to the POSIX terminal descriptor.
 *
 * @param context pointer to TtyHostState, must not be null.
 * @param bytes byte slice to transmit.
 * @return success on completion, or STATUS_ERR_IO on write failure.
 */
[[nodiscard]] static ExecStatus tty_host_write(void* context, ByteSlice bytes) {
    TtyHostState* state = static_cast(TtyHostState*, context);
    return tty_write_all(state->tty, bytes);
}

/**
 * drain pending bytes from the POSIX terminal into the input parser.
 *
 * @param context pointer to TtyHostState, must not be null.
 * @param parser input parser receiving terminal bytes.
 * @return success on completion, or the first read or parser error.
 */
[[nodiscard]] static ExecStatus tty_host_read(void* context, InputParser* parser) {
    TtyHostState* state = static_cast(TtyHostState*, context);
    return tty_read_input(state->tty, parser);
}

/**
 * wait for POSIX terminal readiness, signals, or extra subsystem descriptors.
 *
 * @param context pointer to TtyHostState, must not be null.
 * @param extra optional array of subsystem poll entries.
 * @param extra_count number of entries in extra.
 * @param timeout_ms maximum wait in milliseconds, or negative for unbounded.
 * @param out_flags output receiving TTY_POLL_* readiness flags.
 * @return success on completion, or the first poll or signal error.
 */
[[nodiscard]] static ExecStatus tty_host_poll(
    void* context,
    PollEntry* extra,
    u32 extra_count,
    i32 timeout_ms,
    u32* out_flags
) {
    TtyHostState* state = static_cast(TtyHostState*, context);
    return tty_poll(state->tty, extra, extra_count, timeout_ms, out_flags);
}

/**
 * read the POSIX monotonic clock in nanoseconds.
 *
 * @param context unused host context pointer.
 * @return monotonic timestamp in nanoseconds.
 */
[[nodiscard]] static u64 tty_host_now(void* context) {
    static_cast(void, context);
    return fs_monotonic_ns();
}

/**
 * build the default POSIX TTY host port bound to caller-owned terminal state.
 *
 * @param state caller-owned TtyHostState outliving the app loop, must not be null.
 * @return populated AppHostPort backed by POSIX TTY, monotonic clock, and heap allocator.
 */
[[nodiscard]] static AppHostPort app_host_tty(TtyHostState* state) {
    assert(state != nullptr);
    return (AppHostPort){
        .context = state,
        .allocator = allocator_heap(),
        .term = {
            .open = tty_host_open,
            .close = tty_host_close,
            .is_interactive = tty_host_interactive,
            .set_sigbus = tty_host_sigbus,
            .negotiate = tty_host_negotiate,
            .rows = tty_host_rows,
            .cols = tty_host_cols,
            .width_mode = tty_host_width,
            .set_mouse = tty_host_mouse,
        },
        .io = {
            .write_all = tty_host_write,
            .read_input = tty_host_read,
            .poll = tty_host_poll,
        },
        .clock = {
            .now_ns = tty_host_now,
        },
    };
}

/**
 * initialize and run the editor loop exclusively through the supplied host port.
 *
 * @param config startup configuration and initial file paths, must not be null.
 * @param host fully populated host environment port, must not be null.
 * @return success on normal quit, or the first fatal startup or runtime error.
 */
[[nodiscard]] ExecStatus app_run_with_host(const AppConfig* config, const AppHostPort* host) {
    assert(config != nullptr);
    assert(config->path_count == 0U || config->paths != nullptr);
    assert(app_host_valid(host));

    App app = { .host = *host };
    InitStage stage = INIT_NONE;
    ExecStatus status = init_app(&app, &stage, config);
    if (status == STATUS_OK) {
        status = event_loop(&app);
    }
    destroy_app(&app, stage);
    return status;
}

/**
 * initialize the editor with explicit configuration options, run the
 * interactive event loop, and clean up all acquired resources on exit.
 *
 * @param config startup configuration and initial file paths, must not be null.
 * @return success on normal quit, or the first fatal startup or runtime error.
 */
[[nodiscard]] ExecStatus app_run_config(const AppConfig* config) {
    TtyHostState state = { 0 };
    const AppHostPort host = app_host_tty(&state);
    return app_run_with_host(config, &host);
}

/**
 * run the editor using default configuration discovery and loading behavior.
 *
 * @param paths initial file paths to open, required when at least one path is provided.
 * @param count number of initial file paths.
 * @return success on normal quit, or the first fatal startup or runtime error.
 */
[[nodiscard]] ExecStatus app_run(const ByteSlice* paths, u32 count) {
    const AppConfig config = {
        .paths = paths,
        .path_count = count,
        .rc_path = slice_empty(),
        .languages_path = slice_empty(),
        .skip_rc = false,
        .skip_languages = false,
    };
    return app_run_config(&config);
}

/**
 * return a human-readable diagnostic string describing an execution status.
 *
 * @param status execution status value to format.
 * @return static NUL-terminated error description.
 */
[[nodiscard]] static const char* status_text(ExecStatus status) {
    switch (status) {
    case STATUS_OK:
        return "ok";
    case STATUS_ERR_OOM:
        return "out of memory";
    case STATUS_ERR_IO:
        return "I/O error";
    case STATUS_ERR_INVALID:
        return "invalid argument or not a regular file";
    case STATUS_ERR_NOT_FOUND:
        return "not found";
    case STATUS_ERR_OVERFLOW:
        return "overflow";
    case STATUS_ERR_BUSY:
        return "busy";
    case STATUS_ERR_CONFLICT:
        return "conflict";
    case STATUS_ERR_UNSUPPORTED:
        return "safe publication unsupported";
    }
    return "unknown error";
}

/**
 * parse one CLI flag value into rc_path/skip_rc or languages_path/skip_languages.
 *
 * @param value raw NUL-terminated argument following the flag.
 * @param out_path destination receiving path slice or empty when NONE.
 * @param out_skip destination receiving true when value equals NONE.
 */
static void parse_config_arg(const char* value, ByteSlice* out_path, bool* out_skip) {
    if (strcmp(value, "NONE") == 0) {
        *out_skip = true;
        *out_path = slice_empty();
        return;
    }
    *out_skip = false;
    *out_path = slice_from_cstr(value);
}

/**
 * report whether one argument names a supported help flag.
 *
 * @param argument null-terminated process argument.
 * @return true for long or short help flags.
 */
[[nodiscard]] static bool cli_is_help(const char* argument) {
    return strcmp(argument, "--help") == 0 || strcmp(argument, "-h") == 0;
}

/**
 * report whether an argument has option syntax before the literal separator.
 *
 * @param argument null-terminated process argument.
 * @param end_of_flags true after the literal separator.
 * @return true for an unrecognized option-shaped argument.
 */
[[nodiscard]] static bool cli_is_unknown(const char* argument, bool end_of_flags) {
    if (end_of_flags) {
        return false;
    }
    if (argument[0] != '-') {
        return false;
    }
    if (argument[1] == '\0') {
        return false;
    }
    return true;
}

/**
 * parse one argv entry into CliState, advancing index when a flag consumes a value.
 *
 * @param state mutable CLI parser state.
 * @param argument_count total argv entry count.
 * @param argument_values argv array.
 * @param index current argv index pointer, incremented when consuming a flag value.
 * @return true when parsing should continue, false on usage error.
 */
[[nodiscard]] static bool parse_one_arg(
    CliState* state,
    int argument_count,
    char** argument_values,
    int* index
) {
    const char* current = argument_values[*index];
    if (!state->end_of_flags && strcmp(current, "--") == 0) {
        state->end_of_flags = true;
        return true;
    }
    if (!state->end_of_flags && cli_is_help(current)) {
        state->show_help = true;
        return true;
    }
    if (!state->end_of_flags && strcmp(current, "--version") == 0) {
        state->show_version = true;
        return true;
    }
    if (!state->end_of_flags && strcmp(current, "-u") == 0) {
        if (*index + 1 >= argument_count) {
            state->error_message = "novus: -u requires an argument\n";
            return false;
        }
        *index += 1;
        parse_config_arg(argument_values[*index], &state->rc_path, &state->skip_rc);
        return true;
    }
    bool is_lang_flag = strcmp(current, "-L") == 0 || strcmp(current, "--languages") == 0;
    if (!state->end_of_flags && is_lang_flag) {
        if (*index + 1 >= argument_count) {
            state->error_message = "novus: -L requires an argument\n";
            return false;
        }
        *index += 1;
        state->has_languages_flag = true;
        parse_config_arg(
            argument_values[*index], &state->languages_path, &state->skip_languages_flag
        );
        return true;
    }
    if (cli_is_unknown(current, state->end_of_flags)) {
        state->error_message = "novus: unknown option\n";
        return false;
    }
    state->paths[state->path_count] = slice_from_cstr(current);
    state->path_count += 1U;
    return true;
}

/**
 * parse process arguments into an AppConfig using caller-provided path storage.
 *
 * @param argument_count process argument count.
 * @param argument_values process argument vector.
 * @param paths caller array holding up to argument_count path slices.
 * @param out_result destination receiving configuration, informational flags,
 * and a static usage error string on failure.
 * @return success on valid arguments, or invalid status on usage errors.
 */
[[nodiscard]] static ExecStatus cli_parse(
    int argument_count,
    char** argument_values,
    ByteSlice* paths,
    CliResult* out_result
) {
    CliState state = {
        .paths = paths,
        .rc_path = slice_empty(),
        .languages_path = slice_empty(),
    };
    for (int index = 1; index < argument_count; index += 1) {
        if (!parse_one_arg(&state, argument_count, argument_values, &index)) {
            out_result->error_message = state.error_message;
            return STATUS_ERR_INVALID;
        }
    }
    bool skip_languages = state.skip_rc;
    if (state.has_languages_flag) {
        skip_languages = state.skip_languages_flag;
    }
    out_result->config = (AppConfig){
        .paths = state.paths,
        .path_count = state.path_count,
        .rc_path = state.rc_path,
        .languages_path = state.languages_path,
        .skip_rc = state.skip_rc,
        .skip_languages = skip_languages,
    };
    out_result->show_help = state.show_help;
    out_result->show_version = state.show_version;
    return STATUS_OK;
}

/**
 * execute the full editor CLI entry point including terminal interactivity verification, runtime
 * initialization, argument parsing, execution, and human-readable error reporting.
 *
 * @param argument_count process argument count.
 * @param argument_values process argument vector.
 * @return zero on informational or normal exit, two on usage errors, or one
 * on terminal or runtime failure.
 */
[[nodiscard]] int app_main(int argument_count, char** argument_values) {
    u32 max_paths = 0U;
    if (argument_count > 1) {
        max_paths = static_cast(u32, argument_count - 1);
    }
    u64 bytes = static_cast(u64, max_paths) * static_cast(u64, sizeof(ByteSlice));
    Arena* args_arena = nullptr;
    void* raw = nullptr;
    ExecStatus status = arena_create(ARGS_MIN_BLOCK + bytes, &args_arena);
    if (status == STATUS_OK) {
        status = arena_alloc(args_arena, bytes + 1U, 8U, &raw);
    }
    if (status != STATUS_OK) {
        arena_destroy(args_arena);
        fputs("novus: out of memory\n", stderr);
        return 1;
    }
    CliResult cli_result = { 0 };
    ByteSlice* paths = raw;
    status = cli_parse(argument_count, argument_values, paths, &cli_result);
    if (status != STATUS_OK) {
        arena_destroy(args_arena);
        fputs(cli_result.error_message, stderr);
        return 2;
    }
    if (cli_result.show_help) {
        arena_destroy(args_arena);
        fputs("usage: novus [-u <rc>|NONE] [-L <languages.toml>|NONE] [--] [file...]\n", stdout);
        fputs("       novus --help | --version\n", stdout);
        return 0;
    }
    if (cli_result.show_version) {
        arena_destroy(args_arena);
        printf("novus %s\n", NOVUS_VERSION);
        return 0;
    }
    if (!tty_is_interactive()) {
        arena_destroy(args_arena);
        fputs("novus: stdin and stdout must be a terminal\n", stderr);
        return 1;
    }
    grammar_runtime_init();
    toml_runtime_init();

    status = app_run_config(&cli_result.config);
    arena_destroy(args_arena);
    if (status != STATUS_OK) {
        fprintf(stderr, "novus: %s\n", status_text(status));
        return 1;
    }
    return 0;
}
