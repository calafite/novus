#pragma once

#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

/*
 * Hand-written emitters for the text-bearing parts of outgoing messages, which must stream
 * without building a document. Invalid UTF-8 bytes are written as U+FFFD, which is what the
 * server then holds.
 */
[[nodiscard]] ExecStatus jsonw_raw(PageList* out, ByteSlice text);
[[nodiscard]] ExecStatus jsonw_string(PageList* out, ByteSlice text);
[[nodiscard]] ExecStatus jsonw_u64(PageList* out, uint64_t value);
