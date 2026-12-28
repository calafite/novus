/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#include "lsp/ui.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/overlay.h"
#include "lsp_test_internal.h"
#include "ui_internal.h"

#include <assert.h>

/**
 * allocate an opaque empty LSP UI popup and inflight request tracker backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_ui_create(Allocator allocator, LspUi** out_ui) {
    if (out_ui == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    *out_ui = nullptr;
    void* raw = nullptr;
    TRY(allocator_alloc(allocator, sizeof(LspUi), alignof(LspUi), &raw));
    LspUi* ui = reinterpret_cast(LspUi*, raw);
    *ui = (LspUi){ .allocator = allocator };
    *out_ui = ui;
    return STATUS_OK;
}

/**
 * release all heap buffers owned by ui and free ui itself; ignores null.
 */
void lsp_ui_destroy(LspUi* ui) {
    if (ui == nullptr) {
        return;
    }
    Allocator allocator = ui->allocator;
    byte_buffer_destroy(ui->hover.text);
    byte_buffer_destroy(ui->hover.styles);
    byte_buffer_destroy(ui->sig.text);
    byte_buffer_destroy(ui->actions.json);
    byte_buffer_destroy(ui->actions.spans);
    allocator_free(allocator, ui, sizeof(LspUi));
}

/**
 * dismiss the hover popup and clear its text and style buffers.
 */
void lsp_ui_close_hover(LspUi* ui) {
    if (ui == nullptr) {
        return;
    }
    ui->hover.open = false;
    ui->hover.scroll = 0;
    byte_buffer_clear(ui->hover.text);
    byte_buffer_clear(ui->hover.styles);
}

/**
 * dismiss the signature help popup and reset its highlight span.
 */
void lsp_ui_close_signature(LspUi* ui) {
    if (ui == nullptr) {
        return;
    }
    ui->sig.open = false;
    byte_buffer_clear(ui->sig.text);
    ui->sig.hl_start = 0;
    ui->sig.hl_end = 0;
}

/**
 * dismiss both hover and signature help popups.
 */
void lsp_ui_close_all(LspUi* ui) {
    lsp_ui_close_hover(ui);
    lsp_ui_close_signature(ui);
}

/**
 * return true when either the hover or signature help popup is currently open.
 */
[[nodiscard]] bool lsp_ui_any_open(const LspUi* ui) {
    if (ui == nullptr) {
        return false;
    }
    return ui->hover.open || ui->sig.open;
}

/**
 * return true when the hover popup is currently open.
 */
[[nodiscard]] bool lsp_ui_hover_open(const LspUi* ui) {
    if (ui == nullptr) {
        return false;
    }
    return ui->hover.open;
}

/**
 * return a read-only snapshot of the hover popup state and borrowed slices.
 */
[[nodiscard]] LspHoverView lsp_ui_hover(const LspUi* ui) {
    assert(ui != nullptr);
    return (LspHoverView){
        .text = byte_buffer_slice(ui->hover.text),
        .styles = byte_buffer_slice(ui->hover.styles),
        .scroll = ui->hover.scroll,
        .open = ui->hover.open,
        .truncated = ui->hover.truncated,
    };
}

/**
 * ensure slot holds an allocated ByteBuffer backed by allocator.
 */
static ExecStatus ensure_ui_buf(Allocator allocator, ByteBuffer** slot) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * replace hover popup content and open it, or close it when text is empty.
 */
[[nodiscard]] ExecStatus lsp_ui_show_hover(LspUi* ui, ByteSlice text, ByteSlice styles) {
    assert(ui != nullptr);
    if (text.len == 0) {
        lsp_ui_close_hover(ui);
        return STATUS_OK;
    }
    ExecStatus status = ensure_ui_buf(ui->allocator, &ui->hover.text);
    if (status == STATUS_OK) {
        status = ensure_ui_buf(ui->allocator, &ui->hover.styles);
    }
    if (status == STATUS_OK) {
        byte_buffer_clear(ui->hover.text);
        byte_buffer_clear(ui->hover.styles);
        ui->hover.truncated = false;
        status = byte_buffer_append(ui->hover.text, text);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(ui->hover.styles, styles);
    }
    if (status != STATUS_OK) {
        lsp_ui_close_hover(ui);
        return status;
    }
    ui->hover.scroll = 0;
    ui->hover.open = true;
    return STATUS_OK;
}

/**
 * set the vertical scroll offset of the hover popup.
 */
void lsp_ui_set_hover_scroll(LspUi* ui, u32 scroll) {
    assert(ui != nullptr);
    ui->hover.scroll = scroll;
}

/**
 * return true when the signature help popup is currently open.
 */
[[nodiscard]] bool lsp_ui_signature_open(const LspUi* ui) {
    if (ui == nullptr) {
        return false;
    }
    return ui->sig.open;
}

/**
 * return a read-only snapshot of the signature help popup state and borrowed slice.
 */
[[nodiscard]] LspSignatureView lsp_ui_signature(const LspUi* ui) {
    assert(ui != nullptr);
    return (LspSignatureView){
        .text = byte_buffer_slice(ui->sig.text),
        .hl_start = ui->sig.hl_start,
        .hl_end = ui->sig.hl_end,
        .open = ui->sig.open,
    };
}

/**
 * replace signature help content and open it, or close it when text is empty.
 */
[[nodiscard]] ExecStatus lsp_ui_show_signature(
    LspUi* ui,
    ByteSlice text,
    u32 hl_start,
    u32 hl_end
) {
    assert(ui != nullptr);
    if (text.len == 0) {
        lsp_ui_close_signature(ui);
        return STATUS_OK;
    }
    ExecStatus status = ensure_ui_buf(ui->allocator, &ui->sig.text);
    if (status == STATUS_OK) {
        byte_buffer_clear(ui->sig.text);
        status = byte_buffer_append(ui->sig.text, text);
    }
    if (status != STATUS_OK) {
        lsp_ui_close_signature(ui);
        return status;
    }
    ui->sig.hl_start = hl_start;
    ui->sig.hl_end = hl_end;
    ui->sig.open = true;
    return STATUS_OK;
}

/**
 * return true when a semantic token request is currently inflight.
 */
[[nodiscard]] bool lsp_ui_sem_pending(const LspUi* ui) {
    assert(ui != nullptr);
    return ui->sem_req.id != 0;
}

/**
 * sort stored hints and stamp them with the next monotonic epoch from ui.
 */
void lsp_ui_stamp_hints(LspUi* ui, LspHints* hints) {
    assert(ui != nullptr);
    assert(hints != nullptr);
    lsp_hints_finish(hints, &ui->virt_epoch);
}
