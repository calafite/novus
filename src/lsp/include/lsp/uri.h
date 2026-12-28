/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
 */
#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

/**
 * encode a filesystem path as a file URI with percent-encoding outside unreserved bytes and '/'.
 */
[[nodiscard]] ExecStatus lsp_uri_from_path(ByteSlice path, HeapBuf* out);

/**
 * decode a file URI into an absolute filesystem path.
 *
 * returns STATUS_ERR_INVALID for non-file schemes, hosts other than localhost, malformed
 * percent escapes, or a decoded NUL byte.
 */
[[nodiscard]] ExecStatus lsp_uri_to_path(ByteSlice uri, HeapBuf* out);

/**
 * compare two URIs treating percent-encoded bytes and raw bytes as equal.
 */
bool lsp_uri_equal(ByteSlice first, ByteSlice second);
