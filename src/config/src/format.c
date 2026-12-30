/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-30
 */
#include "config/format.h"

#include "config/config.h"
#include "config/config_port.h"
#include "config/langconf.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

struct FormatState {
    Allocator allocator;
    FmtSavePhase phase;
    bool force;
    bool then_quit;
    bool formatted;
    bool lsp_route;
    u32 buffer_id;
    u64 request_id;
    u64 deadline_ns;
};

typedef enum : u8 {
    ROUTE_NONE = 0,
    ROUTE_EXTERNAL,
    ROUTE_LSP,
} FormatRoute;

/**
 * allocate an idle format-on-save state machine backed by allocator.
 */
[[nodiscard]] ExecStatus format_state_create(Allocator allocator, FormatState** out_state) {
    assert(out_state != nullptr);
    *out_state = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    FormatState* state = nullptr;
    TRY(allocator_new(allocator, FormatState, &state));
    state->allocator = allocator;
    *out_state = state;
    return STATUS_OK;
}

/**
 * release a format-on-save state machine, ignoring null.
 */
void format_state_destroy(FormatState* state) {
    if (state == nullptr) {
        return;
    }
    Allocator allocator = state->allocator;
    allocator_delete(allocator, FormatState, state);
}

/**
 * return the current phase of the format-on-save state machine.
 */
[[nodiscard]] FmtSavePhase format_state_phase(const FormatState* state) {
    if (state == nullptr) {
        return FMTSAVE_IDLE;
    }
    return state->phase;
}

/**
 * return true when the active format request uses the language server route.
 */
[[nodiscard]] bool format_state_is_lsp(const FormatState* state) {
    if (state == nullptr) {
        return false;
    }
    return state->lsp_route;
}

/**
 * return the raw buffer id associated with the active format request.
 */
[[nodiscard]] u32 format_state_buffer(const FormatState* state) {
    if (state == nullptr) {
        return 0U;
    }
    return state->buffer_id;
}

/**
 * return the language server request id associated with the active format.
 */
[[nodiscard]] u64 format_request_id(const FormatState* state) {
    if (state == nullptr) {
        return 0ULL;
    }
    return state->request_id;
}

/**
 * return the monotonic deadline in nanoseconds for the active format wait.
 */
[[nodiscard]] u64 format_deadline_ns(const FormatState* state) {
    if (state == nullptr) {
        return 0ULL;
    }
    return state->deadline_ns;
}

/**
 * override the monotonic deadline for the active format wait.
 */
void format_set_deadline(FormatState* state, u64 deadline_ns) {
    if (state == nullptr) {
        return;
    }
    state->deadline_ns = deadline_ns;
}

/**
 * reset the format-on-save state machine back to FMTSAVE_IDLE.
 */
void format_state_reset(FormatState* state) {
    if (state == nullptr) {
        return;
    }
    Allocator allocator = state->allocator;
    *state = (FormatState){ .allocator = allocator };
}

/**
 * transition the state machine into FMTSAVE_WAITING using spec.
 */
void format_state_begin(FormatState* state, const FormatBeginSpec* spec) {
    assert(state != nullptr);
    assert(spec != nullptr);
    state->phase = FMTSAVE_WAITING;
    state->force = spec->force;
    state->then_quit = spec->then_quit;
    state->formatted = false;
    state->lsp_route = spec->lsp_route;
    state->buffer_id = spec->buffer_id;
    state->request_id = 0ULL;
    state->deadline_ns = spec->deadline_ns;
}

/**
 * record the language server request id on an active waiting format state.
 */
void format_set_request(FormatState* state, u64 request_id) {
    assert(state != nullptr);
    state->request_id = request_id;
}

/**
 * mark a waiting external formatter request ready when buffer_id matches.
 */
bool format_external_done(FormatState* state, u32 buffer_id, bool formatted) {
    if (state == nullptr || state->phase != FMTSAVE_WAITING) {
        return false;
    }
    if (state->lsp_route || state->buffer_id != buffer_id) {
        return false;
    }
    state->phase = FMTSAVE_READY;
    state->formatted = formatted;
    return true;
}

/**
 * mark a waiting LSP formatter request ready when buffer_id matches.
 */
bool format_lsp_done(FormatState* state, u32 buffer_id, bool formatted) {
    if (state == nullptr || state->phase != FMTSAVE_WAITING) {
        return false;
    }
    if (!state->lsp_route || state->buffer_id != buffer_id) {
        return false;
    }
    state->phase = FMTSAVE_READY;
    state->formatted = formatted;
    return true;
}

/**
 * consume a ready or timed-out format state into out_info and reset to idle.
 */
[[nodiscard]] bool format_take_ready(FormatState* state, u64 now_ns, FormatDoneInfo* out_info) {
    assert(out_info != nullptr);
    if (state == nullptr || state->phase == FMTSAVE_IDLE) {
        return false;
    }
    bool timed_out = false;
    if (state->phase == FMTSAVE_WAITING) {
        if (now_ns < state->deadline_ns) {
            return false;
        }
        timed_out = true;
    }
    *out_info = (FormatDoneInfo){
        .buffer_id = state->buffer_id,
        .request_id = state->request_id,
        .force = state->force,
        .then_quit = state->then_quit,
        .formatted = state->formatted,
        .lsp_route = state->lsp_route,
        .timed_out = timed_out,
    };
    format_state_reset(state);
    return true;
}

/**
 * look up the language entry for the currently focused buffer.
 */
[[nodiscard]] static const LangEntry* focused_entry(ConfigPort port, ConfigBufferInfo* out_info) {
    ConfigBufferInfo info = { 0 };
    if (!port.format.focused_buffer(port.context, &info)) {
        return nullptr;
    }
    if (out_info != nullptr) {
        *out_info = info;
    }
    const LangConf* conf = port.runtime.state.langconf_const(port.context);
    return langconf_find(conf, info.language);
}

/**
 * select external formatting or LSP formatting according to entry preferences.
 */
[[nodiscard]] static FormatRoute choose_route(ConfigPort port, const LangEntry* entry) {
    bool external = false;
    bool prefer = false;
    if (entry != nullptr) {
        external = langconf_entry_formatter(entry).len > 0U;
        prefer = langconf_prefers_tool(entry);
    }
    bool lsp_ready = port.format.can_lsp_format(port.context);
    if (external) {
        if (prefer || !lsp_ready) {
            return ROUTE_EXTERNAL;
        }
    }
    if (lsp_ready) {
        return ROUTE_LSP;
    }
    return ROUTE_NONE;
}

/**
 * format the focused buffer via external formatter or language server.
 */
[[nodiscard]] ExecStatus config_format(ConfigPort port) {
    assert(config_port_valid(port));
    const FormatState* state = port.format.state_const(port.context);
    if (format_state_phase(state) != FMTSAVE_IDLE) {
        port.runtime.feedback.post_message(
            port.context, SLICE_LIT("a format-on-save write is pending")
        );
        return STATUS_OK;
    }
    const LangEntry* entry = focused_entry(port, nullptr);
    switch (choose_route(port, entry)) {
    case ROUTE_EXTERNAL: {
        bool started = false;
        ByteSlice command = langconf_entry_formatter(entry);
        ExecStatus status = port.format.start_formatter(port.context, command, &started);
        if (status == STATUS_OK && !started) {
            port.runtime.feedback.post_message(
                port.context,
                SLICE_LIT("cannot format now: a filter is running or the buffer is empty")
            );
        }
        return status;
    }
    case ROUTE_LSP:
    case ROUTE_NONE:
        return port.format.lsp_format(port.context);
    }
    return STATUS_OK;
}

/**
 * dispatch the chosen formatter route for a deferred format-on-save write.
 */
[[nodiscard]] static ExecStatus start_save_route(
    ConfigPort port,
    const LangEntry* entry,
    FormatRoute route,
    bool* out_deferred
) {
    FormatState* state = port.format.state(port.context);
    switch (route) {
    case ROUTE_EXTERNAL: {
        bool started = false;
        ByteSlice command = langconf_entry_formatter(entry);
        ExecStatus status = port.format.start_formatter(port.context, command, &started);
        *out_deferred = status == STATUS_OK && started;
        return status;
    }
    case ROUTE_LSP: {
        u64 request_id = 0ULL;
        ExecStatus status = port.format.request_lsp_format(port.context, &request_id);
        format_set_request(state, request_id);
        *out_deferred = status == STATUS_OK && request_id != 0ULL;
        return status;
    }
    case ROUTE_NONE:
        return STATUS_OK;
    }
    return STATUS_OK;
}

/**
 * begin deferred format-on-save for the focused buffer when configured.
 */
[[nodiscard]] ExecStatus config_write(
    ConfigPort port,
    bool force,
    bool then_quit,
    bool* out_deferred
) {
    assert(config_port_valid(port));
    assert(out_deferred != nullptr);
    *out_deferred = false;
    ConfigBufferInfo info = { 0 };
    const LangEntry* entry = focused_entry(port, &info);
    if (entry == nullptr || !langconf_autosave(entry)) {
        return STATUS_OK;
    }
    FormatState* state = port.format.state(port.context);
    if (format_state_phase(state) != FMTSAVE_IDLE || info.group_open) {
        return STATUS_OK;
    }
    FormatRoute route = choose_route(port, entry);
    FormatBeginSpec spec = {
        .force = force,
        .then_quit = then_quit,
        .lsp_route = route == ROUTE_LSP,
        .buffer_id = info.buffer_id,
        .deadline_ns = fs_monotonic_ns() + FORMAT_SAVE_TIMEOUT_NS,
    };
    format_state_begin(state, &spec);
    ExecStatus status = start_save_route(port, entry, route, out_deferred);
    if (!*out_deferred) {
        format_state_reset(state);
    }
    return status;
}

/**
 * notify format-on-save that an external formatter finished for buffer_id.
 */
void config_format_done(ConfigPort port, u32 buffer_id, bool formatted) {
    assert(config_port_valid(port));
    static_cast(void, format_external_done(port.format.state(port.context), buffer_id, formatted));
}

/**
 * notify format-on-save that an LSP formatter finished for buffer_id.
 */
void config_format_lsp_done(ConfigPort port, u32 buffer_id, bool formatted) {
    assert(config_port_valid(port));
    static_cast(void, format_lsp_done(port.format.state(port.context), buffer_id, formatted));
}

/**
 * return milliseconds until format servicing is due, or -1 when idle.
 */
[[nodiscard]] i32 config_format_timeout_ms(ConfigPort port, u64 now_ns) {
    assert(config_port_valid(port));
    const FormatState* state = port.format.state_const(port.context);
    FmtSavePhase phase = format_state_phase(state);
    if (phase == FMTSAVE_IDLE) {
        return -1;
    }
    u64 deadline = format_deadline_ns(state);
    if (phase == FMTSAVE_READY || now_ns >= deadline) {
        return 0;
    }
    u64 remaining_ms = (deadline - now_ns + 999999U) / 1000000U;
    return narrow_i32(remaining_ms);
}

/**
 * report the outcome of a deferred format-on-save write.
 */
static void report_save(
    ConfigPort port,
    ExecStatus status,
    bool formatted,
    bool timed_out,
    bool durability_unknown
) {
    switch (status) {
    case STATUS_OK:
        if (durability_unknown) {
            port.runtime.feedback.post_message(
                port.context, SLICE_LIT("file replaced; may not survive a power loss")
            );
        } else if (timed_out) {
            port.runtime.feedback.post_message(
                port.context, SLICE_LIT("format timed out: written unformatted")
            );
        } else if (formatted) {
            port.runtime.feedback.post_message(port.context, SLICE_LIT("formatted and written"));
        } else {
            port.runtime.feedback.post_message(port.context, SLICE_LIT("written (not formatted)"));
        }
        return;
    case STATUS_ERR_CONFLICT:
        port.runtime.feedback.post_error(
            port.context, SLICE_LIT("file changed on disk: use :w! to overwrite")
        );
        return;
    case STATUS_ERR_INVALID:
        port.runtime.feedback.post_error(port.context, SLICE_LIT("no file name"));
        return;
    case STATUS_ERR_NOT_FOUND:
        port.runtime.feedback.post_error(port.context, SLICE_LIT("save failed: path not found"));
        return;
    case STATUS_ERR_OOM:
        port.runtime.feedback.post_error(port.context, SLICE_LIT("out of memory"));
        return;
    case STATUS_ERR_IO:
    case STATUS_ERR_OVERFLOW:
    case STATUS_ERR_BUSY:
        port.runtime.feedback.post_error(port.context, SLICE_LIT("save failed: I/O error"));
        return;
    case STATUS_ERR_UNSUPPORTED:
        port.runtime.feedback.post_error(
            port.context, SLICE_LIT("safe file publication is unsupported")
        );
        return;
    }
}

/**
 * save the buffer of a finished or timed-out format-on-save write.
 */
[[nodiscard]] ExecStatus config_format_service(ConfigPort port, Arena* scratch, u64 now_ns) {
    assert(config_port_valid(port));
    FormatState* state = port.format.state(port.context);
    FormatDoneInfo done = { 0 };
    if (!format_take_ready(state, now_ns, &done)) {
        return STATUS_OK;
    }
    if (done.timed_out) {
        if (done.lsp_route) {
            port.format.cancel_lsp_format(port.context, done.buffer_id, done.request_id);
        } else {
            port.format.cancel_formatter(port.context);
        }
    }
    if (!port.format.is_buffer_live(port.context, done.buffer_id)) {
        return STATUS_OK;
    }
    ExecStatus status = port.format.save_buffer(port.context, scratch, done.buffer_id, done.force);
    if (!port.format.is_buffer_live(port.context, done.buffer_id)) {
        return status;
    }
    bool durability_unknown =
        status == STATUS_OK && port.format.durability_unknown(port.context, done.buffer_id);
    report_save(port, status, done.formatted, done.timed_out, durability_unknown);
    if (status != STATUS_OK) {
        port.format.report_recovery(port.context, done.buffer_id);
    }
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    bool can_quit = status == STATUS_OK && !durability_unknown;
    if (can_quit && done.then_quit) {
        return port.format.request_quit(port.context, done.force);
    }
    return STATUS_OK;
}
