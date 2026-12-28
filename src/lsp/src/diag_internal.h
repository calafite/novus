/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/types.h"
#include "lsp/diag.h"

struct LspDiagSet {
    Allocator allocator;
    ByteBuffer* items;
    ByteBuffer* msgs;
    u32 counts[LSP_SEV_COUNT];
};

/**
 * initialize an embedded diagnostic set using allocator.
 */
void lsp_diags_init(LspDiagSet* set, Allocator allocator);

/**
 * release all buffers owned by set without freeing set itself.
 */
void lsp_diags_deinit(LspDiagSet* set);
