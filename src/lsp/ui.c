#include "lsp/ui.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

static void completion_init(LspCompletion* comp) {
    *comp = (LspCompletion){ 0 };
    heap_buf_init(&comp->strings);
    heap_buf_init(&comp->items);
    heap_buf_init(&comp->extras);
    heap_buf_init(&comp->matches);
}

static void completion_destroy(LspCompletion* comp) {
    heap_buf_destroy(&comp->strings);
    heap_buf_destroy(&comp->items);
    heap_buf_destroy(&comp->extras);
    heap_buf_destroy(&comp->matches);
}

void lsp_ui_init(LspUi* ui) {
    *ui = (LspUi){ 0 };
    heap_buf_init(&ui->hover.text);
    completion_init(&ui->comp);
    heap_buf_init(&ui->sig.text);
    heap_buf_init(&ui->actions.json);
    heap_buf_init(&ui->actions.spans);
}

void lsp_ui_destroy(LspUi* ui) {
    heap_buf_destroy(&ui->hover.text);
    completion_destroy(&ui->comp);
    heap_buf_destroy(&ui->sig.text);
    heap_buf_destroy(&ui->actions.json);
    heap_buf_destroy(&ui->actions.spans);
}

void lsp_ui_close_hover(LspUi* ui) {
    ui->hover.open = false;
    ui->hover.scroll = 0;
    ui->hover.text.len = 0;
}

void lsp_ui_close_completion(LspUi* ui) {
    LspCompletion* comp = &ui->comp;
    comp->open = false;
    comp->incomplete = false;
    comp->selected = 0;
    comp->scroll = 0;
    comp->strings.len = 0;
    comp->items.len = 0;
    comp->extras.len = 0;
    comp->matches.len = 0;
}

void lsp_ui_close_signature(LspUi* ui) {
    ui->sig.open = false;
    ui->sig.text.len = 0;
    ui->sig.hl_start = 0;
    ui->sig.hl_end = 0;
}

void lsp_ui_close_all(LspUi* ui) {
    lsp_ui_close_hover(ui);
    lsp_ui_close_completion(ui);
    lsp_ui_close_signature(ui);
}

bool lsp_ui_any_open(const LspUi* ui) {
    return ui->hover.open || ui->comp.open || ui->sig.open;
}

uint64_t lsp_comp_item_count(const LspCompletion* comp) {
    return comp->items.len / (uint64_t)sizeof(LspCompItem);
}

const LspCompItem* lsp_comp_items(const LspCompletion* comp) {
    return (const LspCompItem*)comp->items.data;
}

uint64_t lsp_comp_match_count(const LspCompletion* comp) {
    return comp->matches.len / (uint64_t)sizeof(LspCompMatch);
}

const LspCompMatch* lsp_comp_matches(const LspCompletion* comp) {
    return (const LspCompMatch*)comp->matches.data;
}

ByteSlice lsp_comp_string(const LspCompletion* comp, uint32_t off, uint32_t len) {
    return slice_from_parts(comp->strings.data + off, len);
}
