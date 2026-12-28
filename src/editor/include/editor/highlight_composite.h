/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/types.h"
#include "syntax/highlight_provider.h"

/**
 * opaque highlight provider that delegates to a primary provider when valid
 * and falls back to a secondary provider otherwise.
 */
typedef struct HighlightComposite HighlightComposite;

/**
 * allocate a composite highlight provider wrapping primary and fallback handles.
 *
 * fails when allocator is invalid, out_composite is null, or neither provider
 * carries a valid vtable. does not take ownership of primary or fallback.
 *
 * @param allocator allocator owning the composite object memory.
 * @param primary preferred highlight provider, or an invalid handle to start on fallback.
 * @param fallback secondary highlight provider used whenever primary is invalid.
 * @param out_composite non-null output receiving the created composite handle.
 * @return success on creation, or an invalid or allocation error.
 */
[[nodiscard]] ExecStatus highlight_composite_create(
    Allocator allocator,
    HighlightProvider primary,
    HighlightProvider fallback,
    HighlightComposite** out_composite
);

/**
 * release memory owned by composite without destroying underlying providers.
 *
 * @param composite composite handle to free, or null for a no-op.
 */
void highlight_composite_destroy(HighlightComposite* composite);

/**
 * return a generic HighlightProvider handle backed by composite.
 *
 * @param composite non-null composite handle remaining live while provider is used.
 * @return highlight provider vtable view delegating through composite.
 */
[[nodiscard]] HighlightProvider highlight_composite_provider(HighlightComposite* composite);

/**
 * replace the preferred primary highlight provider.
 *
 * passing an invalid handle causes subsequent operations to delegate to fallback.
 *
 * @param composite non-null composite handle to update.
 * @param primary new preferred provider handle, or an invalid handle to clear it.
 */
void highlight_composite_set_primary(HighlightComposite* composite, HighlightProvider primary);
