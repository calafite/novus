/*
 * author: Walter Linhares
 * created: 2026-09-26
 * modified: 2026-12-10
 */
#include "editor/app.h"

#include "config/config.h"
#include "core/arena.h"
#include "core/clock.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/scheduler.h"
#include "core/slice.h"
#include "core/tty.h"
#include "core/types.h"
#include "editor/editor.h"
#include "editor/ex.h"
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

#include <stdint.h>

constexpr uint64_t FRAME_ARENA_BLOCK = 1ULL << 20;
constexpr uint64_t ESC_TIMEOUT_NS = 30ULL * 1000000ULL;
constexpr uint16_t INITIAL_ROWS = 24;
constexpr uint16_t INITIAL_COLS = 80;
constexpr uint32_t FILTER_POLL_CAP = 3U * FILTER_JOBS_MAX;
constexpr uint32_t APP_POLL_CAP = FILTER_POLL_CAP + LSP_POLL_CAP + GINST_POLL_CAP + GSIGNS_POLL_CAP;

static_assert(APP_POLL_CAP <= PROC_POLL_MAX - 2U, "filter and lsp descriptors must fit one poll");

typedef struct {
    Arena frame;
    Workspace ws;
    TtySession tty;
    InputParser parser;
    ScreenComposer comp;
    HeapBuf ansi;
    TaskScheduler sched;
    uint64_t esc_deadline_ns;
} App;

static ExecStatus drain_events(App* app) {
    for (;;) {
        InputEvent ev = { 0 };
        bool has_event = false;
        ExecStatus st = input_parser_next(&app->parser, &ev, &has_event);
        if (st != STATUS_OK) {
            return st;
        }
        if (!has_event) {
            break;
        }
        st = editor_handle_event(&app->ws, &ev, fs_monotonic_ns(), &app->frame);
        if (st != STATUS_OK) {
            return st;
        }
        if (app->ws.quit_requested) {
            return STATUS_OK;
        }
    }
    if (input_parser_has_pending_esc(&app->parser)) {
        if (app->esc_deadline_ns == 0) {
            app->esc_deadline_ns = fs_monotonic_ns() + ESC_TIMEOUT_NS;
        }
    } else {
        app->esc_deadline_ns = 0;
    }
    return STATUS_OK;
}

static ExecStatus flush_pending_esc(App* app) {
    if (app->esc_deadline_ns == 0 || fs_monotonic_ns() < app->esc_deadline_ns) {
        return STATUS_OK;
    }
    app->esc_deadline_ns = 0;
    InputEvent ev = { 0 };
    bool has_event = false;
    ExecStatus st = input_parser_flush_esc_timeout(&app->parser, &ev, &has_event);
    if (st != STATUS_OK || !has_event) {
        return st;
    }
    return editor_handle_event(&app->ws, &ev, fs_monotonic_ns(), &app->frame);
}

static int32_t earliest_timeout(int32_t a, int32_t b) {
    if (a < 0) {
        return b;
    }
    if (b < 0) {
        return a;
    }
    return a < b ? a : b;
}

static bool clock_visible(const Workspace* ws) {
    return ws->options.ui.clock && ws->options.ui.powerline;
}

static bool refresh_clock(Workspace* ws) {
    uint16_t minute = 0;
    if (!clock_visible(ws) || clock_local_minute_of_day(&minute) != STATUS_OK
        || (int32_t)minute == ws->clock_minute) {
        return false;
    }
    ws->clock_minute = (int32_t)minute;
    return true;
}

static int32_t poll_timeout_ms(const App* app) {
    int32_t filter_ms = editor_poll_timeout_ms(&app->ws);
    if (scheduler_has_active(&app->sched) || editor_has_jobs(&app->ws)
        || editor_has_syntax_work(&app->ws)) {
        return 0;
    }
    uint64_t now = fs_monotonic_ns();
    filter_ms = earliest_timeout(filter_ms, lsp_poll_timeout_ms(&app->ws));
    filter_ms = earliest_timeout(filter_ms, ginst_poll_timeout_ms(&app->ws));
    filter_ms = earliest_timeout(filter_ms, gsigns_poll_timeout_ms(&app->ws, now));
    filter_ms = earliest_timeout(filter_ms, config_format_timeout_ms(&app->ws, now));
    if (clock_visible(&app->ws)) {
        filter_ms = earliest_timeout(filter_ms, i32_from_u64(clock_ms_until_next_minute()));
    }
    int32_t idle_ms = earliest_timeout(editor_idle_timeout_ms(&app->ws, now), filter_ms);
    if (app->esc_deadline_ns == 0) {
        return idle_ms;
    }
    int32_t esc_ms = 0;
    if (now < app->esc_deadline_ns) {
        esc_ms = i32_from_u64((app->esc_deadline_ns - now + 999999ULL) / 1000000ULL);
    }
    return idle_ms < 0 || esc_ms < idle_ms ? esc_ms : idle_ms;
}

static ExecStatus flush_editor_output(App* app) {
    ByteSlice out = ws_output(&app->ws);
    if (out.len == 0) {
        return STATUS_OK;
    }
    ExecStatus st = tty_write_all(&app->tty, out);
    ws_clear_output(&app->ws);
    return st;
}

static ExecStatus render_frame(App* app) {
    ExecStatus out_st = flush_editor_output(app);
    if (out_st != STATUS_OK) {
        return out_st;
    }
    composer_begin_frame(&app->comp);
    RenderCursor cursor = { 0 };
    ExecStatus st = render_workspace(&app->ws, &app->comp.back, &app->frame, &cursor);
    if (st != STATUS_OK) {
        return st;
    }
    st = composer_flush(
        &app->comp, cursor.row, cursor.col, render_cursor_shape(&app->ws), cursor.visible,
        &app->ansi
    );
    if (st != STATUS_OK) {
        return st;
    }
    return tty_write_all(&app->tty, slice_from_parts(app->ansi.data, app->ansi.len));
}

static ExecStatus apply_resize(App* app) {
    ws_resize(&app->ws, app->tty.rows, app->tty.cols);
    return composer_resize(&app->comp, app->tty.rows, app->tty.cols);
}

static ExecStatus event_loop(App* app) {
    bool needs_render = true;
    ExecStatus st = drain_events(app);
    while (st == STATUS_OK && !app->ws.quit_requested) {
        arena_reset(&app->frame);
        st = tty_set_mouse(&app->tty, app->ws.options.ui.mouse);
        if (st != STATUS_OK) {
            break;
        }
        needs_render = refresh_clock(&app->ws) || needs_render;
        if (needs_render) {
            st = render_frame(app);
            if (st != STATUS_OK) {
                break;
            }
            needs_render = false;
            if (lsp_has_servers(&app->ws)) {
                st = lsp_tick(&app->ws);
                if (st != STATUS_OK) {
                    break;
                }
            }
        }
        PollEntry filter_fds[APP_POLL_CAP];
        uint32_t filter_count = editor_poll_fds(&app->ws, filter_fds, FILTER_POLL_CAP);
        uint32_t poll_count =
            filter_count + lsp_poll_fds(&app->ws, filter_fds + filter_count, LSP_POLL_CAP);
        poll_count += ginst_poll_fds(&app->ws, filter_fds + poll_count, GINST_POLL_CAP);
        poll_count += gsigns_poll_fds(&app->ws, filter_fds + poll_count, GSIGNS_POLL_CAP);
        uint32_t flags = 0;
        st = tty_poll(&app->tty, filter_fds, poll_count, poll_timeout_ms(app), &flags);
        if (st != STATUS_OK) {
            break;
        }
        if (editor_has_filter(&app->ws)) {
            bool filter_changed = false;
            st = editor_handle_poll(&app->ws, filter_fds, filter_count, &filter_changed);
            needs_render = needs_render || filter_changed;
            if (st != STATUS_OK) {
                break;
            }
        }
        if (ginst_has_active(&app->ws)) {
            bool ginst_changed = false;
            st = ginst_handle_poll(&app->ws, &app->frame, &ginst_changed);
            needs_render = needs_render || ginst_changed;
            if (st != STATUS_OK) {
                break;
            }
        }
        if (lsp_has_servers(&app->ws)) {
            bool lsp_changed = false;
            st = lsp_handle_poll(&app->ws, &lsp_changed);
            needs_render = needs_render || lsp_changed;
            if (st != STATUS_OK) {
                break;
            }
        }
        bool signs_changed = false;
        st = gsigns_service(&app->ws, &app->frame, fs_monotonic_ns(), &signs_changed);
        needs_render = needs_render || signs_changed;
        if (st != STATUS_OK) {
            break;
        }
        if (st == STATUS_OK && app->ws.fmtsave.phase != FMTSAVE_IDLE) {
            st = config_format_service(&app->ws, &app->frame, fs_monotonic_ns());
            needs_render = needs_render || app->ws.fmtsave.phase == FMTSAVE_IDLE;
        }
        if ((flags & TTY_POLL_RESIZED) != 0) {
            st = apply_resize(app);
            needs_render = true;
        }
        if (st == STATUS_OK && (flags & TTY_POLL_INPUT) != 0) {
            app->esc_deadline_ns = 0;
            st = tty_read_input(&app->tty, &app->parser);
            if (st == STATUS_OK) {
                st = drain_events(app);
            }
            needs_render = true;
        }
        if (st == STATUS_OK) {
            st = flush_pending_esc(app);
        }
        if (st == STATUS_OK && (flags & TTY_POLL_TIMEOUT) != 0) {
            bool was_open = ws_focused_buffer_const(&app->ws)->group_open;
            bool was_popup = app->ws.comp.open;
            st = editor_tick(&app->ws, fs_monotonic_ns());
            bool closed_group = was_open && !ws_focused_buffer_const(&app->ws)->group_open;
            if (st == STATUS_OK && (closed_group || was_popup != app->ws.comp.open)) {
                needs_render = true;
            }
        }
        if (st == STATUS_OK && editor_has_jobs(&app->ws)) {
            st = editor_run_jobs(&app->ws, fs_monotonic_ns(), DEFAULT_STEP_BUDGET_NS);
            needs_render = true;
        }
        if (st == STATUS_OK && editor_has_syntax_work(&app->ws)) {
            st = editor_run_syntax(&app->ws, fs_monotonic_ns(), DEFAULT_STEP_BUDGET_NS);
            needs_render = true;
        }
        if (st == STATUS_OK && scheduler_has_active(&app->sched)) {
            if (scheduler_run_tick(&app->sched, DEFAULT_STEP_BUDGET_NS) > 0) {
                needs_render = true;
            }
        }
    }
    return st;
}

[[nodiscard]] ExecStatus app_run_with_config(
    const ByteSlice* paths,
    uint32_t count,
    ByteSlice rc_path,
    ByteSlice languages_path,
    bool skip_rc,
    bool skip_languages
) {
    ByteSlice first = count > 0 ? paths[0] : slice_empty();
    App app = { 0 };
    bool editor_ready = false;
    bool tty_ready = false;
    bool comp_ready = false;

    ExecStatus st = arena_init(&app.frame, FRAME_ARENA_BLOCK);
    if (st != STATUS_OK) {
        return st;
    }
    input_parser_init(&app.parser);
    heap_buf_init(&app.ansi);
    scheduler_init(&app.sched);

    st = ws_open_all(&app.ws, &app.frame, paths, count, INITIAL_ROWS, INITIAL_COLS);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    editor_ready = true;
    arena_reset(&app.frame);

    st = config_load(&app.ws, &app.frame, languages_path, rc_path, skip_rc, skip_languages);
    if (st == STATUS_ERR_OOM
        || (rc_path.len > 0 && (st == STATUS_ERR_NOT_FOUND || st == STATUS_ERR_IO))) {
        goto cleanup;
    }
    st = STATUS_OK;
    arena_reset(&app.frame);

    st = tty_open(&app.tty);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    tty_ready = true;
    tty_set_sigbus_path(first);

    st = tty_negotiate(&app.tty, &app.parser);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    if (!app.ws.options.width_mode_overridden) {
        ws_set_width_mode(&app.ws, app.tty.width_mode);
    }
    ws_resize(&app.ws, app.tty.rows, app.tty.cols);

    st = composer_init(&app.comp, app.tty.rows, app.tty.cols);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    comp_ready = true;

    st = event_loop(&app);

cleanup:
    if (comp_ready) {
        composer_destroy(&app.comp);
    }
    if (tty_ready) {
        tty_close(&app.tty);
    }
    if (editor_ready) {
        lsp_shutdown_all(&app.ws, LSP_SHUTDOWN_MS);
        ws_destroy(&app.ws);
    }
    scheduler_cancel_all(&app.sched);
    scheduler_destroy(&app.sched);
    heap_buf_destroy(&app.ansi);
    input_parser_destroy(&app.parser);
    arena_destroy(&app.frame);
    return st;
}

[[nodiscard]] ExecStatus app_run(const ByteSlice* paths, uint32_t count) {
    return app_run_with_config(paths, count, slice_empty(), slice_empty(), false, false);
}
