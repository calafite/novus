#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t IGNORE_PATTERN_MAX = 1024;
constexpr uint32_t IGNORE_RULES_MAX = 16384;
constexpr uint32_t IGNORE_SEGS_MAX = 96;

typedef enum : uint8_t {
    IGNORE_UNSET = 0,
    IGNORE_EXCLUDED,
    IGNORE_INCLUDED,
} IgnoreVerdict;

/*
 * One pattern of a .gitignore file with its decorations stripped: the leading "!", the leading
 * and trailing "/" and the escapes of trailing spaces are folded into the flags and the stored
 * text. An anchored rule (a "/" at the start or middle of the pattern) matches the whole path
 * relative to the directory of the file; any other rule matches a single name at any depth.
 */
typedef struct {
    uint32_t off;
    uint32_t len;
    bool negated;
    bool dir_only;
    bool anchored;
} IgnoreRule;

typedef struct {
    HeapBuf text;
    HeapBuf rules;
} IgnoreSet;

void ignore_set_init(IgnoreSet* set);
void ignore_set_destroy(IgnoreSet* set);

/*
 * Appends the rules of one .gitignore file: "#" comments, blank lines and rules longer than
 * IGNORE_PATTERN_MAX are skipped, and rules beyond IGNORE_RULES_MAX are dropped.
 */
[[nodiscard]] ExecStatus ignore_set_parse(IgnoreSet* set, ByteSlice source);

uint32_t ignore_set_count(const IgnoreSet* set);

/*
 * The verdict of the last rule that matches rel_path, a "/"-separated path below the directory
 * of the file the rules came from. A path inside an excluded directory is excluded whatever
 * later rules say, as in git. Paths deeper than IGNORE_SEGS_MAX segments yield IGNORE_UNSET.
 */
IgnoreVerdict ignore_set_match(const IgnoreSet* set, ByteSlice rel_path, bool is_dir);
