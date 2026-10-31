#pragma once

#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

[[nodiscard]] ExecStatus app_run(const ByteSlice* paths, uint32_t count);
