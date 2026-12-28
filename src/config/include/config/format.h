/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/types.h"

constexpr u64 FORMAT_SAVE_TIMEOUT_NS = 5ULL * 1000000000ULL;

typedef enum : u8 {
    FMTSAVE_IDLE = 0,
    FMTSAVE_WAITING,
    FMTSAVE_READY,
} FmtSavePhase;

typedef struct {
    bool force;
    bool then_quit;
    bool lsp_route;
    u32 buffer_id;
    u64 deadline_ns;
} FormatBeginSpec;

typedef struct {
    u32 buffer_id;
    u64 request_id;
    bool force;
    bool then_quit;
    bool formatted;
    bool lsp_route;
    bool timed_out;
} FormatDoneInfo;

typedef struct FormatState FormatState;

/**
 * allocate an idle format-on-save state machine backed by allocator.
 */
[[nodiscard]] ExecStatus format_state_create(Allocator allocator, FormatState** out_state);

/**
 * release a format-on-save state machine, ignoring null.
 */
void format_state_destroy(FormatState* state);

/**
 * return the current phase of the format-on-save state machine.
 */
[[nodiscard]] FmtSavePhase format_state_phase(const FormatState* state);

/**
 * return true when the active format request uses the language server route.
 */
[[nodiscard]] bool format_state_is_lsp(const FormatState* state);

/**
 * return the raw buffer id associated with the active format request.
 */
[[nodiscard]] u32 format_state_buffer(const FormatState* state);

/**
 * return the language server request id associated with the active format.
 */
[[nodiscard]] u64 format_state_request_id(const FormatState* state);

/**
 * return the monotonic deadline in nanoseconds for the active format wait.
 */
[[nodiscard]] u64 format_state_deadline_ns(const FormatState* state);

/**
 * override the monotonic deadline for the active format wait.
 */
void format_state_set_deadline(FormatState* state, u64 deadline_ns);

/**
 * reset the format-on-save state machine back to FMTSAVE_IDLE.
 */
void format_state_reset(FormatState* state);

/**
 * transition the state machine into FMTSAVE_WAITING using spec.
 */
void format_state_begin(FormatState* state, const FormatBeginSpec* spec);

/**
 * record the language server request id on an active waiting format state.
 */
void format_state_set_request(FormatState* state, u64 request_id);

/**
 * mark a waiting external formatter request ready when buffer_id matches.
 */
bool format_state_finish_external(FormatState* state, u32 buffer_id, bool formatted);

/**
 * mark a waiting LSP formatter request ready when buffer_id matches.
 */
bool format_state_finish_lsp(FormatState* state, u32 buffer_id, bool formatted);

/**
 * consume a ready or timed-out format state into out_info and reset to idle.
 */
[[nodiscard]] bool format_state_take_ready(
    FormatState* state,
    u64 now_ns,
    FormatDoneInfo* out_info
);
