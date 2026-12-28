/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#include "lsp/ui.h"

#include "core/byte_buffer.h"

/**
 * initialize all backing buffers of an LSP UI state struct.
 */
void lsp_ui_init(LspUi* ui) {
    *ui = (LspUi){ 0 };
}

/**
 * free all backing buffers owned by an LSP UI state struct.
 */
void lsp_ui_destroy(LspUi* ui) {
    byte_buffer_destroy(ui->hover.text);
    byte_buffer_destroy(ui->hover.styles);
    byte_buffer_destroy(ui->sig.text);
    byte_buffer_destroy(ui->actions.json);
    byte_buffer_destroy(ui->actions.spans);
    ui->hover.text = nullptr;
    ui->hover.styles = nullptr;
    ui->sig.text = nullptr;
    ui->actions.json = nullptr;
    ui->actions.spans = nullptr;
}

/**
 * close the hover popup and discard its buffered contents.
 */
void lsp_ui_close_hover(LspUi* ui) {
    ui->hover.open = false;
    ui->hover.scroll = 0;
    byte_buffer_clear(ui->hover.text);
    byte_buffer_clear(ui->hover.styles);
}

/**
 * close the signature help popup and discard its buffered contents.
 */
void lsp_ui_close_signature(LspUi* ui) {
    ui->sig.open = false;
    byte_buffer_clear(ui->sig.text);
    ui->sig.hl_start = 0;
    ui->sig.hl_end = 0;
}

/**
 * close every open LSP popup view.
 */
void lsp_ui_close_all(LspUi* ui) {
    lsp_ui_close_hover(ui);
    lsp_ui_close_signature(ui);
}

/**
 * report whether any LSP popup view is open.
 */
bool lsp_ui_any_open(const LspUi* ui) {
    return ui->hover.open || ui->sig.open;
}
