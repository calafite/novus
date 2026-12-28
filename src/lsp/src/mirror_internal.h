/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "lsp/mirror.h"

struct LspMirror {
    Allocator allocator;
    ByteBuffer* text;
    ByteBuffer* lines;
    ByteBuffer* text_next;
    ByteBuffer* lines_next;
    ByteBuffer* newlines;
};

/**
 * initialize an embedded or stack-local document mirror using allocator.
 */
void lsp_mirror_init(LspMirror* mirror, Allocator allocator);

/**
 * release all heap buffers owned by mirror without freeing mirror itself.
 */
void lsp_mirror_deinit(LspMirror* mirror);
