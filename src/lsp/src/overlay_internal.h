/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/types.h"
#include "lsp/overlay.h"

typedef struct {
    u64 byte;
    u32 text_off;
    u32 text_len;
    bool literal;
} LspHintTooltip;

typedef struct {
    u64 byte;
    u32 uri_off;
    u32 uri_len;
    u32 line;
    u32 character;
} LspHintLocation;

struct LspHints {
    Allocator allocator;
    ByteBuffer* items;
    ByteBuffer* text;
    ByteBuffer* tooltips;
    ByteBuffer* tooltip_text;
    ByteBuffer* locations;
    ByteBuffer* location_uris;
    u64 epoch;
    u64 due_ns;
    u32 lo_line;
    u32 hi_line;
    bool have_range;
    bool stale;
};

struct LspSymbols {
    Allocator allocator;
    ByteBuffer* items;
    ByteBuffer* names;
    u64 due_ns;
    bool stale;
};

struct LspSemanticTokens {
    Allocator allocator;
    ByteBuffer* spans;
    u64 due_ns;
    bool stale;
};

/**
 * initialize embedded inlay hint storage using allocator.
 */
void lsp_hints_init(LspHints* hints, Allocator allocator);

/**
 * release all buffers owned by hints without freeing hints itself.
 */
void lsp_hints_deinit(LspHints* hints);

/**
 * initialize embedded symbol outline storage using allocator.
 */
void lsp_symbols_init(LspSymbols* symbols, Allocator allocator);

/**
 * release all buffers owned by symbols without freeing symbols itself.
 */
void lsp_symbols_deinit(LspSymbols* symbols);

/**
 * initialize embedded semantic token storage using allocator.
 */
void lsp_sem_init(LspSemanticTokens* semantic, Allocator allocator);

/**
 * release all buffers owned by semantic without freeing semantic itself.
 */
void lsp_sem_deinit(LspSemanticTokens* semantic);
