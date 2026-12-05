#include "editor/comp_types.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

void comp_state_init(CompState* comp) {
    *comp = (CompState){ 0 };
    heap_buf_init(&comp->strings);
    heap_buf_init(&comp->items);
    heap_buf_init(&comp->extras);
    heap_buf_init(&comp->matches);
    heap_buf_init(&comp->dirs);
}

void comp_state_destroy(CompState* comp) {
    heap_buf_destroy(&comp->strings);
    heap_buf_destroy(&comp->items);
    heap_buf_destroy(&comp->extras);
    heap_buf_destroy(&comp->matches);
    heap_buf_destroy(&comp->dirs);
}

void comp_state_reset(CompState* comp) {
    comp->strings.len = 0;
    comp->items.len = 0;
    comp->extras.len = 0;
    comp->matches.len = 0;
    comp->selected = 0;
    comp->scroll = 0;
    comp->seq = 0;
    comp->lsp_items = 0;
    comp->lsp_strings = 0;
    comp->gather_plen = 0;
    comp->incomplete = false;
    comp->open = false;
}

uint64_t comp_item_count(const CompState* comp) {
    return comp->items.len / (uint64_t)sizeof(CompItem);
}

const CompItem* comp_items(const CompState* comp) {
    return (const CompItem*)comp->items.data;
}

uint64_t comp_match_count(const CompState* comp) {
    return comp->matches.len / (uint64_t)sizeof(CompMatch);
}

const CompMatch* comp_matches(const CompState* comp) {
    return (const CompMatch*)comp->matches.data;
}

ByteSlice comp_string(const CompState* comp, uint32_t off, uint32_t len) {
    return slice_from_parts(comp->strings.data + off, len);
}

[[nodiscard]] ExecStatus comp_store(CompState* comp, ByteSlice text, uint32_t* off, uint32_t* len) {
    if (comp->strings.len + text.len > COMP_STRINGS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    *off = u32_from_u64(comp->strings.len);
    ExecStatus st = text.len == 0 ? STATUS_OK : heap_buf_append(&comp->strings, text.ptr, text.len);
    *len = u32_from_u64(comp->strings.len - *off);
    return st;
}
