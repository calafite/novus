/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/byte_buffer.h"
#include "core/types.h"
#include "lsp/lsp.h"

constexpr u32 LSP_HOVER_MAX_BYTES = 16384;
constexpr u32 LSP_HOVER_MAX_LINES = 400;
constexpr u32 LSP_HOVER_WRAP_COLS = 78;
constexpr u32 LSP_SIGNATURE_MAX_BYTES = 512;
constexpr u32 LSP_NAV_MAX_TARGETS = 1000;
constexpr u32 LSP_EDITS_MAX = 100000;
constexpr u32 LSP_ACTIONS_MAX = 200;

typedef struct {
    u64 id;
    u32 buffer;
    LspReqKind kind;
} LspInflight;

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

typedef struct LspUi {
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
} LspUi;

/**
 * initialize all LSP UI popup and cached request buffers to empty.
 */
void lsp_ui_init(LspUi* ui);

/**
 * release all heap buffers owned by the LSP UI state.
 */
void lsp_ui_destroy(LspUi* ui);

/**
 * dismiss the hover popup and clear its text and style buffers.
 */
void lsp_ui_close_hover(LspUi* ui);

/**
 * dismiss the signature help popup and reset its highlight span.
 */
void lsp_ui_close_signature(LspUi* ui);

/**
 * dismiss both hover and signature help popups.
 */
void lsp_ui_close_all(LspUi* ui);

/**
 * return true when either the hover or signature help popup is currently open.
 */
bool lsp_ui_any_open(const LspUi* ui);
