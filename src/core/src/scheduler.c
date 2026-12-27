/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2026-12-27
 */
#include "core/scheduler.h"

#include "core/allocator.h"
#include "core/fs.h"
#include "core/types.h"

#include <stddef.h>
#include <stdint.h>

constexpr uint64_t SCHEDULER_INITIAL_CAPACITY = 8;

typedef struct {
    const TaskVtable* vtable;
    void* context;
    uint64_t task_id;
    bool active;
} ScheduledTask;

struct TaskScheduler {
    Allocator allocator;
    ScheduledTask* tasks;
    uint64_t count;
    uint64_t capacity;
    uint64_t cursor;
    uint64_t next_id;
};

/**
 * grow the scheduler task table to hold at least one additional entry.
 *
 * @param scheduler target scheduler with count == capacity
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on size overflow, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus scheduler_grow(TaskScheduler* scheduler) {
    uint64_t new_capacity =
        scheduler->capacity == 0 ? SCHEDULER_INITIAL_CAPACITY : scheduler->capacity;
    if (scheduler->capacity > 0) {
        if (scheduler->capacity > UINT64_MAX / 2) {
            return STATUS_ERR_OVERFLOW;
        }
        new_capacity = scheduler->capacity * 2;
    }
    if (new_capacity > (uint64_t)SIZE_MAX / (uint64_t)sizeof(ScheduledTask)) {
        return STATUS_ERR_OVERFLOW;
    }
    uint64_t old_bytes = scheduler->capacity * (uint64_t)sizeof(ScheduledTask);
    uint64_t new_bytes = new_capacity * (uint64_t)sizeof(ScheduledTask);
    void* next_tasks = nullptr;
    ExecStatus status = allocator_realloc(
        scheduler->allocator, scheduler->tasks, old_bytes, new_bytes,
        (uint64_t)alignof(ScheduledTask), &next_tasks
    );
    if (status != STATUS_OK) {
        return status;
    }
    scheduler->tasks = (ScheduledTask*)next_tasks;
    scheduler->capacity = new_capacity;
    return STATUS_OK;
}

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
[[nodiscard]] ExecStatus scheduler_create(Allocator allocator, TaskScheduler** out_scheduler) {
    if (out_scheduler == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_scheduler = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    void* raw_scheduler = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, (uint64_t)sizeof(TaskScheduler), (uint64_t)alignof(TaskScheduler), &raw_scheduler
    );
    if (status != STATUS_OK) {
        return status;
    }
    TaskScheduler* scheduler = (TaskScheduler*)raw_scheduler;
    scheduler->allocator = allocator;
    scheduler->next_id = 1;
    *out_scheduler = scheduler;
    return STATUS_OK;
}

/**
 * cancel any remaining active tasks, release the task table, and free the scheduler.
 *
 * invokes each active task's destroy callback when non-null. safely ignores a null scheduler.
 *
 * @param scheduler scheduler handle to destroy, or null for a no-op
 */
void scheduler_destroy(TaskScheduler* scheduler) {
    if (scheduler == nullptr) {
        return;
    }
    scheduler_cancel_all(scheduler);
    Allocator allocator = scheduler->allocator;
    allocator_free(
        allocator, scheduler->tasks, scheduler->capacity * (uint64_t)sizeof(ScheduledTask)
    );
    allocator_free(allocator, scheduler, (uint64_t)sizeof(TaskScheduler));
}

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
) {
    if (scheduler == nullptr || vtable == nullptr || vtable->step == nullptr) {
        return STATUS_ERR_INVALID;
    }
    uint64_t assigned_id = scheduler->next_id;
    scheduler->next_id = assigned_id == UINT64_MAX ? 1 : assigned_id + 1;
    ScheduledTask task = {
        .vtable = vtable,
        .context = context,
        .task_id = assigned_id,
        .active = true,
    };
    for (uint64_t index = 0; index < scheduler->count; index += 1ULL) {
        if (!scheduler->tasks[index].active) {
            scheduler->tasks[index] = task;
            if (out_task_id != nullptr) {
                *out_task_id = assigned_id;
            }
            return STATUS_OK;
        }
    }
    if (scheduler->count == scheduler->capacity) {
        ExecStatus status = scheduler_grow(scheduler);
        if (status != STATUS_OK) {
            return status;
        }
    }
    scheduler->tasks[scheduler->count] = task;
    scheduler->count += 1ULL;
    if (out_task_id != nullptr) {
        *out_task_id = assigned_id;
    }
    return STATUS_OK;
}

/**
 * cancel all active tasks and invoke each task's destroy callback if non-null.
 *
 * resets the round-robin cursor to zero. safely ignores a null scheduler.
 *
 * @param scheduler target task scheduler handle, or null for a no-op
 */
void scheduler_cancel_all(TaskScheduler* scheduler) {
    if (scheduler == nullptr) {
        return;
    }
    for (uint64_t index = 0; index < scheduler->count; index += 1ULL) {
        ScheduledTask* item = &scheduler->tasks[index];
        if (!item->active) {
            continue;
        }
        const TaskVtable* vtable = item->vtable;
        void* context = item->context;
        *item = (ScheduledTask){ 0 };
        if (vtable != nullptr && vtable->destroy != nullptr) {
            vtable->destroy(context);
        }
    }
    scheduler->cursor = 0;
}

/**
 * report whether at least one active task remains scheduled.
 *
 * @param scheduler target task scheduler handle, or null
 * @return true when any active task exists, false otherwise
 */
[[nodiscard]] bool scheduler_has_active(const TaskScheduler* scheduler) {
    if (scheduler == nullptr) {
        return false;
    }
    for (uint64_t index = 0; index < scheduler->count; index += 1ULL) {
        if (scheduler->tasks[index].active) {
            return true;
        }
    }
    return false;
}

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
[[nodiscard]] uint64_t scheduler_run_tick(TaskScheduler* scheduler, uint64_t budget_ns) {
    if (scheduler == nullptr || scheduler->count == 0) {
        return 0;
    }
    uint64_t start_ns = fs_monotonic_ns();
    uint64_t deadline_ns = start_ns > UINT64_MAX - budget_ns ? UINT64_MAX : start_ns + budget_ns;
    uint64_t steps_done = 0;

    for (;;) {
        bool ran_any = false;
        uint64_t slot_count = scheduler->count;
        for (uint64_t scanned = 0; scanned < slot_count; scanned += 1ULL) {
            uint64_t index = (scheduler->cursor + scanned) % slot_count;
            ScheduledTask* item = &scheduler->tasks[index];
            if (!item->active) {
                continue;
            }
            const TaskVtable* vtable = item->vtable;
            void* context = item->context;
            TaskStepStatus step_status = vtable->step(context);
            if (step_status == TASK_STEP_DONE) {
                scheduler->tasks[index] = (ScheduledTask){ 0 };
                if (vtable->destroy != nullptr) {
                    vtable->destroy(context);
                }
            }
            steps_done += 1ULL;
            ran_any = true;
            scheduler->cursor = (index + 1ULL) % scheduler->count;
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
