/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u32 GIT_HUNK_MAX = 16384;

typedef enum : u8 {
    GIT_HUNK_ADDED = 0,
    GIT_HUNK_MODIFIED,
    GIT_HUNK_REMOVED,
} GitHunkKind;

typedef struct {
    u32 start_line;
    u32 line_count;
    GitHunkKind kind;
} GitHunk;

typedef struct GitHunkList GitHunkList;

/**
 * parse zero-context unified diff output into a sorted opaque hunk list.
 *
 * reads only range headers and ignores all other lines, so unrelated or malformed input yields
 * an empty list with STATUS_OK. malformed headers and headers that would break ascending
 * start-line order are skipped, and output length is capped at GIT_HUNK_MAX. leaves out_list
 * set to null on error.
 *
 * @param allocator valid allocator owning both the list handle and its backing storage
 * @param text byte slice containing the raw diff output
 * @param out_list non-null output receiving the allocated hunk list handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for invalid arguments,
 * STATUS_ERR_OVERFLOW if allocation size overflows, or STATUS_ERR_OOM when allocation fails
 */
[[nodiscard]] ExecStatus git_diff_parse(
    Allocator allocator,
    ByteSlice text,
    GitHunkList** out_list
);

/**
 * release a hunk list handle and its backing storage.
 *
 * safely ignores a null list pointer.
 *
 * @param list handle to destroy, or null for a no-op
 */
void git_hunk_list_destroy(GitHunkList* list);

/**
 * return the number of changed regions stored in a hunk list.
 *
 * @param list hunk list handle, or null
 * @return region count, or zero when list is null
 */
[[nodiscard]] u32 git_hunk_list_count(const GitHunkList* list);

/**
 * return a value copy of the changed region at the given zero-based index.
 *
 * requires list to be non-null and index to be strictly less than git_hunk_list_count(list).
 *
 * @param list non-null hunk list handle
 * @param index zero-based region index
 * @return value copy of the hunk at index
 */
[[nodiscard]] GitHunk git_hunk_list_at(const GitHunkList* list, u32 index);

/**
 * return the index of the first region that starts after the given one-based line.
 *
 * returns the list count when no region starts after line, or zero when list is null.
 *
 * @param list hunk list handle, or null
 * @param line one-based reference line number
 * @return zero-based index of the next region, or the list count when none exists
 */
[[nodiscard]] u32 git_hunk_next(const GitHunkList* list, u32 line);

/**
 * return the index of the last region that starts before the given one-based line.
 *
 * returns the list count when no region starts before line, or zero when list is null.
 *
 * @param list hunk list handle, or null
 * @param line one-based reference line number
 * @return zero-based index of the previous region, or the list count when none exists
 */
[[nodiscard]] u32 git_hunk_prev(const GitHunkList* list, u32 line);
