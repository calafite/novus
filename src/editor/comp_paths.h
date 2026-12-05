#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "editor/comp_types.h"

#include <stdint.h>

constexpr uint32_t COMP_PATH_SCAN_MAX = 512;

bool comp_path_byte(uint8_t byte);

/*
 * Recognizes a path in the bytes before the cursor: the trailing run of path characters, when it
 * contains a slash and does not start with two (a comment or a URL's authority). out_len is the
 * run's length and out_back the length of its last component.
 */
bool comp_path_token(ByteSlice before, uint32_t* out_len, uint32_t* out_back);

/*
 * Appends the entries of the directory a path token names as candidates that replace back bytes
 * before the cursor. Relative tokens resolve against the directory of file_path first and then
 * the working directory; "~/" resolves against $HOME. A directory that cannot be listed adds
 * nothing. Listings are cached in comp for the session. seq numbers the items from *seq on.
 */
[[nodiscard]] ExecStatus comp_paths_gather(
    CompState* comp,
    ByteSlice token,
    ByteSlice file_path,
    uint32_t back,
    uint32_t* seq
);
