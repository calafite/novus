#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t GIT_NAME_CAP = 96;
constexpr uint32_t GIT_DETACHED_ABBREV = 7;

typedef enum : uint8_t {
    GIT_HEAD_NONE = 0,
    GIT_HEAD_BRANCH,
    GIT_HEAD_DETACHED,
} GitHeadKind;

/*
 * What a repository's HEAD says: a branch name, the abbreviated object id of a detached HEAD,
 * or nothing when the file is not inside a repository. Read straight from the files, so no git
 * process is involved.
 */
typedef struct {
    GitHeadKind kind;
    uint8_t name_len;
    uint8_t name[GIT_NAME_CAP];
} GitHead;

/*
 * Walks up from the file's directory to the nearest ".git", which is a directory or a file
 * holding "gitdir: <path>" (worktrees and submodules), and parses its HEAD. A missing
 * repository, an unreadable HEAD or an unsaved buffer yield GIT_HEAD_NONE with STATUS_OK; only
 * STATUS_ERR_OOM fails.
 */
[[nodiscard]] ExecStatus git_head_read(Arena* scratch, ByteSlice file_path, GitHead* out);

/* Parses the text of a HEAD file. */
GitHead git_head_parse(ByteSlice text);

ByteSlice git_head_name(const GitHead* head);
