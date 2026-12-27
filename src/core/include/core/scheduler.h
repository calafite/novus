/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint64_t DEFAULT_STEP_BUDGET_NS = 8000000ULL;

typedef enum : uint8_t {
    TASK_STEP_PENDING = 0,
    TASK_STEP_DONE = 1,
} TaskStepStatus;

typedef struct {
    TaskStepStatus (*step)(void* context);
    void (*destroy)(void* context);
} TaskVtable;

typedef struct TaskScheduler TaskScheduler;

/**
 * allocate an empty cooperative task scheduler backed by allocator.
 *
 * leaves out_scheduler set to null on failure.
 *
 * @param allocator valid allocator owning the scheduler and its task table
 * @param out_scheduler non-null output receiving the created scheduler handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus scheduler_create(Allocator allocator, TaskScheduler** out_scheduler);

/**
 * cancel any remaining active tasks, release the task table, and free the scheduler.
 *
 * invokes each active task's destroy callback when non-null. safely ignores a null scheduler.
 *
 * @param scheduler scheduler handle to destroy, or null for a no-op
 */
void scheduler_destroy(TaskScheduler* scheduler);

/**
 * enqueue a cooperative task driven by the supplied vtable callbacks.
 *
 * reuses inactive slots before growing the task table. task ownership passes to the scheduler
 * once submitted; destroy is invoked on completion, cancellation, or scheduler destruction.
 *
 * @param scheduler target task scheduler handle
 * @param vtable non-null callback table with a non-null step function
 * @param context caller-owned opaque state passed to step and destroy callbacks
 * @param out_task_id optional output receiving the assigned nonzero task identifier
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on table size overflow, or STATUS_ERR_OOM when table growth fails
 */
[[nodiscard]] ExecStatus scheduler_submit(
    TaskScheduler* scheduler,
    const TaskVtable* vtable,
    void* context,
    uint64_t* out_task_id
);

/**
 * cancel all active tasks and invoke each task's destroy callback if non-null.
 *
 * resets the round-robin cursor to zero. safely ignores a null scheduler.
 *
 * @param scheduler target task scheduler handle, or null for a no-op
 */
void scheduler_cancel_all(TaskScheduler* scheduler);

/**
 * report whether at least one active task remains scheduled.
 *
 * @param scheduler target task scheduler handle, or null
 * @return true when any active task exists, false otherwise
 */
[[nodiscard]] bool scheduler_has_active(const TaskScheduler* scheduler);

/**
 * step active tasks round-robin until no work remains or budget_ns elapses.
 *
 * always attempts at least one step when an active task exists, even when budget_ns is zero.
 * removes completed tasks and invokes their destroy callback when non-null.
 *
 * @param scheduler target task scheduler handle, or null
 * @param budget_ns time budget in nanoseconds for this tick
 * @return number of task steps executed during this call
 */
[[nodiscard]] uint64_t scheduler_run_tick(TaskScheduler* scheduler, uint64_t budget_ns);
