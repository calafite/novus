/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
 */
#include "lsp/ui.h"

#include "core/mem.h"

/**
 * initialize all backing buffers of an LSP UI state struct.
 */
void lsp_ui_init(LspUi* ui) {
    *ui = (LspUi){ 0 };
    heap_buf_init(&ui->hover.text);
    heap_buf_init(&ui->hover.styles);
    heap_buf_init(&ui->sig.text);
    heap_buf_init(&ui->actions.json);
    heap_buf_init(&ui->actions.spans);
}

/**
 * free all backing buffers owned by an LSP UI state struct.
 */
void lsp_ui_destroy(LspUi* ui) {
    heap_buf_destroy(&ui->hover.text);
    heap_buf_destroy(&ui->hover.styles);
    heap_buf_destroy(&ui->sig.text);
    heap_buf_destroy(&ui->actions.json);
    heap_buf_destroy(&ui->actions.spans);
}

/**
 * close the hover popup and discard its buffered contents.
 */
void lsp_ui_close_hover(LspUi* ui) {
    ui->hover.open = false;
    ui->hover.scroll = 0;
    ui->hover.text.len = 0;
    ui->hover.styles.len = 0;
}

/**
 * close the signature help popup and discard its buffered contents.
 */
void lsp_ui_close_signature(LspUi* ui) {
    ui->sig.open = false;
    ui->sig.text.len = 0;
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
