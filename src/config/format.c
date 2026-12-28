/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-27
 */
#include "config/config.h"

#include "config/format.h"
#include "config/langconf.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/filter.h"
#include "editor/workspace.h"
#include "lsp/feature.h"

#include <assert.h>
#include <stdint.h>

typedef enum : uint8_t {
    ROUTE_NONE = 0,
    ROUTE_EXTERNAL,
    ROUTE_LSP,
} Route;

static const LangEntry* focused_entry(const Workspace* ws) {
    ByteSlice name = slice_empty();
    const BufferSlot* slot = ws_focused_buffer_const(ws);
    if (!ws_buffer_language(ws, slot, &name)) {
        return nullptr;
    }
    return langconf_find(&ws->langconf, name);
}

static Route choose_route(Workspace* ws, const LangEntry* entry) {
    bool external = entry != nullptr && entry->formatter.len > 0;
    bool lsp = lfeat_can_format(&ws->lsp);
    if (external && (entry->prefer_formatter || !lsp)) {
        return ROUTE_EXTERNAL;
    }
    return lsp ? ROUTE_LSP : ROUTE_NONE;
}

[[nodiscard]] ExecStatus config_format(Workspace* ws) {
    assert(ws != nullptr);
    if (ws->fmtsave.phase != FMTSAVE_IDLE) {
        ws_set_message(ws, "a format-on-save write is pending");
        return STATUS_OK;
    }
    const LangEntry* entry = focused_entry(ws);
    switch (choose_route(ws, entry)) {
    case ROUTE_EXTERNAL: {
        bool started = false;
        ExecStatus st = filter_start_format(
            ws, slice_from_parts(entry->formatter.data, entry->formatter.len), &started
        );
        if (st == STATUS_OK && !started) {
            ws_set_message(ws, "cannot format now: a filter is running or the buffer is empty");
        }
        return st;
    }
    case ROUTE_LSP:
    case ROUTE_NONE:
        return lfeat_format(&ws->lsp);
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus config_write(
    Workspace* ws,
    bool force,
    bool then_quit,
    bool* out_deferred
) {
    assert(ws != nullptr);
    *out_deferred = false;
    const LangEntry* entry = focused_entry(ws);
    if (entry == nullptr || !entry->format_on_save || ws->fmtsave.phase != FMTSAVE_IDLE
        || ws_focused_buffer_const(ws)->group_open) {
        return STATUS_OK;
    }
    FormatSave save = {
        .phase = FMTSAVE_WAITING,
        .force = force,
        .then_quit = then_quit,
        .buffer = ws_focused_view_const(ws)->buffer.raw,
        .deadline_ns = fs_monotonic_ns() + FORMAT_SAVE_TIMEOUT_NS,
    };
    ExecStatus st = STATUS_OK;
    ws->fmtsave = save;
    switch (choose_route(ws, entry)) {
    case ROUTE_EXTERNAL: {
        bool started = false;
        st = filter_start_format(
            ws, slice_from_parts(entry->formatter.data, entry->formatter.len), &started
        );
        *out_deferred = st == STATUS_OK && started;
        break;
    }
    case ROUTE_LSP: {
        uint64_t id = 0;
        st = lfeat_format_request(&ws->lsp, &id);
        ws->fmtsave.lsp_route = true;
        ws->fmtsave.request_id = id;
        *out_deferred = st == STATUS_OK && id != 0;
        break;
    }
    case ROUTE_NONE:
        break;
    }
    if (!*out_deferred) {
        ws->fmtsave = (FormatSave){ 0 };
    }
    return st;
}

void config_format_done(Workspace* ws, uint32_t buffer, bool ok) {
    FormatSave* save = &ws->fmtsave;
    if (save->phase == FMTSAVE_WAITING && !save->lsp_route && save->buffer == buffer) {
        save->phase = FMTSAVE_READY;
        save->formatted = ok;
    }
}

void config_format_lsp_done(Workspace* ws, uint32_t buffer, bool ok) {
    FormatSave* save = &ws->fmtsave;
    if (save->phase == FMTSAVE_WAITING && save->lsp_route && save->buffer == buffer) {
        save->phase = FMTSAVE_READY;
        save->formatted = ok;
    }
}

int32_t config_format_timeout_ms(const Workspace* ws, uint64_t now_ns) {
    const FormatSave* save = &ws->fmtsave;
    if (save->phase == FMTSAVE_IDLE) {
        return -1;
    }
    if (save->phase == FMTSAVE_READY || now_ns >= save->deadline_ns) {
        return 0;
    }
    return i32_from_u64((save->deadline_ns - now_ns + 999999ULL) / 1000000ULL);
}

static void say_save(Workspace* ws, ExecStatus st, bool formatted, bool timed_out) {
    switch (st) {
    case STATUS_OK:
        if (timed_out) {
            ws_set_message(ws, "format timed out: written unformatted");
        } else {
            ws_set_message(ws, formatted ? "formatted and written" : "written (not formatted)");
        }
        break;
    case STATUS_ERR_CONFLICT:
        ws_set_error(ws, "file changed on disk: use :w! to overwrite");
        break;
    case STATUS_ERR_INVALID:
        ws_set_error(ws, "no file name");
        break;
    case STATUS_ERR_NOT_FOUND:
        ws_set_error(ws, "save failed: path not found");
        break;
    case STATUS_ERR_OOM:
        ws_set_error(ws, "out of memory");
        break;
    case STATUS_ERR_IO:
    case STATUS_ERR_OVERFLOW:
    case STATUS_ERR_BUSY:
        ws_set_error(ws, "save failed: I/O error");
        break;
    }
}

[[nodiscard]] ExecStatus config_format_service(Workspace* ws, Arena* scratch, uint64_t now_ns) {
    assert(ws != nullptr);
    FormatSave* save = &ws->fmtsave;
    bool timed_out = false;
    if (save->phase == FMTSAVE_WAITING && now_ns >= save->deadline_ns) {
        timed_out = true;
        BufferId buffer = { .raw = save->buffer };
        if (save->lsp_route) {
            lfeat_format_cancel(&ws->lsp, buffer.raw, save->request_id);
        } else {
            filter_cancel(ws);
        }
        save->phase = FMTSAVE_READY;
    }
    if (save->phase != FMTSAVE_READY) {
        return STATUS_OK;
    }
    FormatSave done = *save;
    *save = (FormatSave){ 0 };
    BufferId id = { .raw = done.buffer };
    if (!slab_is_live(ws->buffers, id.raw)) {
        return STATUS_OK;
    }
    ExecStatus st = ws_save_buffer(ws, id, scratch, slice_empty(), done.force);
    say_save(ws, st, done.formatted, timed_out);
    if (st == STATUS_ERR_OOM) {
        return st;
    }
    if (st == STATUS_OK && done.then_quit) {
        if (ws_view_count(ws) > 1U) {
            return ws_close_view(ws, ws->focus);
        }
        (void)ws_try_quit(ws, done.force);
    }
    return STATUS_OK;
}
