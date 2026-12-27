/*
 * author: Walter Linhares
 * created: 2026-12-07
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"

typedef struct {
    const char* name;
    const char* version;
    const char* url;
    const char* sha256;
    const char* src_dir;
    bool has_scanner;
    const char* highlights_rel;
    const char* const* exts;
    u32 ext_count;
    const char* const* shebangs;
    u32 shebang_count;
} GrammarSpec;

/**
 * return the number of pinned grammar specifications in the built-in catalog.
 *
 * @return total catalog entry count
 */
[[nodiscard]] u32 grammar_catalog_count(void);

/**
 * return the immutable catalog entry at the given zero-based index.
 *
 * @param index zero-based index strictly less than grammar_catalog_count()
 * @return pointer to the catalog entry specification
 */
[[nodiscard]] const GrammarSpec* grammar_catalog_at(u32 index);

/**
 * look up a catalog entry by exact language name.
 *
 * @param name byte slice holding the language name
 * @return matching specification pointer, or null when absent
 */
[[nodiscard]] const GrammarSpec* grammar_catalog_find(ByteSlice name);

/**
 * match a file path and optional first line against catalog extensions and shebangs.
 *
 * checks the final extension before inspecting any direct or env-based shebang.
 *
 * @param path file path or basename slice
 * @param first_line first line of the file for shebang inspection
 * @return matching specification pointer, or null when no entry matches
 */
[[nodiscard]] const GrammarSpec* grammar_catalog_match(ByteSlice path, ByteSlice first_line);
