#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

[[nodiscard]] ExecStatus base64_encode(ByteSlice src, HeapBuf* out);
[[nodiscard]] ExecStatus base64_decode(ByteSlice src, HeapBuf* out);
[[nodiscard]] ExecStatus osc52_build_copy(ByteSlice text, HeapBuf* out_seq);
[[nodiscard]] ExecStatus osc52_build_query(HeapBuf* out_seq);
