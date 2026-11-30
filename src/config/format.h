#pragma once

#include <stdint.h>

constexpr uint64_t FORMAT_SAVE_TIMEOUT_NS = 5ULL * 1000000000ULL;

typedef enum : uint8_t {
    FMTSAVE_IDLE = 0,
    FMTSAVE_WAITING,
    FMTSAVE_READY,
} FmtSavePhase;

/*
 * A write that waits for the formatter. buffer is the raw id of the buffer to save. The phase
 * is WAITING while the formatter (an external batch or a language server request) runs and
 * READY once it finished in any way, after which the next service call saves; deadline_ns
 * bounds the wait. lsp_route says the formatter is a language server request (request_id)
 * rather than an external command. then_quit asks to leave the editor after a successful save,
 * for :wq.
 */
typedef struct {
    FmtSavePhase phase;
    bool force;
    bool then_quit;
    bool formatted;
    bool lsp_route;
    uint32_t buffer;
    uint64_t request_id;
    uint64_t deadline_ns;
} FormatSave;
