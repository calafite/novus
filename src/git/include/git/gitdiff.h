/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2027-01-01
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u32 GIT_HUNK_MAX = 16384;
constexpr u64 GIT_HUNK_TEXT_CAP = 1ULL << 20;

typedef enum : u8 {
    GIT_HUNK_ADDED = 0,
    GIT_HUNK_MODIFIED,
    GIT_HUNK_REMOVED,
} GitHunkKind;

typedef struct {
    u32 start_line;
    u32 line_count;
    u32 old_start;
    u32 old_count;
    u32 new_start;
    u32 new_count;
    GitHunkKind kind;
    bool old_no_nl;
    bool new_no_nl;
} GitHunk;

/** which bytes of a file its in-memory text leaves out. */
typedef struct {
    bool crlf;
    bool bom;
} GitTextForm;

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

/**
 * return the raw unified diff text of the hunk at index, including its header line.
 *
 * returns an empty slice when list is null, index is out of range, or the hunk body was omitted
 * because stored diff text reached GIT_HUNK_TEXT_CAP.
 *
 * @param list hunk list handle, or null
 * @param index zero-based region index
 * @return borrowed byte slice viewing the hunk's raw diff text
 */
[[nodiscard]] ByteSlice git_hunk_patch(const GitHunkList* list, u32 index);

/**
 * return the index of the hunk covering the given one-based line.
 *
 * removed hunks cover their clamped start line; added and modified hunks cover
 * [start_line, start_line + line_count - 1]. returns git_hunk_list_count(list) when no hunk
 * covers line, or zero when list is null.
 *
 * @param list hunk list handle, or null
 * @param line one-based cursor line number
 * @return zero-based hunk index, or the list count when none covers line
 */
[[nodiscard]] u32 git_hunk_at_line(const GitHunkList* list, u32 line);

/**
 * build a single-hunk unified patch suitable for git apply --cached --unidiff-zero -.
 *
 * validates that rel_path is non-empty and free of CR, LF, and NUL bytes, and leaves out_patch
 * unchanged when an error is returned.
 *
 * @param allocator valid allocator used for staging the formatted patch
 * @param rel_path repository-relative file path
 * @param list non-null hunk list owning the target hunk
 * @param index zero-based hunk index strictly below git_hunk_list_count(list)
 * @param out_patch non-null destination byte buffer overwritten on success
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments, or
 * STATUS_ERR_OOM / STATUS_ERR_OVERFLOW on allocation failure
 */
[[nodiscard]] ExecStatus git_hunk_apply_patch(
    Allocator allocator,
    ByteSlice rel_path,
    const GitHunkList* list,
    u32 index,
    ByteBuffer* out_patch
);

/**
 * extract the original removed lines of a hunk joined with LF for in-buffer revert.
 *
 * skips added lines and no-newline markers, yielding empty output for pure additions. leaves
 * out_text unchanged on error.
 *
 * @param list non-null hunk list owning the target hunk
 * @param index zero-based hunk index strictly below git_hunk_list_count(list)
 * @param form bytes to leave out: the CR of each CRLF line end, and the byte order mark of the file
 * @param out_text non-null destination byte buffer overwritten on success
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments or empty
 * hunk text, or STATUS_ERR_OOM / STATUS_ERR_OVERFLOW on allocation failure
 */
[[nodiscard]] ExecStatus git_hunk_old_text(
    const GitHunkList* list,
    u32 index,
    GitTextForm form,
    ByteBuffer* out_text
);
