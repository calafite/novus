/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2026-12-31
 */
#pragma once

#include "buffer/change.h"
#include "core/types.h"

/**
 * ensure capacity so that recording up to record_count records cannot fail.
 *
 * @param changes non-null change set to grow
 * @param record_count total number of records to make room for
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null changes,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus change_set_reserve(ChangeSet* changes, u64 record_count);

/**
 * compose a later change set into an earlier one with one linear merge.
 *
 * the later records are positioned in the text the earlier set produces. the result matches
 * recording each later edit in ascending order: touching spans merge and net no-ops vanish.
 * leaves changes untouched on failure, and cannot fail once room for both has been reserved.
 *
 * @param changes non-null earlier change set replaced by the composition
 * @param later non-null later change set, distinct from changes
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on size overflow, or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus change_set_compose(ChangeSet* changes, const ChangeSet* later);
