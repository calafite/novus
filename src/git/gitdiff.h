/*
 * author: Walter Linhares
 * created: 2026-12-10
 * modified: 2026-12-10
 */
#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t GIT_HUNK_MAX = 16384;

typedef enum : uint8_t {
    GIT_HUNK_ADDED = 0,
    GIT_HUNK_MODIFIED,
    GIT_HUNK_REMOVED,
} GitHunkKind;

/*
 * one changed region of the working copy. the start is a 1-based line number and the count is
 * how many lines the region covers in the new file. a removed region covers no lines, so its
 * count is zero and its start is the line the sign sits on: the line above the deletion, or the
 * first line when text was deleted from the very top of the file.
 */
typedef struct {
    uint32_t start_line;
    uint32_t line_count;
    GitHunkKind kind;
} GitHunk;

/* regions sorted by start line, stored in the arena that parsed them. */
typedef struct {
    const GitHunk* items;
    uint32_t count;
} GitHunkList;

/*
 * turns the output of a zero-context git diff into regions. only the range headers are read,
 * every other line is ignored, so unrelated or garbage input gives an empty list and still
 * counts as success. malformed headers and headers that would break the sort order are
 * skipped, and the list is capped at a fixed maximum. the function has no side effects and no
 * state. the only failure is running out of memory.
 */
[[nodiscard]] ExecStatus git_diff_parse(Arena* arena, ByteSlice text, GitHunkList* out);

/* returns the index of the first region that starts after the line, or the count when none does. */
uint32_t git_hunk_next(const GitHunkList* list, uint32_t line);

/* returns the index of the last region that starts before the line, or the count when none does. */
uint32_t git_hunk_prev(const GitHunkList* list, uint32_t line);
