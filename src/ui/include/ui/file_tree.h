/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t FTREE_MAX_DEPTH = 64;
constexpr uint32_t FTREE_MAX_ENTRIES = 65536;
constexpr uint32_t FTREE_NAME_MAX = 1024;
constexpr uint32_t FTREE_NONE = UINT32_MAX;

/*
 * One visible row. The tree is stored flat in display order: a directory is followed by its
 * children when expanded, so expanding and collapsing splice a contiguous run in and out and no
 * traversal ever needs recursion. is_last marks the last sibling of its directory, which is
 * what the drawing guides need.
 */
typedef struct {
    uint32_t name_off;
    uint32_t name_len;
    uint16_t depth;
    bool is_dir;
    bool expanded;
    bool is_last;
} TreeEntry;

/*
 * The expandable listing of one root directory. Entries list lazily when their directory is
 * expanded. Within a directory, directories come first, then files; each group is ordered by
 * name ignoring ASCII case with digit runs compared by value, and ties fall back to the bytes.
 * `.git` is never listed. Unless show_all is set, names starting with "." and names excluded by
 * the .gitignore files from the root down to the listed directory are left out. Names that are
 * empty or longer than FTREE_NAME_MAX, and entries beyond FTREE_MAX_ENTRIES, are not listed.
 */
typedef struct {
    HeapBuf root;
    HeapBuf names;
    HeapBuf entries;
    uint64_t dead_names;
    uint32_t selected;
    uint32_t scroll_top;
} FileTree;

void ftree_init(FileTree* tree);
void ftree_destroy(FileTree* tree);

/* dir may be relative; the root is stored absolute with symlinks resolved. */
[[nodiscard]] ExecStatus ftree_set_root(
    FileTree* tree,
    Arena* scratch,
    ByteSlice dir,
    bool show_all
);

bool ftree_has_root(const FileTree* tree);
ByteSlice ftree_root(const FileTree* tree);
uint32_t ftree_count(const FileTree* tree);
const TreeEntry* ftree_entry(const FileTree* tree, uint32_t idx);
ByteSlice ftree_name(const FileTree* tree, const TreeEntry* entry);

/* The absolute path of an entry, and its path below the root without a leading slash. */
[[nodiscard]] ExecStatus ftree_path(
    const FileTree* tree,
    uint32_t idx,
    Arena* scratch,
    ByteSlice* out
);
[[nodiscard]] ExecStatus ftree_rel_path(
    const FileTree* tree,
    uint32_t idx,
    Arena* scratch,
    ByteSlice* out
);

/* FTREE_NONE for a top-level entry. */
uint32_t ftree_parent(const FileTree* tree, uint32_t idx);

/* One past the last descendant of idx. */
uint32_t ftree_subtree_end(const FileTree* tree, uint32_t idx);

/* STATUS_ERR_OVERFLOW when the tree is full or too deep; nothing changes then. */
[[nodiscard]] ExecStatus ftree_expand(FileTree* tree, Arena* scratch, uint32_t idx, bool show_all);
void ftree_collapse(FileTree* tree, uint32_t idx);

/* Lists everything again, keeping the expanded directories and the selection by path. */
[[nodiscard]] ExecStatus ftree_refresh(FileTree* tree, Arena* scratch, bool show_all);

/*
 * Expands the ancestors of an absolute path below the root and reports its entry;
 * STATUS_ERR_NOT_FOUND when the path is outside the root or not listed (hidden or ignored).
 */
[[nodiscard]] ExecStatus ftree_reveal(
    FileTree* tree,
    Arena* scratch,
    ByteSlice abs_path,
    bool show_all,
    uint32_t* out_idx
);

/* Whether text may name one path component the user types: valid UTF-8 without controls. */
bool ftree_name_is_plain(ByteSlice name);

/* The listing order of two names (see FileTree). */
int32_t ftree_name_compare(ByteSlice a, ByteSlice b);
