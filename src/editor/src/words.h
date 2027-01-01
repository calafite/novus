/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2027-01-01
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/types.h"

constexpr u32 WORD_LEN_MIN = 3;
constexpr u32 WORD_LEN_MAX = 64;
constexpr u64 WORD_OCC_MAX = 65536;
constexpr u64 WORD_BUFFER_BYTES_MAX = 16ULL * 1024ULL * 1024ULL;

/**
 * one identifier-like word occurrence covering the byte range start to
 * start plus len.
 */
typedef struct {
    u64 start;
    u32 len;
    u32 hash;
} WordOcc;

/**
 * words of one buffer in text order, maintained incrementally from change sets.
 * valid reports whether occ matches the buffer; total records the length it
 * was built for to detect edits that bypassed incremental updates.
 */
typedef struct {
    Allocator allocator;
    ByteBuffer* occ;
    u64 total;
    bool valid;
} WordIndex;

/**
 * reports whether a byte belongs to an identifier-like word.
 *
 * @param byte raw byte to classify.
 * @return true when byte is ASCII alphanumeric, underscore, or non-ASCII UTF-8.
 */
[[nodiscard]] bool word_is_byte(u8 byte);

/**
 * initializes an empty invalid word index.
 *
 * @param index word index to initialize, must not be null.
 * @param allocator allocator used for occurrence storage.
 */
void words_init(WordIndex* index, Allocator allocator);

/**
 * releases heap storage owned by a word index and marks it invalid.
 *
 * @param index word index to destroy, must not be null.
 */
void words_destroy(WordIndex* index);

/**
 * clears all cached words and marks the index invalid.
 *
 * @param index word index to invalidate, must not be null.
 */
void words_invalidate(WordIndex* index);

/**
 * returns the number of word occurrences currently stored in the index.
 *
 * @param index word index to inspect, must not be null.
 * @return stored occurrence count.
 */
[[nodiscard]] u64 words_count(const WordIndex* index);

/**
 * returns a read-only pointer to the contiguous occurrence array.
 *
 * @param index word index to inspect, must not be null.
 * @return pointer to stored occurrences, or null when empty.
 */
[[nodiscard]] const WordOcc* words_items(const WordIndex* index);

/**
 * scans the full buffer and rebuilds the word index.
 *
 * @param index word index to populate, must not be null.
 * @param buffer source buffer to scan, must not be null.
 * @return success, overflow when caps are exceeded, or a read/OOM error.
 */
[[nodiscard]] ExecStatus words_rebuild(WordIndex* index, const Buffer* buffer);

/**
 * updates the word index incrementally after a committed change set whose
 * coordinates describe the pre-edit buffer. an invalid index is left alone.
 *
 * @param index word index to update, must not be null.
 * @param buffer buffer already reflecting the committed changes.
 * @param changes committed change set in pre-edit coordinates.
 * @return success, or a read/OOM error, which leaves the index invalid.
 */
[[nodiscard]] ExecStatus words_on_changes(
    WordIndex* index,
    const Buffer* buffer,
    const ChangeSet* changes
);

/**
 * updates the word index after undo or redo steps. a single step updates
 * incrementally; multiple steps invalidate the index.
 *
 * @param index word index to update, must not be null.
 * @param buffer buffer already reflecting the undo or redo steps.
 * @param steps array of applied undo steps.
 * @param count number of entries in steps.
 * @return success, or a read/OOM error, which leaves the index invalid.
 */
[[nodiscard]] ExecStatus words_on_steps(
    WordIndex* index,
    const Buffer* buffer,
    const UndoStep* steps,
    u64 count
);

/**
 * rebuilds the word index when it is invalid or out of sync with buffer size.
 *
 * @param index word index to validate or rebuild, must not be null.
 * @param buffer source buffer, must not be null.
 * @return success, overflow when caps are exceeded, or a read/OOM error.
 */
[[nodiscard]] ExecStatus words_ensure(WordIndex* index, const Buffer* buffer);
