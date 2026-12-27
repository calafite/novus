/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

typedef struct ArenaBlock {
    struct ArenaBlock* next;
    uint8_t* base;
    uint64_t cap;
    uint64_t used;
} ArenaBlock;

typedef struct Arena {
    ArenaBlock* head;
    ArenaBlock* current;
    ArenaBlock inline_block;
    uint64_t default_block_cap;
    bool owns_blocks;
} Arena;

typedef struct {
    ArenaBlock* block;
    uint64_t used;
} ArenaMark;

[[nodiscard]] ExecStatus arena_init(Arena* arena, uint64_t default_block_cap);
void arena_init_buffer(Arena* arena, MutByteSlice backing);
ArenaMark arena_mark(const Arena* arena);
void arena_rewind(Arena* arena, ArenaMark mark);
void arena_reset(Arena* arena);
void arena_destroy(Arena* arena);
[[nodiscard]] ExecStatus arena_alloc(Arena* arena, uint64_t size, uint64_t align, void** out);
[[nodiscard]] ExecStatus arena_alloc_zero(Arena* arena, uint64_t size, uint64_t align, void** out);
[[nodiscard]] ExecStatus arena_copy_slice(Arena* arena, ByteSlice src, ByteSlice* out);
[[nodiscard]] ExecStatus arena_push_cstr(Arena* arena, ByteSlice src, const char** out);
uint64_t arena_bytes_used(const Arena* arena);
