/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u32 FTREE_MAX_DEPTH = 64U;
constexpr u32 FTREE_MAX_ENTRIES = 65536U;
constexpr u32 FTREE_NAME_MAX = 1024U;
constexpr u32 FTREE_NONE = UINT32_MAX;

/**
 * describes one visible row stored flat in display order.
 *
 * expanded directories are followed immediately by their descendants, so expand
 * and collapse splice contiguous ranges without recursion.
 */
typedef struct {
    u32 name_off;
    u32 name_len;
    u16 depth;
    bool is_dir;
    bool expanded;
    bool is_last;
} TreeEntry;

typedef struct FileTree FileTree;

/**
 * allocates an empty file tree backed by the supplied allocator.
 *
 * leaves out_tree set to null on error.
 *
 * @param allocator valid allocator owning the handle and backing buffers.
 * @param out_tree non-null output receiving the created file tree handle.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_create(Allocator allocator, FileTree** out_tree);

/**
 * releases a file tree and all owned storage.
 *
 * safely ignores a null tree pointer.
 *
 * @param tree file tree handle to destroy, or null for a no-op.
 */
void ftree_destroy(FileTree* tree);

/**
 * loads root_path as the tree root with symlinks resolved and lists top-level entries.
 *
 * leaves the previous tree contents intact on failure.
 *
 * @param tree non-null file tree handle to update.
 * @param scratch non-null scratch arena for temporary paths and listings.
 * @param root_path directory path to load, absolute or relative.
 * @param show_all true to include dotfiles and gitignored entries.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_set_root(
    FileTree* tree,
    Arena* scratch,
    ByteSlice root_path,
    bool show_all
);

/**
 * reports whether the file tree currently holds a root directory.
 *
 * @param tree file tree handle to inspect, or null.
 * @return true when a root path has been loaded.
 */
[[nodiscard]] bool ftree_has_root(const FileTree* tree);

/**
 * returns the resolved absolute root directory path.
 *
 * @param tree file tree handle to inspect, or null.
 * @return root path slice, or an empty slice when unset or null.
 */
[[nodiscard]] ByteSlice ftree_root(const FileTree* tree);

/**
 * returns the number of visible entries currently in the tree.
 *
 * @param tree file tree handle to inspect, or null.
 * @return entry count, or zero when tree is null.
 */
[[nodiscard]] u32 ftree_count(const FileTree* tree);

/**
 * returns the selected row index.
 *
 * @param tree file tree handle to inspect, or null.
 * @return current selected index, or zero when tree is null.
 */
[[nodiscard]] u32 ftree_selected(const FileTree* tree);

/**
 * updates the selected row index without clamping against entry count.
 *
 * @param tree non-null file tree handle to update.
 * @param index new selected entry index.
 */
void ftree_set_selected(FileTree* tree, u32 index);

/**
 * returns the index of the first scrolled row.
 *
 * @param tree file tree handle to inspect, or null.
 * @return current scroll offset, or zero when tree is null.
 */
[[nodiscard]] u32 ftree_scroll_top(const FileTree* tree);

/**
 * updates the index of the first scrolled row.
 *
 * @param tree non-null file tree handle to update.
 * @param index new scroll offset.
 */
void ftree_set_scroll_top(FileTree* tree, u32 index);

/**
 * returns a read-only pointer to the visible entry at index.
 *
 * @param tree non-null file tree handle to query.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @return pointer to the entry record.
 */
[[nodiscard]] const TreeEntry* ftree_entry(const FileTree* tree, u32 index);

/**
 * returns the entry name slice stored in the tree name table.
 *
 * @param tree non-null file tree handle owning the entry.
 * @param entry non-null entry pointer obtained from tree.
 * @return byte slice containing the entry basename.
 */
[[nodiscard]] ByteSlice ftree_name(const FileTree* tree, const TreeEntry* entry);

/**
 * builds the absolute filesystem path for the entry at index.
 *
 * @param tree non-null file tree handle to query.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @param scratch non-null arena receiving the formatted path.
 * @param out_path non-null output receiving the absolute path slice.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_path(
    const FileTree* tree,
    u32 index,
    Arena* scratch,
    ByteSlice* out_path
);

/**
 * builds the root-relative path without a leading slash for the entry at index.
 *
 * @param tree non-null file tree handle to query.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @param scratch non-null arena receiving the formatted path.
 * @param out_path non-null output receiving the relative path slice.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_rel_path(
    const FileTree* tree,
    u32 index,
    Arena* scratch,
    ByteSlice* out_path
);

/**
 * returns the parent directory entry index, or FTREE_NONE for top-level entries.
 *
 * @param tree non-null file tree handle to query.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @return parent entry index or FTREE_NONE.
 */
[[nodiscard]] u32 ftree_parent(const FileTree* tree, u32 index);

/**
 * returns one past the last descendant entry of index.
 *
 * @param tree non-null file tree handle to query.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @return exclusive end index of the subtree rooted at index.
 */
[[nodiscard]] u32 ftree_subtree_end(const FileTree* tree, u32 index);

/**
 * expands the directory entry at index by splicing its sorted children inline.
 *
 * returns STATUS_ERR_OVERFLOW without modifying the tree when too deep or full.
 *
 * @param tree non-null file tree handle to update.
 * @param scratch non-null scratch arena for listing and ignore matching.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @param show_all true to include dotfiles and gitignored entries.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_expand(FileTree* tree, Arena* scratch, u32 index, bool show_all);

/**
 * collapses the expanded directory entry at index, removing its descendants.
 *
 * @param tree non-null file tree handle to update.
 * @param index valid entry index strictly less than ftree_count(tree).
 */
void ftree_collapse(FileTree* tree, u32 index);

/**
 * reloads the tree from disk while preserving expanded directories and selection by path.
 *
 * @param tree non-null file tree handle to refresh.
 * @param scratch non-null scratch arena for temporary snapshots and listings.
 * @param show_all true to include dotfiles and gitignored entries.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_refresh(FileTree* tree, Arena* scratch, bool show_all);

/**
 * expands ancestors of abs_path below the root and reports its resulting entry index.
 *
 * returns STATUS_ERR_NOT_FOUND when abs_path is outside the root or excluded.
 *
 * @param tree non-null file tree handle to search and expand.
 * @param scratch non-null scratch arena for intermediate listings.
 * @param abs_path absolute path below the tree root.
 * @param show_all true to include dotfiles and gitignored entries.
 * @param out_index non-null output receiving the revealed entry index.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_reveal(
    FileTree* tree,
    Arena* scratch,
    ByteSlice abs_path,
    bool show_all,
    u32* out_index
);

/**
 * tests whether name is valid plain UTF-8 text suitable for a single path component.
 *
 * @param name candidate component name slice.
 * @return true when non-empty, bounded, non-dot, slash-free, and free of control bytes.
 */
[[nodiscard]] bool ftree_name_is_plain(ByteSlice name);

/**
 * compares two entry names ignoring ASCII case with natural digit-run ordering.
 *
 * falls back to raw byte ordering when folded comparison and leading zeros tie.
 *
 * @param left first entry name slice.
 * @param right second entry name slice.
 * @return negative if left precedes right, zero if equal, or positive otherwise.
 */
[[nodiscard]] i32 ftree_name_compare(ByteSlice left, ByteSlice right);
