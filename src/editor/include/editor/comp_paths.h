/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "editor/comp_types.h"

constexpr u32 COMP_PATH_SCAN_MAX = 512;

/**
 * reports whether a byte can appear in a path completion token.
 *
 * @param byte raw byte to classify.
 * @return true when byte is a valid path character.
 */
[[nodiscard]] bool comp_path_byte(u8 byte);

/**
 * recognizes a path in the bytes before the cursor as the trailing run of path
 * characters containing a slash and not starting with two slashes.
 *
 * @param before text preceding the cursor.
 * @param out_len destination for total token length, must not be null.
 * @param out_back destination for trailing component length, must not be null.
 * @return true when a valid path token is found.
 */
[[nodiscard]] bool comp_path_token(ByteSlice before, u32* out_len, u32* out_back);

/**
 * appends entries of the directory named by a path token as completion items
 * replacing back bytes before the cursor. relative tokens try the directory
 * of file_path before the working directory; tilde paths expand home.
 * listings are cached in comp for the session.
 *
 * @param comp completion state receiving candidates and cache entries.
 * @param token recognized path token before the cursor.
 * @param file_path path of the current file for relative resolution.
 * @param back byte count of the trailing path component being replaced.
 * @param seq monotonic sequence counter incremented per added item.
 * @return success, or out-of-memory if caching or appending fails.
 */
[[nodiscard]] ExecStatus comp_paths_gather(
    CompState* comp,
    ByteSlice token,
    ByteSlice file_path,
    u32 back,
    u32* seq
);
