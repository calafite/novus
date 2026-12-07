#include "editor/registers.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

void reg_slot_init(RegSlot* slot) {
    assert(slot != nullptr);
    heap_buf_init(&slot->bytes);
    heap_buf_init(&slot->spans);
}

void reg_slot_destroy(RegSlot* slot) {
    assert(slot != nullptr);
    heap_buf_destroy(&slot->bytes);
    heap_buf_destroy(&slot->spans);
}

[[nodiscard]] ExecStatus reg_slot_push(RegSlot* slot, ByteSlice value) {
    assert(slot != nullptr);
    ByteSpan span = { .off = slot->bytes.len, .len = value.len };
    ExecStatus st = heap_buf_append(&slot->bytes, value.ptr, value.len);
    if (st != STATUS_OK) {
        return st;
    }
    st = heap_buf_append(&slot->spans, &span, (uint64_t)sizeof(span));
    if (st != STATUS_OK) {
        slot->bytes.len = span.off;
    }
    return st;
}

uint64_t reg_slot_count(const RegSlot* slot) {
    assert(slot != nullptr);
    return slot->spans.len / (uint64_t)sizeof(ByteSpan);
}

ByteSlice reg_slot_value(const RegSlot* slot, uint64_t index) {
    assert(index < reg_slot_count(slot));
    ByteSpan span = ((const ByteSpan*)slot->spans.data)[index];
    return slice_from_parts(slot->bytes.data + span.off, span.len);
}

void reg_init(Registers* regs) {
    assert(regs != nullptr);
    for (uint8_t i = 0; i < REG_COUNT; i += 1U) {
        reg_slot_init(&regs->slots[i]);
    }
    regs->last_yank = REG_DEFAULT;
}

void reg_destroy(Registers* regs) {
    assert(regs != nullptr);
    for (uint8_t i = 0; i < REG_COUNT; i += 1U) {
        reg_slot_destroy(&regs->slots[i]);
    }
}

bool reg_from_char(uint32_t ch, RegId* out) {
    assert(out != nullptr);
    if (ch == '"') {
        *out = REG_DEFAULT;
        return true;
    }
    if (ch == '+') {
        *out = REG_CLIPBOARD;
        return true;
    }
    if (ch == '/') {
        *out = REG_SEARCH;
        return true;
    }
    if (ch >= 'a' && ch <= 'z') {
        *out = (RegId){ .raw = u8_from_u32(ch - 'a' + 1U) };
        return true;
    }
    return false;
}

void reg_commit(Registers* regs, RegId id, RegSlot* slot) {
    assert(regs != nullptr);
    assert(id.raw < REG_COUNT);
    RegSlot old = regs->slots[id.raw];
    regs->slots[id.raw] = *slot;
    *slot = old;
    regs->last_yank = id;
}

static const RegSlot* resolve(const Registers* regs, RegId id) {
    assert(id.raw < REG_COUNT);
    const RegSlot* slot = &regs->slots[id.raw];
    if (reg_id_eq(id, REG_CLIPBOARD) && reg_slot_count(slot) == 0) {
        return &regs->slots[regs->last_yank.raw];
    }
    return slot;
}

uint64_t reg_count(const Registers* regs, RegId id) {
    assert(regs != nullptr);
    return reg_slot_count(resolve(regs, id));
}

ByteSlice reg_value(const Registers* regs, RegId id, uint64_t index) {
    assert(regs != nullptr);
    return reg_slot_value(resolve(regs, id), index);
}

uint8_t reg_to_char(RegId id) {
    assert(id.raw < REG_COUNT);
    if (reg_id_eq(id, REG_DEFAULT)) {
        return '"';
    }
    if (reg_id_eq(id, REG_CLIPBOARD)) {
        return '+';
    }
    if (reg_id_eq(id, REG_SEARCH)) {
        return '/';
    }
    return u8_from_u32((uint32_t)'a' + (id.raw - 1U));
}

bool reg_is_populated(const Registers* regs, RegId id) {
    assert(regs != nullptr);
    assert(id.raw < REG_COUNT);
    return reg_slot_count(&regs->slots[id.raw]) > 0;
}

ByteSlice reg_slot_preview(const Registers* regs, RegId id) {
    assert(regs != nullptr);
    assert(id.raw < REG_COUNT);
    const RegSlot* slot = &regs->slots[id.raw];
    if (reg_slot_count(slot) == 0) {
        return slice_empty();
    }
    return reg_slot_value(slot, 0);
}
