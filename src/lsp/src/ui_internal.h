/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/types.h"
#include "lsp/ui.h"

typedef struct {
    ByteBuffer* text;
    ByteBuffer* styles;
    u32 scroll;
    bool open;
    bool truncated;
} LspHover;

typedef struct {
    ByteBuffer* text;
    u32 hl_start;
    u32 hl_end;
    bool open;
} LspSignature;

typedef struct {
    ByteBuffer* json;
    ByteBuffer* spans;
    u32 buffer;
    u32 doc_version;
    bool valid;
} LspActions;

typedef struct {
    u64 pos;
    u32 buffer;
    u32 doc_version;
    bool valid;
} LspRenameTarget;

struct LspUi {
    Allocator allocator;
    LspHover hover;
    LspSignature sig;
    LspActions actions;
    LspRenameTarget rename;
    LspInflight hover_req;
    LspInflight nav_req;
    LspInflight comp_req;
    LspInflight sig_req;
    LspInflight hint_req;
    LspInflight sym_req;
    LspInflight sem_req;
    u64 virt_epoch;
};
