#pragma once

#include "core/slice.h"
#include "core/types.h"

#include <stddef.h>
#include <stdint.h>

typedef struct ArenaBlock {
    struct ArenaBlock* next;
    uint8_t* base;
    size_t cap;
    size_t used;
} ArenaBlock;

typedef struct {
    ArenaBlock* head;
    ArenaBlock* current;
    ArenaBlock inline_block;
    size_t default_block_cap;
    bool owns_blocks;
} Arena;

typedef struct {
    ArenaBlock* block;
    size_t used;
} ArenaMark;

[[nodiscard]] ExecStatus arena_init(Arena* arena, size_t default_block_cap);
void arena_init_buffer(Arena* arena, MutByteSlice backing);
ArenaMark arena_mark(const Arena* arena);
void arena_rewind(Arena* arena, ArenaMark mark);
void arena_reset(Arena* arena);
void arena_destroy(Arena* arena);
[[nodiscard]] ExecStatus arena_alloc(Arena* arena, size_t size, size_t align, void** out);
[[nodiscard]] ExecStatus arena_alloc_zero(Arena* arena, size_t size, size_t align, void** out);
[[nodiscard]] ExecStatus arena_copy_slice(Arena* arena, ByteSlice src, ByteSlice* out);
[[nodiscard]] ExecStatus arena_push_cstr(Arena* arena, ByteSlice src, const char** out);
size_t arena_bytes_used(const Arena* arena);
