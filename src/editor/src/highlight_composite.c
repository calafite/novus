/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "editor/highlight_composite.h"

#include "core/allocator.h"
#include "core/types.h"
#include "syntax/highlight_provider.h"

#include <assert.h>

struct HighlightComposite {
    Allocator allocator;
    HighlightProvider primary;
    HighlightProvider fallback;
};

/**
 * select the active underlying provider, preferring primary when valid.
 *
 * @param composite non-null composite handle to inspect.
 * @return active provider handle.
 */
[[nodiscard]] static HighlightProvider active_provider(const HighlightComposite* composite) {
    assert(composite != nullptr);

    if (highlight_provider_is_valid(composite->primary)) {
        return composite->primary;
    }
    return composite->fallback;
}

/**
 * forward demand bounds to the active highlight provider.
 *
 * @param context composite pointer stored inside HighlightProvider.
 * @param bound exclusive byte offset upper bound.
 */
static void composite_want(void* context, u64 bound) {
    HighlightComposite* composite = static_cast(HighlightComposite*, context);
    HighlightProvider active = active_provider(composite);
    if (highlight_provider_is_valid(active)) {
        highlight_provider_want(active, bound);
    }
}

/**
 * forward full-buffer highlight demand to the active provider.
 *
 * @param context composite pointer stored inside HighlightProvider.
 */
static void composite_want_all(void* context) {
    HighlightComposite* composite = static_cast(HighlightComposite*, context);
    HighlightProvider active = active_provider(composite);
    if (highlight_provider_is_valid(active)) {
        highlight_provider_want_all(active);
    }
}

/**
 * report whether the active highlight provider has pending incremental work.
 *
 * @param context const composite pointer stored inside HighlightProvider.
 * @return true when incremental work remains.
 */
[[nodiscard]] static bool composite_has_work(const void* context) {
    const HighlightComposite* composite = static_cast(const HighlightComposite*, context);
    HighlightProvider active = active_provider(composite);
    if (!highlight_provider_is_valid(active)) {
        return false;
    }
    return highlight_provider_has_work(active);
}

/**
 * report whether the active highlight provider is clean with no dirty state.
 *
 * @param context const composite pointer stored inside HighlightProvider.
 * @return true when no dirty lines or pending parses remain.
 */
[[nodiscard]] static bool composite_is_clean(const void* context) {
    const HighlightComposite* composite = static_cast(const HighlightComposite*, context);
    HighlightProvider active = active_provider(composite);
    if (!highlight_provider_is_valid(active)) {
        return true;
    }
    return highlight_provider_is_clean(active);
}

/**
 * advance incremental highlighting on the active provider within budget.
 *
 * @param context composite pointer stored inside HighlightProvider.
 * @param buffer non-null buffer supplying source bytes.
 * @param budget line and monotonic deadline limits for this step.
 * @return execution status from the active provider, or STATUS_ERR_INVALID when none is valid.
 */
[[nodiscard]] static ExecStatus composite_advance(
    void* context,
    const Buffer* buffer,
    SyntaxBudget budget
) {
    HighlightComposite* composite = static_cast(HighlightComposite*, context);
    HighlightProvider active = active_provider(composite);
    if (!highlight_provider_is_valid(active)) {
        return STATUS_ERR_INVALID;
    }
    return highlight_provider_advance(active, buffer, budget);
}

/**
 * collect highlight spans for range from the active provider.
 *
 * @param context composite pointer stored inside HighlightProvider.
 * @param buffer non-null buffer supplying source bytes.
 * @param range half-open byte range to collect spans for.
 * @return status and borrowed span slice from the active provider.
 */
[[nodiscard]] static HighlightCollectResult composite_collect(
    void* context,
    const Buffer* buffer,
    ByteRange range
) {
    HighlightComposite* composite = static_cast(HighlightComposite*, context);
    HighlightProvider active = active_provider(composite);
    if (!highlight_provider_is_valid(active)) {
        return (HighlightCollectResult){ .status = STATUS_ERR_INVALID };
    }
    return highlight_provider_collect(active, buffer, range);
}

/**
 * reset cached state on both valid underlying providers.
 *
 * @param context composite pointer stored inside HighlightProvider.
 */
static void composite_reset(void* context) {
    HighlightComposite* composite = static_cast(HighlightComposite*, context);
    if (highlight_provider_is_valid(composite->primary)) {
        highlight_provider_reset(composite->primary);
    }
    if (highlight_provider_is_valid(composite->fallback)) {
        highlight_provider_reset(composite->fallback);
    }
}

static const HighlightProviderVtable COMPOSITE_VTABLE = {
    .want = composite_want,
    .want_all = composite_want_all,
    .has_work = composite_has_work,
    .is_clean = composite_is_clean,
    .advance = composite_advance,
    .collect = composite_collect,
    .reset = composite_reset,
};

/**
 * allocate a composite highlight provider wrapping primary and fallback handles.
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
) {
    if (out_composite == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    bool has_primary = highlight_provider_is_valid(primary);
    bool has_fallback = highlight_provider_is_valid(fallback);
    if (!has_primary && !has_fallback) {
        return STATUS_ERR_INVALID;
    }

    HighlightComposite* composite = nullptr;
    TRY(allocator_new(allocator, HighlightComposite, &composite));
    composite->allocator = allocator;
    composite->primary = primary;
    composite->fallback = fallback;
    *out_composite = composite;
    return STATUS_OK;
}

/**
 * release memory owned by composite without destroying underlying providers.
 *
 * @param composite composite handle to free, or null for a no-op.
 */
void highlight_composite_destroy(HighlightComposite* composite) {
    if (composite == nullptr) {
        return;
    }
    allocator_delete(composite->allocator, HighlightComposite, composite);
}

/**
 * return a generic HighlightProvider handle backed by composite.
 *
 * @param composite non-null composite handle remaining live while provider is used.
 * @return highlight provider vtable view delegating through composite.
 */
[[nodiscard]] HighlightProvider highlight_composite_provider(HighlightComposite* composite) {
    assert(composite != nullptr);
    return (HighlightProvider){ .vtable = &COMPOSITE_VTABLE, .context = composite };
}

/**
 * replace the preferred primary highlight provider.
 *
 * @param composite non-null composite handle to update.
 * @param primary new preferred provider handle, or an invalid handle to clear it.
 */
void highlight_composite_set_primary(HighlightComposite* composite, HighlightProvider primary) {
    assert(composite != nullptr);
    composite->primary = primary;
}
