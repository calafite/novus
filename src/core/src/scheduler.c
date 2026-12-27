/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2026-12-27
 */
#include "core/scheduler.h"

#include "core/fs.h"
#include "core/mem.h"
#include "core/types.h"

#include <assert.h>

static void run_task_step(ScheduledTask* task) {
    switch (task->kind) {
    case TASK_NONE:
        task->active = false;
        return;
    case TASK_TEST_COUNTER: {
        uint64_t chunk = min_u64(task->remaining, task->step_size);
        task->remaining -= chunk;
        task->progress += chunk;
        if (task->out_accum != nullptr) {
            *task->out_accum += chunk;
        }
        if (task->remaining == 0) {
            task->active = false;
        }
        return;
    }
    }
}

void scheduler_init(TaskScheduler* sched) {
    assert(sched != nullptr);
    heap_buf_init(&sched->tasks);
    sched->cursor = 0;
}

void scheduler_destroy(TaskScheduler* sched) {
    assert(sched != nullptr);
    heap_buf_destroy(&sched->tasks);
    *sched = (TaskScheduler){ 0 };
}

[[nodiscard]] ExecStatus scheduler_submit_test_task(
    TaskScheduler* sched,
    uint64_t total_steps,
    uint64_t step_size,
    uint64_t* out_accum,
    uint64_t* out_task_idx
) {
    assert(sched != nullptr);
    assert(step_size > 0);
    ScheduledTask task = {
        .kind = TASK_TEST_COUNTER,
        .active = total_steps > 0,
        .remaining = total_steps,
        .step_size = step_size,
        .progress = 0,
        .out_accum = out_accum,
    };
    uint64_t count = sched->tasks.len / (uint64_t)sizeof(ScheduledTask);
    ScheduledTask* items = (ScheduledTask*)sched->tasks.data;
    for (uint64_t i = 0; i < count; i += 1ULL) {
        if (!items[i].active) {
            items[i] = task;
            if (out_task_idx != nullptr) {
                *out_task_idx = i;
            }
            return STATUS_OK;
        }
    }
    ExecStatus st = heap_buf_append(&sched->tasks, &task, (uint64_t)sizeof(ScheduledTask));
    if (st != STATUS_OK) {
        return st;
    }
    if (out_task_idx != nullptr) {
        *out_task_idx = count;
    }
    return STATUS_OK;
}

void scheduler_cancel_all(TaskScheduler* sched) {
    assert(sched != nullptr);
    uint64_t count = sched->tasks.len / (uint64_t)sizeof(ScheduledTask);
    ScheduledTask* items = (ScheduledTask*)sched->tasks.data;
    for (uint64_t i = 0; i < count; i += 1ULL) {
        items[i].active = false;
        items[i].kind = TASK_NONE;
    }
    sched->cursor = 0;
}

bool scheduler_has_active(const TaskScheduler* sched) {
    assert(sched != nullptr);
    uint64_t count = sched->tasks.len / (uint64_t)sizeof(ScheduledTask);
    const ScheduledTask* items = (const ScheduledTask*)sched->tasks.data;
    for (uint64_t i = 0; i < count; i += 1ULL) {
        if (items[i].active) {
            return true;
        }
    }
    return false;
}

uint64_t scheduler_run_tick(TaskScheduler* sched, uint64_t budget_ns) {
    assert(sched != nullptr);
    uint64_t count = sched->tasks.len / (uint64_t)sizeof(ScheduledTask);
    if (count == 0) {
        return 0;
    }
    ScheduledTask* items = (ScheduledTask*)sched->tasks.data;
    uint64_t start_ns = fs_monotonic_ns();
    uint64_t deadline_ns = start_ns > UINT64_MAX - budget_ns ? UINT64_MAX : start_ns + budget_ns;
    uint64_t steps_done = 0;

    for (;;) {
        bool ran_any = false;
        for (uint64_t scanned = 0; scanned < count; scanned += 1ULL) {
            uint64_t idx = (sched->cursor + scanned) % count;
            if (!items[idx].active) {
                continue;
            }
            run_task_step(&items[idx]);
            steps_done += 1ULL;
            ran_any = true;
            sched->cursor = (idx + 1ULL) % count;
            if (fs_monotonic_ns() >= deadline_ns) {
                return steps_done;
            }
        }
        if (!ran_any) {
            break;
        }
    }
    return steps_done;
}
