#pragma once

#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

/* Opens every path as a buffer and shows the first; an empty list starts on a scratch buffer. */
[[nodiscard]] ExecStatus app_run(const ByteSlice* paths, uint32_t count);
