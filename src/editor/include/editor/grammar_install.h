/*
 * author: Walter Linhares
 * created: 2026-12-07
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/catalog.h"

#include <stdint.h>

typedef struct Workspace Workspace;

constexpr uint32_t GINST_POLL_CAP = 2;
constexpr int32_t GINST_REAP_POLL_MS = 50;

typedef struct {
    bool active;
    GrammarSpec spec;
    ChildProcess* proc;
    HeapBuf config_dir;
    HeapBuf err;
} GrammarInstall;

void ginst_init(GrammarInstall* gi);
void ginst_destroy(GrammarInstall* gi);

[[nodiscard]] ExecStatus ginst_command(
    Workspace* ws,
    Arena* scratch,
    const ByteSlice* args,
    uint32_t argc
);
[[nodiscard]] ExecStatus ginst_start_spec(
    Workspace* ws,
    const GrammarSpec* spec,
    ByteSlice config_dir
);

bool ginst_has_active(const Workspace* ws);
uint32_t ginst_poll_fds(const Workspace* ws, PollEntry* out, uint32_t cap);
int32_t ginst_poll_timeout_ms(const Workspace* ws);
[[nodiscard]] ExecStatus ginst_handle_poll(Workspace* ws, Arena* scratch, bool* out_changed);
void ginst_cancel(Workspace* ws);
