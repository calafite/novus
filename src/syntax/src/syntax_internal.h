/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"
#include "state_table.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"

constexpr u32 SYNTAX_CP_VERIFY = 1U << 0;

typedef struct {
    u64 byte;
    LineState state;
    u32 flags;
} SyntaxCheckpoint;

static_assert(sizeof(SyntaxCheckpoint) == 16);

/**
 * return a read-only view of the interned state table owned by cache.
 *
 * @param cache non-null syntax cache handle
 * @return pointer to the cache's internal state table
 */
[[nodiscard]] const StateTable* syntax_cache_state_table(const SyntaxCache* cache);

/**
 * return the current dirty byte offset or SYNTAX_CLEAN when exact.
 *
 * @param cache non-null syntax cache handle
 * @return dirty line start byte offset, or SYNTAX_CLEAN
 */
[[nodiscard]] u64 syntax_cache_dirty(const SyntaxCache* cache);

/**
 * return the number of stored checkpoints in cache.
 *
 * @param cache non-null syntax cache handle
 * @return count of checkpoint records
 */
[[nodiscard]] u64 syntax_cache_checkpoint_count(const SyntaxCache* cache);

/**
 * return the checkpoint stored at index.
 *
 * @param cache non-null syntax cache handle
 * @param index zero-based index less than syntax_cache_checkpoint_count(cache)
 * @return copy of the checkpoint record
 */
[[nodiscard]] SyntaxCheckpoint syntax_cache_checkpoint_at(const SyntaxCache* cache, u64 index);
