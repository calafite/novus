/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"
#include "workspace.h"

typedef struct ExCmdCtx ExCmdCtx;

/**
 * option flags controlling ex command bang handling, arity checks, and filter dispatch.
 */
typedef enum : u8 {
    EX_CMD_ALLOW_BANG = 1U << 0,
    EX_CMD_CHECK_ARGC = 1U << 1,
    EX_CMD_FILTER = 1U << 2,
    EX_CMD_RAW_TAIL = 1U << 3,
} ExCmdFlag;

/**
 * built-in argument completion strategy attached to a registered command.
 */
typedef enum : u8 {
    EX_ARG_NONE = 0,
    EX_ARG_PATH,
    EX_ARG_BUFFER,
    EX_ARG_LANG,
    EX_ARG_GRAMMAR_CAT,
    EX_ARG_LANG_SUB,
    EX_ARG_SET,
    EX_ARG_MAP,
    EX_ARG_UNMAP,
    EX_ARG_PALETTE,
    EX_ARG_THEME,
} ExArgKind;

/**
 * callback invoked when dispatching a registered command.
 */
typedef ExecStatus (*CmdHandler)(void* context, const ExCmdCtx* command);

/**
 * command registration descriptor whose text slices are copied by the registry.
 */
typedef struct {
    ByteSlice name;
    ByteSlice alias;
    u8 min_args;
    u8 max_args;
    u8 flags;
    FilterKind filter_kind;
    ByteSlice usage;
    ExArgKind complete_kind;
    CmdHandler run;
    void* context;
    bool is_dynamic;
} CmdSpec;

/**
 * immutable snapshot of a registered command borrowing registry-owned strings.
 *
 * pointers and slices remain valid only until the next add, replace, or destroy.
 */
typedef struct {
    ByteSlice name;
    ByteSlice alias;
    u8 min_args;
    u8 max_args;
    u8 flags;
    FilterKind filter_kind;
    ByteSlice usage;
    ExArgKind complete_kind;
    CmdHandler run;
    void* context;
    bool is_dynamic;
} CmdView;

/**
 * allocate and initialize an empty late-bound command registry.
 *
 * leaves out_reg unchanged on failure.
 *
 * @param allocator allocator used for registry and command storage.
 * @param out_reg non-null output receiving the created registry handle.
 * @return success status STATUS_OK, or an invalid-input or allocation error.
 */
[[nodiscard]] ExecStatus cmd_reg_create(Allocator allocator, CommandRegistry** out_reg);

/**
 * release all storage owned by a command registry.
 *
 * safely ignores null pointers.
 *
 * @param registry registry handle to tear down, or null for a no-op.
 */
void cmd_reg_destroy(CommandRegistry* registry);

/**
 * register a new command, copying its name, alias, and usage bytes into owned storage.
 *
 * rejects collisions against any existing command name or alias with STATUS_ERR_CONFLICT.
 * leaves the registry unchanged on failure.
 *
 * @param registry non-null command registry handle.
 * @param spec non-null command specification with non-empty name.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus cmd_reg_add(CommandRegistry* registry, const CmdSpec* spec);

/**
 * replace an existing dynamic command by primary name, or add it when absent.
 *
 * refuses to replace built-in entries, entries matched only by alias, or aliases
 * colliding with another command by returning STATUS_ERR_CONFLICT. preserves the
 * existing command unchanged if allocation fails.
 *
 * @param registry non-null command registry handle.
 * @param spec non-null command specification with non-empty name.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus cmd_reg_replace(CommandRegistry* registry, const CmdSpec* spec);

/**
 * remove a dynamic command matching primary name and release its owned string storage.
 *
 * returns STATUS_ERR_CONFLICT when matching a built-in command and STATUS_ERR_NOT_FOUND
 * when absent or matched only by alias.
 *
 * @param registry non-null command registry handle.
 * @param name non-empty primary command name to remove.
 * @return success status STATUS_OK, or an invalid, conflict, or not-found error.
 */
[[nodiscard]] ExecStatus cmd_reg_remove(CommandRegistry* registry, ByteSlice name);

/**
 * look up a registered command by primary name or alias.
 *
 * @param registry command registry handle, or null.
 * @param name command token to match.
 * @return borrowed command snapshot valid until mutation, or null when absent.
 */
[[nodiscard]] const CmdView* cmd_reg_find(const CommandRegistry* registry, ByteSlice name);

/**
 * return the number of commands currently stored in the registry.
 *
 * @param registry command registry handle, or null.
 * @return total registered command count, or zero when registry is null.
 */
[[nodiscard]] u32 cmd_reg_count(const CommandRegistry* registry);

/**
 * return the borrowed command snapshot at zero-based registration index.
 *
 * @param registry command registry handle, or null.
 * @param index zero-based index below cmd_reg_count(registry).
 * @return borrowed command snapshot valid until mutation, or null if out of range.
 */
[[nodiscard]] const CmdView* cmd_reg_at(const CommandRegistry* registry, u32 index);

/**
 * collect up to limit command names and aliases starting with prefix in sorted order.
 *
 * when more than limit entries match, retains the lexicographically smallest limit slices.
 * returned slices borrow registry-owned storage without allocating heap memory.
 *
 * @param registry non-null command registry handle.
 * @param prefix leading bytes to match against command names and aliases.
 * @param out_matches output array receiving matched slices; may be null only when limit is zero.
 * @param limit maximum number of slices to write into out_matches.
 * @param out_count non-null output receiving the number of written slices.
 * @return success status STATUS_OK, or STATUS_ERR_INVALID for null arguments.
 */
[[nodiscard]] ExecStatus cmd_reg_match_prefix(
    const CommandRegistry* registry,
    ByteSlice prefix,
    ByteSlice* out_matches,
    u32 limit,
    u32* out_count
);
