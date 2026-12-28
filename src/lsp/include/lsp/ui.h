/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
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
    ByteSlice text;
    ByteSlice styles;
    u32 scroll;
    bool open;
    bool truncated;
} LspHoverView;

typedef struct {
    ByteSlice text;
    u32 hl_start;
    u32 hl_end;
    bool open;
} LspSignatureView;

typedef struct LspUi LspUi;

/**
 * allocate an opaque empty LSP UI popup and inflight request tracker backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_ui_create(Allocator allocator, LspUi** out_ui);

/**
 * release all heap buffers owned by ui and free ui itself; ignores null.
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
[[nodiscard]] bool lsp_ui_any_open(const LspUi* ui);

/**
 * return true when the hover popup is currently open.
 */
[[nodiscard]] bool lsp_ui_hover_open(const LspUi* ui);

/**
 * return a read-only snapshot of the hover popup state and borrowed slices.
 */
[[nodiscard]] LspHoverView lsp_ui_hover(const LspUi* ui);

/**
 * replace hover popup content and open it, or close it when text is empty.
 */
[[nodiscard]] ExecStatus lsp_ui_show_hover(LspUi* ui, ByteSlice text, ByteSlice styles);

/**
 * set the vertical scroll offset of the hover popup.
 */
void lsp_ui_set_hover_scroll(LspUi* ui, u32 scroll);

/**
 * return true when the signature help popup is currently open.
 */
[[nodiscard]] bool lsp_ui_signature_open(const LspUi* ui);

/**
 * return a read-only snapshot of the signature help popup state and borrowed slice.
 */
[[nodiscard]] LspSignatureView lsp_ui_signature(const LspUi* ui);

/**
 * replace signature help content and open it, or close it when text is empty.
 */
[[nodiscard]] ExecStatus lsp_ui_show_signature(LspUi* ui, ByteSlice text, u32 hl_start, u32 hl_end);
