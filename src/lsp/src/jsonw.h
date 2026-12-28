/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#pragma once

#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"

/**
 * append raw pre-encoded bytes to an outgoing message page list.
 */
[[nodiscard]] ExecStatus jsonw_raw(PageList* out, ByteSlice text);

/**
 * append text as a quoted JSON string with invalid UTF-8 bytes replaced by U+FFFD.
 */
[[nodiscard]] ExecStatus jsonw_string(PageList* out, ByteSlice text);

/**
 * append an unsigned 64-bit integer in base 10.
 */
[[nodiscard]] ExecStatus jsonw_u64(PageList* out, u64 value);
