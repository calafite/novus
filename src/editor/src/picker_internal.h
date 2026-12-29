/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "picker.h"

/**
 * lazily allocate a byte buffer using allocator when slot is null.
 *
 * @param slot pointer to a byte buffer handle slot, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static inline ExecStatus picker_ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * append length raw bytes from data onto buffer.
 *
 * @param buffer destination byte buffer, must not be null.
 * @param data source bytes pointer, must be non-null when length is nonzero.
 * @param length number of bytes to append.
 * @return success on completion, overflow, or an allocation error.
 */
[[nodiscard]] static inline ExecStatus picker_append_raw(
    ByteBuffer* buffer,
    const void* data,
    u64 length
) {
    return byte_buffer_append(buffer, slice_from_parts(reinterpret_cast(const u8*, data), length));
}

/**
 * rebuild and sort picker's filtered match list against the current query text.
 *
 * @param picker picker state to refilter, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_refilter(PickerState* picker);

typedef struct PickerWalk PickerWalk;

/**
 * allocate an incremental .gitignore-aware recursive directory walker rooted at root_dir.
 *
 * leaves out_walk set to null on error.
 *
 * @param allocator allocator owning walker buffers and ignore rule sets.
 * @param root_dir directory root to traverse; empty or "." walks the current directory.
 * @param out_walk non-null output receiving the created walker handle.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_walk_create(
    Allocator allocator,
    ByteSlice root_dir,
    PickerWalk** out_walk
);

/**
 * release all buffers and ignore rule sets owned by walk.
 *
 * safely ignores a null pointer.
 *
 * @param walk walker handle to destroy, or null for a no-op.
 */
void picker_walk_destroy(PickerWalk* walk);

/**
 * advance walk until the next non-ignored regular file is found or traversal finishes.
 *
 * returned slices remain valid only until the next call to picker_walk_next_file or
 * picker_walk_destroy.
 *
 * @param walk non-null walker handle.
 * @param scratch non-null temporary arena for filesystem probes.
 * @param out_rel non-null output receiving the relative path slice.
 * @param out_path non-null output receiving the openable filesystem path slice.
 * @param out_done non-null output set true when no more files remain.
 * @return success on completion, or a fatal root listing, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus picker_walk_next_file(
    PickerWalk* walk,
    Arena* scratch,
    ByteSlice* out_rel,
    ByteSlice* out_path,
    bool* out_done
);
