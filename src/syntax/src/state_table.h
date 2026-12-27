/*
 * author: Walter Linhares
 * created: 2026-11-15
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"

constexpr u32 STATE_RECORD_MAX = 64;
constexpr u32 STATE_TABLE_MAX_RECORDS = 1U << 16;

/**
 * clear all interned records and hash slots while retaining allocated capacity.
 *
 * @param table non-null state table handle
 */
void state_table_clear(StateTable* table);

/**
 * return the number of non-empty interned state records in table.
 *
 * @param table non-null state table handle
 * @return count of interned records excluding handle zero
 */
[[nodiscard]] u32 state_table_count(const StateTable* table);

/**
 * intern record into table and return its stable LineState handle.
 *
 * returns STATUS_ERR_OVERFLOW with out set to LINE_STATE_DEFAULT when record exceeds
 * STATE_RECORD_MAX or the table holds STATE_TABLE_MAX_RECORDS records.
 *
 * @param table non-null state table handle
 * @param record serialized lexer state bytes
 * @param out non-null output receiving the interned handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW on limit, or STATUS_ERR_OOM
 * on growth failure
 */
[[nodiscard]] ExecStatus state_table_intern(StateTable* table, ByteSlice record, LineState* out);

/**
 * retrieve the byte record associated with state.
 *
 * @param table non-null state table handle
 * @param state previously interned handle, or LINE_STATE_DEFAULT
 * @return slice viewing the interned bytes, or an empty slice for handle zero
 */
[[nodiscard]] ByteSlice state_table_get(const StateTable* table, LineState state);
