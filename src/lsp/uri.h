#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

/* file:// plus the path with every byte outside the unreserved set and '/' percent-encoded. */
[[nodiscard]] ExecStatus lsp_uri_from_path(ByteSlice path, HeapBuf* out);

/*
 * Decodes a file URI into an absolute path. STATUS_ERR_INVALID for other schemes, a non-empty
 * host other than localhost, malformed escapes or a decoded NUL.
 */
[[nodiscard]] ExecStatus lsp_uri_to_path(ByteSlice uri, HeapBuf* out);

/* Equality that treats an escaped byte and the byte itself as the same. */
bool lsp_uri_equal(ByteSlice a, ByteSlice b);
