/*
 * author: Walter Linhares
 * created: 2026-11-23
 * modified: 2026-12-29
 */

#include "core/types.h"

struct TSLanguage;

[[gnu::visibility("default")]] const struct TSLanguage* tree_sitter_toonew(void);
[[gnu::visibility("default")]] const struct TSLanguage* tree_sitter_tooold(void);

static const u32 TOO_NEW[16] = { 99 };
static const u32 TOO_OLD[16] = { 12 };

/**
 * return a fake tree-sitter language handle reporting an ABI version newer than supported.
 *
 * @return pointer to static stub language data
 */
[[gnu::visibility("default")]] const struct TSLanguage* tree_sitter_toonew(void) {
    return reinterpret_cast(const struct TSLanguage*, TOO_NEW);
}

/**
 * return a fake tree-sitter language handle reporting an ABI version older than supported.
 *
 * @return pointer to static stub language data
 */
[[gnu::visibility("default")]] const struct TSLanguage* tree_sitter_tooold(void) {
    return reinterpret_cast(const struct TSLanguage*, TOO_OLD);
}
