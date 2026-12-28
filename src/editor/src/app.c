/*
 * author: Walter Linhares
 * created: 2026-09-26
 * modified: 2026-12-28
 */
#include "editor/app.h"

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
#include "editor/config_bridge.h"
#include "editor/editor.h"
#include "editor/filter.h"
#include "editor/gitsigns.h"
#include "editor/grammar_install.h"
#include "editor/job.h"
#include "editor/relex.h"
#include "editor/render.h"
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

constexpr u64 FRAME_ARENA_BLOCK = 1ULL << 20;
constexpr u64 ARGS_MIN_BLOCK = 4096ULL;
constexpr u64 NS_PER_MS = 1000000ULL;
constexpr u64 ESC_TIMEOUT_NS = 30ULL * NS_PER_MS;
constexpr u16 INITIAL_ROWS = 24U;
constexpr u16 INITIAL_COLS = 80U;
constexpr u32 FILTER_POLL_CAP = 3U * FILTER_JOBS_MAX;
constexpr u32 APP_POLL_CAP = FILTER_POLL_CAP + LSP_POLL_CAP + GINST_POLL_CAP + GSIGNS_POLL_CAP;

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
    Arena* frame;
    Workspace ws;
    TtySession* tty;
    InputParser* parser;
    ScreenComposer* comp;
    ByteBuffer* ansi;
    TaskScheduler* sched;
    u64 esc_deadline_ns;
} App;

typedef struct {
    ByteSlice* paths;
    u32 path_count;
    ByteSlice rc_path;
    ByteSlice languages_path;
    bool skip_rc;
    bool has_languages_flag;
    bool skip_languages_flag;
    bool end_of_flags;
    const char* error_message;
} CliState;

/**
 * drain queued input events and dispatch them to the editor until empty or quit.
 *
 * arms or clears the standalone escape key deadline depending on whether an
 * incomplete escape prefix remains in the parser.
 *
 * @param app active application state, must not be null.
 * @return success on completion, or the first parser or editor dispatch error.
 */
[[nodiscard]] static ExecStatus drain_events(App* app) {
    assert(app != nullptr);

    while (true) {
        InputEvent event = { 0 };
        bool has_event = false;
        TRY(input_parser_next(app->parser, &event, &has_event));
        if (!has_event) {
            break;
        }
        TRY(editor_handle_event(&app->ws, &event, fs_monotonic_ns(), app->frame));
        if (app->ws.quit_requested) {
            return STATUS_OK;
        }
    }

    if (!input_parser_has_pending_esc(app->parser)) {
        app->esc_deadline_ns = 0U;
        return STATUS_OK;
    }
    if (app->esc_deadline_ns == 0U) {
        app->esc_deadline_ns = fs_monotonic_ns() + ESC_TIMEOUT_NS;
    }
    return STATUS_OK;
}

/**
 * dispatch a pending standalone escape key once its disambiguation deadline
 * has elapsed.
 *
 * @param app active application state, must not be null.
 * @return success if nothing was due or dispatch succeeded, otherwise an error.
 */
[[nodiscard]] static ExecStatus flush_pending_esc(App* app) {
    assert(app != nullptr);

    if (app->esc_deadline_ns == 0U) {
        return STATUS_OK;
    }
    const u64 now_ns = fs_monotonic_ns();
    if (now_ns < app->esc_deadline_ns) {
        return STATUS_OK;
    }

    app->esc_deadline_ns = 0U;
    InputEvent event = { 0 };
    bool has_event = false;
    TRY(input_parser_flush_esc_timeout(app->parser, &event, &has_event));
    if (!has_event) {
        return STATUS_OK;
    }
    return editor_handle_event(&app->ws, &event, now_ns, app->frame);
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
    if (second_ms < 0) {
        return first_ms;
    }
    if (first_ms < second_ms) {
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

    return workspace->options.ui.clock && workspace->options.ui.powerline;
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
    if (clock_local_minute_of_day(&minute) != STATUS_OK) {
        return false;
    }
    const i32 current_minute = static_cast(i32, minute);
    if (current_minute == workspace->clock_minute) {
        return false;
    }
    workspace->clock_minute = current_minute;
    return true;
}

/**
 * report whether cooperative background tasks, jobs, or syntax work are queued.
 *
 * @param app active application state, must not be null.
 * @return true when the next poll should return immediately.
 */
[[nodiscard]] static bool has_immediate_work(const App* app) {
    if (scheduler_has_active(app->sched) || editor_has_jobs(&app->ws)) {
        return true;
    }
    return editor_has_syntax_work(&app->ws);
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

    const u64 now_ns = fs_monotonic_ns();
    i32 timeout_ms = editor_poll_timeout_ms(&app->ws);
    timeout_ms = earliest_timeout(timeout_ms, lsp_poll_timeout_ms(&app->ws.lsp));
    timeout_ms = earliest_timeout(timeout_ms, ginst_poll_timeout_ms(&app->ws));
    timeout_ms = earliest_timeout(timeout_ms, gsigns_poll_timeout_ms(&app->ws, now_ns));
    timeout_ms = earliest_timeout(
        timeout_ms, config_format_timeout_ms(config_bridge_port_const(&app->ws), now_ns)
    );
    if (clock_visible(&app->ws)) {
        timeout_ms = earliest_timeout(timeout_ms, narrow_i32(clock_ms_until_next_minute()));
    }

    const i32 idle_ms = earliest_timeout(editor_idle_timeout_ms(&app->ws, now_ns), timeout_ms);
    if (app->esc_deadline_ns == 0U) {
        return idle_ms;
    }

    i32 escape_ms = 0;
    if (now_ns < app->esc_deadline_ns) {
        const u64 remaining_ns = app->esc_deadline_ns - now_ns;
        const u64 rounded_ms = (remaining_ns + (NS_PER_MS - 1ULL)) / NS_PER_MS;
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

    const ByteSlice output = ws_output(&app->ws);
    if (output.len == 0U) {
        return STATUS_OK;
    }
    const ExecStatus status = tty_write_all(app->tty, output);
    ws_clear_output(&app->ws);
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
    TRY(render_workspace(&app->ws, composer_back(app->comp), app->frame, &cursor));
    CursorSpec spec = {
        .row = cursor.row,
        .column = cursor.col,
        .shape = render_cursor_shape(&app->ws),
        .visible = cursor.visible,
    };
    TRY(composer_flush(app->comp, spec, app->ansi));
    return tty_write_all(app->tty, byte_buffer_slice(app->ansi));
}

/**
 * propagate the current terminal dimensions to workspace and screen composer.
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
 * synchronize mouse mode, refresh clock, render when dirty, and tick LSP.
 *
 * @param app active application state, must not be null.
 * @param needs_render dirty flag cleared on render and set on clock change.
 * @return success on completion, or the first terminal, render, or server error.
 */
[[nodiscard]] static ExecStatus present_frame(App* app, bool* needs_render) {
    assert(app != nullptr);
    assert(needs_render != nullptr);

    TRY(tty_set_mouse(app->tty, app->ws.options.ui.mouse));
    if (refresh_clock(&app->ws)) {
        *needs_render = true;
    }
    if (!*needs_render) {
        return STATUS_OK;
    }
    TRY(render_frame(app));
    *needs_render = false;
    if (!lsp_has_servers(&app->ws.lsp)) {
        return STATUS_OK;
    }
    return lsp_tick(&app->ws.lsp);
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

    u32 count = editor_poll_fds(&app->ws, entries, FILTER_POLL_CAP);
    assert(count <= FILTER_POLL_CAP);
    *filter_count = count;

    const u32 lsp_count = lsp_poll_fds(&app->ws.lsp, entries + count, LSP_POLL_CAP);
    assert(lsp_count <= LSP_POLL_CAP);
    count += lsp_count;

    const u32 installer_count = ginst_poll_fds(&app->ws, entries + count, GINST_POLL_CAP);
    assert(installer_count <= GINST_POLL_CAP);
    count += installer_count;

    const u32 signs_count = gsigns_poll_fds(&app->ws, entries + count, GSIGNS_POLL_CAP);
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
    if (format_state_phase(app->ws.fmtsave) == FMTSAVE_IDLE) {
        return STATUS_OK;
    }
    status = config_format_service(config_bridge_port(&app->ws), app->frame, fs_monotonic_ns());
    if (format_state_phase(app->ws.fmtsave) == FMTSAVE_IDLE) {
        *needs_render = true;
    }
    return status;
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

    if ((flags & TTY_POLL_RESIZED) != 0U) {
        *needs_render = true;
        TRY(apply_resize(app));
    }
    if ((flags & TTY_POLL_INPUT) != 0U) {
        app->esc_deadline_ns = 0U;
        *needs_render = true;
        TRY(tty_read_input(app->tty, app->parser));
        TRY(drain_events(app));
    }
    TRY(flush_pending_esc(app));
    if ((flags & TTY_POLL_TIMEOUT) == 0U) {
        return STATUS_OK;
    }
    const bool was_open = ws_focused_buffer_const(&app->ws)->group_open;
    const bool was_popup = app->ws.comp.open;
    TRY(editor_tick(&app->ws, fs_monotonic_ns()));
    const bool closed_group = was_open && !ws_focused_buffer_const(&app->ws)->group_open;
    if (closed_group || was_popup != app->ws.comp.open) {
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

    if (editor_has_jobs(&app->ws)) {
        *needs_render = true;
        TRY(editor_run_jobs(&app->ws, fs_monotonic_ns(), DEFAULT_STEP_BUDGET_NS));
    }
    if (editor_has_syntax_work(&app->ws)) {
        *needs_render = true;
        TRY(editor_run_syntax(&app->ws, fs_monotonic_ns(), DEFAULT_STEP_BUDGET_NS));
    }
    if (scheduler_has_active(app->sched)) {
        if (scheduler_run_tick(app->sched, DEFAULT_STEP_BUDGET_NS) > 0U) {
            *needs_render = true;
        }
    }
    return STATUS_OK;
}

/**
 * run the main interactive editor loop until quit is requested or error occurs.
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
        u32 filter_count = 0U;
        const u32 poll_count = collect_descriptors(app, entries, &filter_count);
        u32 flags = 0U;
        status = tty_poll(app->tty, entries, poll_count, poll_timeout_ms(app), &flags);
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

    tty_set_sigbus_path(first_path);
    TRY(tty_negotiate(app->tty, app->parser));
    if (!app->ws.options.width_mode_overridden) {
        ws_set_width_mode(&app->ws, tty_width_mode(app->tty));
    }
    ws_resize(&app->ws, tty_rows(app->tty), tty_cols(app->tty));
    return STATUS_OK;
}

/**
 * allocate foundational frame arena, input parser, output buffer, and scheduler.
 *
 * @param app zero-initialized application state.
 * @return success when all base resources are initialized, or allocation error.
 */
[[nodiscard]] static ExecStatus init_base(App* app) {
    TRY(arena_create(FRAME_ARENA_BLOCK, &app->frame));
    ExecStatus status = input_parser_create(allocator_heap(), &app->parser);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator_heap(), 0U, &app->ansi);
    }
    if (status == STATUS_OK) {
        status = scheduler_create(allocator_heap(), &app->sched);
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
 * initialize all application subsystems in dependency order and record the
 * highest completed stage for deterministic reverse teardown.
 *
 * @param app zero-initialized application state, must not be null.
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
    TRY(ws_open_all(&app->ws, app->frame, open_spec));
    *stage = INIT_EDITOR;
    arena_reset(app->frame);

    const ConfigLoadSpec load_spec = {
        .languages_path = config->languages_path,
        .rc_path = config->rc_path,
        .skip_rc = config->skip_rc,
        .skip_languages = config->skip_languages,
    };
    ExecStatus status = config_load(config_bridge_port(&app->ws), app->frame, &load_spec);
    if (config_fatal(status, config->rc_path.len > 0U)) {
        return status;
    }
    arena_reset(app->frame);

    TRY(tty_create(allocator_heap(), &app->tty));
    status = tty_open(app->tty);
    if (status != STATUS_OK) {
        tty_destroy(app->tty);
        app->tty = nullptr;
        return status;
    }
    *stage = INIT_TTY;

    ByteSlice first_path = slice_empty();
    if (config->path_count > 0U) {
        first_path = config->paths[0];
    }
    TRY(setup_terminal(app, first_path));
    TRY(composer_create(allocator_heap(), tty_rows(app->tty), tty_cols(app->tty), &app->comp));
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
 * initialize the editor with explicit configuration options, run the
 * interactive event loop, and clean up all acquired resources on exit.
 *
 * @param config startup configuration and initial file paths, must not be null.
 * @return success on normal quit, or the first fatal startup or runtime error.
 */
[[nodiscard]] ExecStatus app_run_config(const AppConfig* config) {
    assert(config != nullptr);
    assert(config->path_count == 0U || config->paths != nullptr);

    App app = { 0 };
    InitStage stage = INIT_NONE;
    ExecStatus status = init_app(&app, &stage, config);
    if (status == STATUS_OK) {
        status = event_loop(&app);
    }
    destroy_app(&app, stage);
    return status;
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
 * @param out_config destination receiving populated configuration.
 * @param out_error destination receiving a static usage error string on failure.
 * @return success on valid arguments, or invalid status on usage errors.
 */
[[nodiscard]] static ExecStatus cli_parse(
    int argument_count,
    char** argument_values,
    ByteSlice* paths,
    AppConfig* out_config,
    const char** out_error
) {
    CliState state = {
        .paths = paths,
        .rc_path = slice_empty(),
        .languages_path = slice_empty(),
    };
    for (int index = 1; index < argument_count; index += 1) {
        if (!parse_one_arg(&state, argument_count, argument_values, &index)) {
            *out_error = state.error_message;
            return STATUS_ERR_INVALID;
        }
    }
    bool skip_languages = state.skip_rc;
    if (state.has_languages_flag) {
        skip_languages = state.skip_languages_flag;
    }
    *out_config = (AppConfig){
        .paths = state.paths,
        .path_count = state.path_count,
        .rc_path = state.rc_path,
        .languages_path = state.languages_path,
        .skip_rc = state.skip_rc,
        .skip_languages = skip_languages,
    };
    return STATUS_OK;
}

/**
 * execute the full editor CLI entry point including terminal interactivity
 * verification, runtime initialization, argument parsing, execution, and
 * human-readable error reporting.
 *
 * @param argument_count process argument count.
 * @param argument_values process argument vector.
 * @return zero on normal exit, or one on usage, terminal, or runtime failure.
 */
[[nodiscard]] int app_main(int argument_count, char** argument_values) {
    if (!tty_is_stdio_interactive()) {
        fputs("novus: stdin and stdout must be a terminal\n", stderr);
        return 1;
    }
    grammar_runtime_init();
    toml_runtime_init();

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

    AppConfig config = { 0 };
    const char* error_message = nullptr;
    ByteSlice* paths = raw;
    status = cli_parse(argument_count, argument_values, paths, &config, &error_message);
    if (status != STATUS_OK) {
        arena_destroy(args_arena);
        fputs(error_message, stderr);
        return 1;
    }

    status = app_run_config(&config);
    arena_destroy(args_arena);
    if (status != STATUS_OK) {
        fprintf(stderr, "novus: %s\n", status_text(status));
        return 1;
    }
    return 0;
}
