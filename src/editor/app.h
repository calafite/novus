#pragma once

#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

[[nodiscard]] ExecStatus app_run(const ByteSlice* paths, uint32_t count);
[[nodiscard]] ExecStatus app_run_with_config(
    const ByteSlice* paths,
    uint32_t count,
    ByteSlice rc_path,
    ByteSlice languages_path,
    bool skip_rc,
    bool skip_languages
);
