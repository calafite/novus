/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"

typedef struct ChangeSet ChangeSet;
typedef struct UndoStep UndoStep;

typedef struct {
    void (*on_changes)(void* context, const ChangeSet* changes);
    void (*on_undo_steps)(void* context, const UndoStep* steps, u64 count);
    void (*on_saved)(void* context);
} BufferObserverVtable;

typedef struct {
    const BufferObserverVtable* vtable;
    void* context;
} BufferObserver;

/**
 * return true when a buffer observer has a non-null vtable.
 *
 * @param observer buffer observer handle to inspect
 * @return true when observer is bound to a vtable
 */
[[nodiscard]] static inline bool buffer_observer_is_valid(BufferObserver observer) {
    return observer.vtable != nullptr;
}
