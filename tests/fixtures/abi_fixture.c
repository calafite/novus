/*
 * author: Walter Linhares
 * created: 2026-11-23
 * modified: 2026-12-28
 */

#include <stdint.h>

struct TSLanguage;

[[gnu::visibility("default")]] const struct TSLanguage* tree_sitter_toonew(void);
[[gnu::visibility("default")]] const struct TSLanguage* tree_sitter_tooold(void);

static const uint32_t TOO_NEW[16] = { 99 };
static const uint32_t TOO_OLD[16] = { 12 };

[[gnu::visibility("default")]] const struct TSLanguage* tree_sitter_toonew(void) {
    return (const struct TSLanguage*)TOO_NEW;
}

[[gnu::visibility("default")]] const struct TSLanguage* tree_sitter_tooold(void) {
    return (const struct TSLanguage*)TOO_OLD;
}
