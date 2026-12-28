/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u32 GIT_NAME_CAP = 96U;
constexpr u32 GIT_DETACHED_ABBREV = 7U;

typedef enum : u8 {
    GIT_HEAD_NONE = 0,
    GIT_HEAD_BRANCH,
    GIT_HEAD_DETACHED,
} GitHeadKind;

/**
 * describes what a repository HEAD file records: a branch name, the abbreviated
 * object identifier of a detached HEAD, or nothing outside a repository.
 */
typedef struct {
    GitHeadKind kind;
    u8 name_len;
    u8 name[GIT_NAME_CAP];
} GitHead;

/**
 * walks up from a file path to the nearest repository marker and parses its HEAD.
 *
 * supports both directory markers and gitdir indirection files used by worktrees
 * and submodules. missing repositories or unreadable files yield GIT_HEAD_NONE
 * with STATUS_OK; only allocation failure returns STATUS_ERR_OOM.
 *
 * @param allocator valid allocator owning temporary path buffers.
 * @param scratch temporary arena used for filesystem resolution.
 * @param file_path path of the file whose repository is queried.
 * @param out_head non-null output receiving the resolved HEAD record.
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM.
 */
[[nodiscard]] ExecStatus git_head_read(
    Allocator allocator,
    Arena* scratch,
    ByteSlice file_path,
    GitHead* out_head
);

/**
 * parses the raw contents of a repository HEAD file.
 *
 * @param text byte slice containing the HEAD file text.
 * @return parsed HEAD record, or GIT_HEAD_NONE when invalid.
 */
[[nodiscard]] GitHead git_head_parse(ByteSlice text);

/**
 * returns a read-only slice over the branch name or detached identifier in head.
 *
 * @param head non-null HEAD record to inspect.
 * @return byte slice viewing the stored name.
 */
[[nodiscard]] ByteSlice git_head_name(const GitHead* head);
