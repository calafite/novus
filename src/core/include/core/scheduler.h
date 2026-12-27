/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2026-12-27
 */
#pragma once

#include "core/mem.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint64_t DEFAULT_STEP_BUDGET_NS = 8000000ULL;

typedef enum : uint8_t {
    TASK_NONE = 0,
    TASK_TEST_COUNTER = 1,
} TaskKind;

typedef struct {
    TaskKind kind;
    bool active;
    uint64_t remaining;
    uint64_t step_size;
    uint64_t progress;
    uint64_t* out_accum;
} ScheduledTask;

typedef struct {
    HeapBuf tasks;
    uint64_t cursor;
} TaskScheduler;

void scheduler_init(TaskScheduler* sched);
void scheduler_destroy(TaskScheduler* sched);
[[nodiscard]] ExecStatus scheduler_submit_test_task(
    TaskScheduler* sched,
    uint64_t total_steps,
    uint64_t step_size,
    uint64_t* out_accum,
    uint64_t* out_task_idx
);
void scheduler_cancel_all(TaskScheduler* sched);
bool scheduler_has_active(const TaskScheduler* sched);
uint64_t scheduler_run_tick(TaskScheduler* sched, uint64_t budget_ns);
