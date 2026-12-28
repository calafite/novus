/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2026-12-28
 */
#include "core/scheduler.h"

#include "core/allocator.h"
#include "core/fs.h"
#include "core/types.h"

#include <stddef.h>

static constexpr u64 SCHEDULER_INITIAL_CAPACITY = 8;

typedef struct {
    const TaskVtable* vtable;
    void* context;
    u64 task_id;
    bool active;
} ScheduledTask;

struct TaskScheduler {
    Allocator allocator;
    ScheduledTask* tasks;
    u64 count;
    u64 capacity;
    u64 cursor;
    u64 next_id;
};

/**
 * grow the scheduler task table to hold at least one additional entry.
 *
 * @param scheduler target scheduler with count == capacity
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on size overflow, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus scheduler_grow(TaskScheduler* scheduler) {
    u64 new_capacity = SCHEDULER_INITIAL_CAPACITY;
    if (scheduler->capacity > 0) {
        if (scheduler->capacity > UINT64_MAX / 2) {
            return STATUS_ERR_OVERFLOW;
        }
        new_capacity = scheduler->capacity * 2;
    }
    if (new_capacity > static_cast(u64, SIZE_MAX) / static_cast(u64, sizeof(ScheduledTask))) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 old_bytes = scheduler->capacity * static_cast(u64, sizeof(ScheduledTask));
    u64 new_bytes = new_capacity * static_cast(u64, sizeof(ScheduledTask));
    void* next_tasks = nullptr;
    ReallocSpec spec = {
        .memory = scheduler->tasks,
        .old_size = old_bytes,
        .new_size = new_bytes,
        .alignment = static_cast(u64, alignof(ScheduledTask)),
    };
    ExecStatus status = allocator_realloc(scheduler->allocator, spec, &next_tasks);
    if (status != STATUS_OK) {
        return status;
    }
    scheduler->tasks = static_cast(ScheduledTask*, next_tasks);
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
        allocator, static_cast(u64, sizeof(TaskScheduler)),
        static_cast(u64, alignof(TaskScheduler)), &raw_scheduler
    );
    if (status != STATUS_OK) {
        return status;
    }
    TaskScheduler* scheduler = static_cast(TaskScheduler*, raw_scheduler);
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
        allocator, scheduler->tasks, scheduler->capacity * static_cast(u64, sizeof(ScheduledTask))
    );
    allocator_free(allocator, scheduler, static_cast(u64, sizeof(TaskScheduler)));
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
    u64* out_task_id
) {
    if (scheduler == nullptr || vtable == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (vtable->step == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u64 assigned_id = scheduler->next_id;
    if (assigned_id == UINT64_MAX) {
        scheduler->next_id = 1;
    } else {
        scheduler->next_id = assigned_id + 1;
    }
    ScheduledTask task = {
        .vtable = vtable,
        .context = context,
        .task_id = assigned_id,
        .active = true,
    };
    for (u64 index = 0; index < scheduler->count; index += 1ULL) {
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
    for (u64 index = 0; index < scheduler->count; index += 1ULL) {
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
    for (u64 index = 0; index < scheduler->count; index += 1ULL) {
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
[[nodiscard]] u64 scheduler_run_tick(TaskScheduler* scheduler, u64 budget_ns) {
    if (scheduler == nullptr || scheduler->count == 0) {
        return 0;
    }
    u64 start_ns = fs_monotonic_ns();
    u64 deadline_ns = UINT64_MAX;
    if (start_ns <= UINT64_MAX - budget_ns) {
        deadline_ns = start_ns + budget_ns;
    }
    u64 steps_done = 0;

    for (;;) {
        bool ran_any = false;
        u64 slot_count = scheduler->count;
        for (u64 scanned = 0; scanned < slot_count; scanned += 1ULL) {
            u64 index = (scheduler->cursor + scanned) % slot_count;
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
