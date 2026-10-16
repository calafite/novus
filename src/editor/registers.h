#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

typedef struct {
    uint8_t raw;
} RegId;

constexpr RegId REG_DEFAULT = { .raw = 0 };
constexpr RegId REG_CLIPBOARD = { .raw = 27 };
constexpr uint8_t REG_COUNT = 28;

typedef struct {
    HeapBuf bytes;
    HeapBuf spans;
} RegSlot;

typedef struct {
    RegSlot slots[REG_COUNT];
    RegId last_yank;
} Registers;

static inline bool reg_id_eq(RegId a, RegId b) {
    return a.raw == b.raw;
}

void reg_slot_init(RegSlot* slot);
void reg_slot_destroy(RegSlot* slot);
[[nodiscard]] ExecStatus reg_slot_push(RegSlot* slot, ByteSlice value);
uint64_t reg_slot_count(const RegSlot* slot);
ByteSlice reg_slot_value(const RegSlot* slot, uint64_t index);

void reg_init(Registers* regs);
void reg_destroy(Registers* regs);

/* `"` is the default register, a-z are named, `+` is the system clipboard. */
bool reg_from_char(uint32_t ch, RegId* out);

/* Moves the slot's contents into the register and records it as the last yank. */
void reg_commit(Registers* regs, RegId id, RegSlot* slot);

/*
 * Reads resolve the clipboard register to the last internal yank when nothing was yanked into
 * it, because the system clipboard cannot be read back synchronously.
 */
uint64_t reg_count(const Registers* regs, RegId id);
ByteSlice reg_value(const Registers* regs, RegId id, uint64_t index);
