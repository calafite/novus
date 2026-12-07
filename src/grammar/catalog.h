#pragma once

#include "core/slice.h"

#include <stdint.h>

typedef struct {
    const char* name;
    const char* version;
    const char* url;
    const char* sha256;
    const char* src_dir;
    bool has_scanner;
    const char* highlights_rel;
    const char* const* exts;
    uint32_t ext_count;
    const char* const* shebangs;
    uint32_t shebang_count;
} GrammarSpec;

uint32_t grammar_catalog_count(void);
const GrammarSpec* grammar_catalog_at(uint32_t index);
const GrammarSpec* grammar_catalog_find(ByteSlice name);
const GrammarSpec* grammar_catalog_match(ByteSlice path, ByteSlice first_line);
