/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "config/toml_doc.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"

struct TomlDoc {
    Allocator allocator;
    ByteBuffer* nodes;
    ByteBuffer* pool;
};
