/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u32 IGNORE_PATTERN_MAX = 1024U;
constexpr u32 IGNORE_RULES_MAX = 16384U;
constexpr u32 IGNORE_SEGS_MAX = 96U;

typedef enum : u8 {
    IGNORE_UNSET = 0,
    IGNORE_EXCLUDED,
    IGNORE_INCLUDED,
} IgnoreVerdict;

typedef struct IgnoreSet IgnoreSet;

/**
 * allocates an empty ignore rule set backed by the supplied allocator.
 *
 * leaves out_set set to null on error.
 *
 * @param allocator valid allocator owning the handle and backing buffers.
 * @param out_set non-null output receiving the created rule set handle.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ignore_set_create(Allocator allocator, IgnoreSet** out_set);

/**
 * releases an ignore rule set and all owned rule storage.
 *
 * safely ignores a null rule set pointer.
 *
 * @param set rule set handle to destroy, or null for a no-op.
 */
void ignore_set_destroy(IgnoreSet* set);

/**
 * appends the rules parsed from one .gitignore file.
 *
 * comments, blank lines, and patterns longer than IGNORE_PATTERN_MAX are skipped.
 * rules beyond IGNORE_RULES_MAX are ignored.
 *
 * @param set non-null rule set handle to populate.
 * @param source byte slice containing the ignore file contents.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ignore_set_parse(IgnoreSet* set, ByteSlice source);

/**
 * returns the number of compiled rules stored in the set.
 *
 * @param set rule set handle to inspect, or null.
 * @return rule count, or zero when set is null.
 */
[[nodiscard]] u32 ignore_set_count(const IgnoreSet* set);

/**
 * evaluates the verdict of the last matching rule for a relative path.
 *
 * a path inside an excluded directory remains excluded regardless of later rules.
 * paths deeper than IGNORE_SEGS_MAX segments yield IGNORE_UNSET.
 *
 * @param set non-null rule set handle to query.
 * @param rel_path slash-separated path relative to the rule file directory.
 * @param is_dir true when the target path names a directory.
 * @return matching verdict, or IGNORE_UNSET when no rule applies.
 */
[[nodiscard]] IgnoreVerdict ignore_set_match(const IgnoreSet* set, ByteSlice rel_path, bool is_dir);
