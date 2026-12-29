/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-29
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

typedef struct SnipRegistry SnipRegistry;
typedef struct ByteBuffer ByteBuffer;

typedef struct {
    ByteBuffer* text;
    u64 cursor;
} SnipExpansion;

/**
 * providers report a user-facing message before returning an error. a provider
 * runs while the insert undo group is open, so it must not edit, open, show,
 * reload or close a buffer, move focus, change the layout or run an ex command.
 * those calls assert that no group is open, so an adapter for user code must
 * reject them. any other change to the buffer, mode or selections cancels the
 * expansion.
 * the provider and context remain caller-owned and must outlive registration.
 */
typedef ExecStatus (*SnipExpandFn)(void* context, u32 token, SnipExpansion* out);

typedef struct {
    ByteSlice name;
    ByteSlice lang;
    ByteSlice detail;
    u32 owner;
    u32 token;
    SnipExpandFn expand;
    void* context;
} SnipSpec;

typedef struct {
    u32 id;
    ByteSlice name;
    ByteSlice lang;
    ByteSlice detail;
    u32 owner;
    u32 token;
    SnipExpandFn expand;
    void* context;
} SnipView;

/**
 * create an empty snippet registry using allocator-owned storage.
 *
 * @param allocator storage allocator that outlives the registry.
 * @param out_reg destination for the new registry handle.
 * @return success, invalid input, overflow, or allocation failure.
 */
[[nodiscard]] ExecStatus snip_reg_create(Allocator allocator, SnipRegistry** out_reg);

/**
 * destroy a registry and all copied definition strings.
 *
 * @param registry registry to destroy, or null.
 */
void snip_reg_destroy(SnipRegistry* registry);

/**
 * add or replace a definition, copying all supplied string slices. provider
 * and context pointers remain caller-owned and must outlive the active entry.
 *
 * a same-owner definition with the same name and language is replaced in place.
 * a different owner shadows the older definition until it is removed.
 *
 * @param registry mutable registry.
 * @param spec valid definition with an ASCII identifier name.
 * @param out_id destination for the stable definition id.
 * @param out_old_token destination for a replaced provider token, or zero.
 * @return success, invalid input, overflow, or allocation failure.
 */
[[nodiscard]] ExecStatus snip_reg_put(
    SnipRegistry* registry,
    const SnipSpec* spec,
    u32* out_id,
    u32* out_old_token
);

/**
 * remove one definition by id; stale and unknown ids are harmless.
 *
 * @param registry mutable registry.
 * @param id stable definition id.
 * @param out_token destination for the removed provider token.
 * @return true when a definition was removed.
 */
[[nodiscard]] bool snip_reg_remove(SnipRegistry* registry, u32 id, u32* out_token);

/**
 * return the next definition visible in the language after the supplied index.
 *
 * returned string slices are borrowed until the next registry mutation or
 * destruction. exact-language definitions override global definitions of the same name.
 * among definitions with the same name and language, the newest active owner wins.
 *
 * @param registry registry to query.
 * @param language language name, or an empty slice for an unclassified buffer.
 * @param io_index in/out zero-based scan position.
 * @param out destination for a borrowed immutable definition snapshot.
 * @return true when a visible definition was found.
 */
[[nodiscard]] bool snip_reg_next(
    const SnipRegistry* registry,
    ByteSlice language,
    u32* io_index,
    SnipView* out
);

/**
 * return the next active definition regardless of language or shadowing.
 * returned string slices are borrowed until the next registry mutation or
 * destruction.
 *
 * @param registry registry to query.
 * @param io_index in/out zero-based scan position.
 * @param out destination for a borrowed immutable definition snapshot.
 * @return true when an active definition was found.
 */
[[nodiscard]] bool snip_reg_next_any(const SnipRegistry* registry, u32* io_index, SnipView* out);

/**
 * look up an active definition by stable id. returned string slices are
 * borrowed until the next registry mutation or destruction.
 *
 * @param registry registry to query.
 * @param id definition id.
 * @param out destination for a borrowed immutable snapshot.
 * @return true when the id is active.
 */
[[nodiscard]] bool snip_reg_find(const SnipRegistry* registry, u32 id, SnipView* out);
