#include <stdint.h>

struct TSLanguage;

static const uint32_t TOO_NEW[16] = { 99 };
static const uint32_t TOO_OLD[16] = { 12 };

const struct TSLanguage* tree_sitter_toonew(void) {
    return (const struct TSLanguage*)TOO_NEW;
}

const struct TSLanguage* tree_sitter_tooold(void) {
    return (const struct TSLanguage*)TOO_OLD;
}
