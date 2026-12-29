/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "cmd_registry.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex.h"
#include "ex_internal.h"
#include "fault_allocator.h"
#include "test_harness.h"
#include "workspace.h"
#include "workspace_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static constexpr u64 OOM_MAX_STEPS = 4096U;
static constexpr u64 ARENA_CAP = 64ULL * 1024ULL;
static constexpr u32 EXPECTED_BUILTINS = 57U;

typedef struct {
    u32 calls;
    u32 arg_count;
    bool saw_bang;
    u8 first_arg[32];
    u64 first_len;
} DynState;

/**
 * record dynamic command invocation details into the caller-owned state struct.
 *
 * @param context pointer to DynState registered with the command.
 * @param command active ex command execution context.
 * @return success status STATUS_OK.
 */
static ExecStatus dyn_record(void* context, const ExCmdCtx* command) {
    DynState* state = static_cast(DynState*, context);
    state->calls += 1U;
    state->arg_count = command->command->arg_count;
    state->saw_bang = command->command->bang;
    state->first_len = 0U;
    if (command->command->arg_count > 0U) {
        ByteSlice arg = command->command->args[0];
        u64 copy_len = min_u64(arg.len, static_cast(u64, sizeof(state->first_arg)));
        if (copy_len > 0U) {
            memcpy(state->first_arg, arg.ptr, copy_len);
        }
        state->first_len = copy_len;
    }
    ws_set_message(command->workspace, "dyn ok");
    return STATUS_OK;
}

/**
 * verify command handler stub returning STATUS_OK without touching context.
 *
 * @param context unused callback context.
 * @param command unused execution context.
 * @return success status STATUS_OK.
 */
static ExecStatus noop_cmd(void* context, const ExCmdCtx* command) {
    static_cast(void, context);
    static_cast(void, command);
    return STATUS_OK;
}

/**
 * verify add, lookup by name and alias, count, index access, and string copying.
 */
static void test_add_and_find(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    CommandRegistry* reg = nullptr;
    TEST_ASSERT(cmd_reg_create(fault_allocator_iface(&fault), &reg) == STATUS_OK);
    TEST_ASSERT(cmd_reg_count(reg) == 0U);
    TEST_ASSERT(cmd_reg_at(reg, 0U) == nullptr);
    TEST_ASSERT(cmd_reg_find(reg, SLICE_LIT("greet")) == nullptr);

    char name_buf[] = "greet";
    char alias_buf[] = "hi";
    char usage_buf[] = "usage: :greet [who]";
    CmdSpec spec = {
        .name = slice_from_cstr(name_buf),
        .alias = slice_from_cstr(alias_buf),
        .min_args = 0U,
        .max_args = 1U,
        .flags = EX_CMD_ALLOW_BANG | EX_CMD_CHECK_ARGC,
        .usage = slice_from_cstr(usage_buf),
        .run = noop_cmd,
        .is_dynamic = true,
    };
    TEST_ASSERT(cmd_reg_add(reg, &spec) == STATUS_OK);

    memset(name_buf, 'X', sizeof(name_buf) - 1U);
    memset(alias_buf, 'Y', sizeof(alias_buf) - 1U);
    memset(usage_buf, 'Z', sizeof(usage_buf) - 1U);

    TEST_ASSERT(cmd_reg_count(reg) == 1U);
    const CmdView* by_name = cmd_reg_find(reg, SLICE_LIT("greet"));
    const CmdView* by_alias = cmd_reg_find(reg, SLICE_LIT("hi"));
    const CmdView* by_index = cmd_reg_at(reg, 0U);
    TEST_ASSERT(by_name != nullptr && by_name == by_alias && by_name == by_index);
    TEST_ASSERT(slice_eq(by_name->name, SLICE_LIT("greet")));
    TEST_ASSERT(slice_eq(by_name->alias, SLICE_LIT("hi")));
    TEST_ASSERT(slice_eq(by_name->usage, SLICE_LIT("usage: :greet [who]")));
    TEST_ASSERT(by_name->is_dynamic);
    TEST_ASSERT(cmd_reg_at(reg, 1U) == nullptr);

    cmd_reg_destroy(reg);
    cmd_reg_destroy(nullptr);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify duplicate name/alias rejection and invalid spec validation.
 */
static void test_conflicts_and_invalid(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    CommandRegistry* reg = nullptr;
    TEST_ASSERT(cmd_reg_create(fault_allocator_iface(&fault), &reg) == STATUS_OK);

    CmdSpec base = {
        .name = SLICE_LIT("alpha"),
        .alias = SLICE_LIT("al"),
        .min_args = 0U,
        .max_args = 2U,
        .flags = EX_CMD_CHECK_ARGC,
        .run = noop_cmd,
    };
    TEST_ASSERT(cmd_reg_add(reg, &base) == STATUS_OK);

    CmdSpec dup_name = { .name = SLICE_LIT("alpha"), .run = noop_cmd };
    CmdSpec name_hits_alias = { .name = SLICE_LIT("al"), .run = noop_cmd };
    CmdSpec alias_hits_name = {
        .name = SLICE_LIT("beta"),
        .alias = SLICE_LIT("alpha"),
        .run = noop_cmd,
    };
    CmdSpec alias_hits_alias = {
        .name = SLICE_LIT("gamma"),
        .alias = SLICE_LIT("al"),
        .run = noop_cmd,
    };
    TEST_ASSERT(cmd_reg_add(reg, &dup_name) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(cmd_reg_add(reg, &name_hits_alias) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(cmd_reg_add(reg, &alias_hits_name) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(cmd_reg_add(reg, &alias_hits_alias) == STATUS_ERR_CONFLICT);

    CmdSpec empty_name = { .name = slice_empty(), .run = noop_cmd };
    CmdSpec self_alias = {
        .name = SLICE_LIT("self"),
        .alias = SLICE_LIT("self"),
        .run = noop_cmd,
    };
    CmdSpec bad_arity = {
        .name = SLICE_LIT("arity"),
        .min_args = 3U,
        .max_args = 1U,
        .flags = EX_CMD_CHECK_ARGC,
        .run = noop_cmd,
    };
    TEST_ASSERT(cmd_reg_add(reg, &empty_name) == STATUS_ERR_INVALID);
    TEST_ASSERT(cmd_reg_add(reg, &self_alias) == STATUS_ERR_INVALID);
    TEST_ASSERT(cmd_reg_add(reg, &bad_arity) == STATUS_ERR_INVALID);
    TEST_ASSERT(cmd_reg_count(reg) == 1U);

    cmd_reg_destroy(reg);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * assert that replacing builtins or targeting an alias fails with conflict.
 *
 * @param registry command registry under test.
 */
static void assert_replace_conflicts(CommandRegistry* registry) {
    CmdSpec clobber_name = {
        .name = SLICE_LIT("w"),
        .run = noop_cmd,
        .is_dynamic = true,
    };
    CmdSpec clobber_alias = {
        .name = SLICE_LIT("write"),
        .run = noop_cmd,
        .is_dynamic = true,
    };
    TEST_ASSERT(cmd_reg_replace(registry, &clobber_name) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(cmd_reg_replace(registry, &clobber_alias) == STATUS_ERR_CONFLICT);

    CmdSpec replace_via_alias = {
        .name = SLICE_LIT("pr"),
        .run = noop_cmd,
        .is_dynamic = true,
    };
    TEST_ASSERT(cmd_reg_replace(registry, &replace_via_alias) == STATUS_ERR_CONFLICT);
}

/**
 * verify replace updates dynamic commands, adds missing ones, and protects builtins.
 */
static void test_replace_rules(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    CommandRegistry* reg = nullptr;
    TEST_ASSERT(cmd_reg_create(fault_allocator_iface(&fault), &reg) == STATUS_OK);

    CmdSpec builtin = {
        .name = SLICE_LIT("w"),
        .alias = SLICE_LIT("write"),
        .run = noop_cmd,
        .is_dynamic = false,
    };
    CmdSpec other = {
        .name = SLICE_LIT("peer"),
        .alias = SLICE_LIT("pr"),
        .run = noop_cmd,
        .is_dynamic = true,
    };
    TEST_ASSERT(cmd_reg_add(reg, &builtin) == STATUS_OK);
    TEST_ASSERT(cmd_reg_add(reg, &other) == STATUS_OK);
    assert_replace_conflicts(reg);

    u32 marker_a = 1U;
    u32 marker_b = 2U;
    CmdSpec fresh = {
        .name = SLICE_LIT("custom"),
        .alias = SLICE_LIT("cu"),
        .context = &marker_a,
        .run = noop_cmd,
        .is_dynamic = true,
    };
    TEST_ASSERT(cmd_reg_replace(reg, &fresh) == STATUS_OK);
    TEST_ASSERT(cmd_reg_count(reg) == 3U);

    CmdSpec collide_alias = {
        .name = SLICE_LIT("custom"),
        .alias = SLICE_LIT("pr"),
        .context = &marker_b,
        .run = noop_cmd,
        .is_dynamic = true,
    };
    TEST_ASSERT(cmd_reg_replace(reg, &collide_alias) == STATUS_ERR_CONFLICT);

    CmdSpec updated = {
        .name = SLICE_LIT("custom"),
        .alias = SLICE_LIT("cx"),
        .usage = SLICE_LIT("usage: :custom"),
        .context = &marker_b,
        .run = noop_cmd,
        .is_dynamic = true,
    };
    TEST_ASSERT(cmd_reg_replace(reg, &updated) == STATUS_OK);
    TEST_ASSERT(cmd_reg_count(reg) == 3U);
    TEST_ASSERT(cmd_reg_find(reg, SLICE_LIT("cu")) == nullptr);
    const CmdView* found = cmd_reg_find(reg, SLICE_LIT("cx"));
    TEST_ASSERT(found != nullptr && found->context == &marker_b);
    TEST_ASSERT(slice_eq(found->usage, SLICE_LIT("usage: :custom")));
    TEST_ASSERT(cmd_reg_at(reg, 2U) == found);

    cmd_reg_destroy(reg);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify remove deletes dynamic commands, rejects builtins, and ignores alias-only matches.
 */
static void test_remove_rules(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    CommandRegistry* reg = nullptr;
    TEST_ASSERT(cmd_reg_create(fault_allocator_iface(&fault), &reg) == STATUS_OK);

    CmdSpec builtin = {
        .name = SLICE_LIT("w"),
        .alias = SLICE_LIT("write"),
        .run = noop_cmd,
        .is_dynamic = false,
    };
    CmdSpec first = {
        .name = SLICE_LIT("alpha"),
        .alias = SLICE_LIT("al"),
        .usage = SLICE_LIT("usage: :alpha"),
        .run = noop_cmd,
        .is_dynamic = true,
    };
    CmdSpec second = {
        .name = SLICE_LIT("beta"),
        .alias = SLICE_LIT("be"),
        .run = noop_cmd,
        .is_dynamic = true,
    };
    TEST_ASSERT(cmd_reg_add(reg, &builtin) == STATUS_OK);
    TEST_ASSERT(cmd_reg_add(reg, &first) == STATUS_OK);
    TEST_ASSERT(cmd_reg_add(reg, &second) == STATUS_OK);

    TEST_ASSERT(cmd_reg_remove(nullptr, SLICE_LIT("alpha")) == STATUS_ERR_INVALID);
    TEST_ASSERT(cmd_reg_remove(reg, slice_empty()) == STATUS_ERR_INVALID);
    TEST_ASSERT(cmd_reg_remove(reg, SLICE_LIT("missing")) == STATUS_ERR_NOT_FOUND);
    TEST_ASSERT(cmd_reg_remove(reg, SLICE_LIT("al")) == STATUS_ERR_NOT_FOUND);
    TEST_ASSERT(cmd_reg_remove(reg, SLICE_LIT("w")) == STATUS_ERR_CONFLICT);
    TEST_ASSERT(cmd_reg_remove(reg, SLICE_LIT("write")) == STATUS_ERR_NOT_FOUND);
    TEST_ASSERT(cmd_reg_count(reg) == 3U);

    TEST_ASSERT(cmd_reg_remove(reg, SLICE_LIT("alpha")) == STATUS_OK);
    TEST_ASSERT(cmd_reg_count(reg) == 2U);
    TEST_ASSERT(cmd_reg_find(reg, SLICE_LIT("alpha")) == nullptr);
    TEST_ASSERT(cmd_reg_find(reg, SLICE_LIT("al")) == nullptr);
    TEST_ASSERT(cmd_reg_find(reg, SLICE_LIT("beta")) != nullptr);
    TEST_ASSERT(slice_eq(cmd_reg_at(reg, 1U)->name, SLICE_LIT("beta")));

    TEST_ASSERT(cmd_reg_add(reg, &first) == STATUS_OK);
    TEST_ASSERT(cmd_reg_count(reg) == 3U);
    TEST_ASSERT(cmd_reg_remove(reg, SLICE_LIT("alpha")) == STATUS_OK);

    cmd_reg_destroy(reg);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify prefix matching returns sorted names and aliases and respects cap.
 */
static void test_match_prefix(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    CommandRegistry* reg = nullptr;
    TEST_ASSERT(cmd_reg_create(fault_allocator_iface(&fault), &reg) == STATUS_OK);

    CmdSpec items[] = {
        { .name = SLICE_LIT("zeta"), .alias = SLICE_LIT("bd"), .run = noop_cmd },
        { .name = SLICE_LIT("bn"), .alias = SLICE_LIT("bnext"), .run = noop_cmd },
        { .name = SLICE_LIT("b"), .alias = SLICE_LIT("buffer"), .run = noop_cmd },
        { .name = SLICE_LIT("quit"), .run = noop_cmd },
    };
    for (u32 idx = 0U; idx < 4U; idx += 1U) {
        TEST_ASSERT(cmd_reg_add(reg, &items[idx]) == STATUS_OK);
    }

    ByteSlice out[8] = { 0 };
    u32 count = 0U;
    TEST_ASSERT(cmd_reg_match_prefix(reg, SLICE_LIT("b"), out, 8U, &count) == STATUS_OK);
    TEST_ASSERT(count == 5U);
    TEST_ASSERT(slice_eq(out[0], SLICE_LIT("b")));
    TEST_ASSERT(slice_eq(out[1], SLICE_LIT("bd")));
    TEST_ASSERT(slice_eq(out[2], SLICE_LIT("bn")));
    TEST_ASSERT(slice_eq(out[3], SLICE_LIT("bnext")));
    TEST_ASSERT(slice_eq(out[4], SLICE_LIT("buffer")));

    ByteSlice small[2] = { 0 };
    count = 0U;
    TEST_ASSERT(cmd_reg_match_prefix(reg, SLICE_LIT("b"), small, 2U, &count) == STATUS_OK);
    TEST_ASSERT(count == 2U);
    TEST_ASSERT(slice_eq(small[0], SLICE_LIT("b")));
    TEST_ASSERT(slice_eq(small[1], SLICE_LIT("bd")));

    count = 99U;
    TEST_ASSERT(cmd_reg_match_prefix(reg, SLICE_LIT("zzz"), out, 8U, &count) == STATUS_OK);
    TEST_ASSERT(count == 0U);
    TEST_ASSERT(
        cmd_reg_match_prefix(reg, SLICE_LIT("b"), nullptr, 1U, &count) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(cmd_reg_match_prefix(reg, SLICE_LIT("b"), nullptr, 0U, &count) == STATUS_OK);
    TEST_ASSERT(count == 0U);

    cmd_reg_destroy(reg);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * assert that the workspace registry contains the expected builtin commands.
 *
 * @param registry workspace command registry.
 */
static void assert_builtin_commands(CommandRegistry* registry) {
    TEST_ASSERT(registry != nullptr);
    TEST_ASSERT(cmd_reg_count(registry) == EXPECTED_BUILTINS);
    TEST_ASSERT(cmd_reg_find(registry, SLICE_LIT("write")) != nullptr);
    TEST_ASSERT(cmd_reg_find(registry, SLICE_LIT("quit")) != nullptr);
    TEST_ASSERT(cmd_reg_find(registry, SLICE_LIT("inspect")) != nullptr);
    TEST_ASSERT(cmd_reg_find(registry, SLICE_LIT("grep")) != nullptr);
    TEST_ASSERT(cmd_reg_find(registry, SLICE_LIT("eval")) != nullptr);
    TEST_ASSERT(cmd_reg_find(registry, SLICE_LIT("ruby-load")) != nullptr);
    TEST_ASSERT(cmd_reg_find(registry, SLICE_LIT("git-preview")) != nullptr);
    TEST_ASSERT(cmd_reg_find(registry, SLICE_LIT("git-stage")) != nullptr);
    TEST_ASSERT(cmd_reg_find(registry, SLICE_LIT("git-revert")) != nullptr);
}

/**
 * verify workspace registers builtins and dispatches dynamic commands with context.
 */
static void test_workspace_dispatch(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &scratch) == STATUS_OK);

    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), scratch, open, &ws) == STATUS_OK);
    CommandRegistry* reg = ws_commands(ws);
    assert_builtin_commands(reg);

    DynState state = { 0 };
    CmdSpec dyn = {
        .name = SLICE_LIT("zhello"),
        .alias = SLICE_LIT("zh"),
        .min_args = 0U,
        .max_args = 1U,
        .flags = EX_CMD_ALLOW_BANG | EX_CMD_CHECK_ARGC,
        .run = dyn_record,
        .context = &state,
        .is_dynamic = true,
    };
    TEST_ASSERT(cmd_reg_add(reg, &dyn) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":zhello! world")) == STATUS_OK);
    TEST_ASSERT(state.calls == 1U);
    TEST_ASSERT(state.saw_bang);
    TEST_ASSERT(state.arg_count == 1U);
    TEST_ASSERT(slice_eq(slice_from_parts(state.first_arg, state.first_len), SLICE_LIT("world")));

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":zh")) == STATUS_OK);
    TEST_ASSERT(state.calls == 2U);
    TEST_ASSERT(!state.saw_bang);
    TEST_ASSERT(state.arg_count == 0U);

    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT(":zh a b")) == STATUS_ERR_INVALID);
    TEST_ASSERT(state.calls == 2U);

    ByteSlice cands[8] = { 0 };
    ExCandList list = { .items = cands, .count = 0U, .capacity = 8U };
    ExCompleteCtx comp = {
        .workspace = ws,
        .list = &list,
        .frame = scratch,
        .prefix = SLICE_LIT("zh"),
    };
    TEST_ASSERT(ex_cmd_complete_name(&comp) == STATUS_OK);
    TEST_ASSERT(list.count == 2U);
    TEST_ASSERT(slice_eq(cands[0], SLICE_LIT("zh")));
    TEST_ASSERT(slice_eq(cands[1], SLICE_LIT("zhello")));

    CmdSpec clobber = { .name = SLICE_LIT("w"), .run = noop_cmd, .is_dynamic = true };
    TEST_ASSERT(cmd_reg_replace(reg, &clobber) == STATUS_ERR_CONFLICT);

    ws_destroy(ws);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * exercise one registry lifecycle sequence under the active fault allocator.
 *
 * @param allocator fault-injecting allocator handle.
 * @return success status STATUS_OK, or the injected failure status.
 */
static ExecStatus run_reg_oom_scenario(Allocator allocator) {
    CommandRegistry* reg = nullptr;
    TRY(cmd_reg_create(allocator, &reg));
    u32 marker_a = 10U;
    u32 marker_b = 20U;
    ExecStatus status = STATUS_OK;
    CmdSpec first = {
        .name = SLICE_LIT("one"),
        .alias = SLICE_LIT("o1"),
        .usage = SLICE_LIT("usage: :one"),
        .context = &marker_a,
        .run = noop_cmd,
        .is_dynamic = true,
    };
    CmdSpec second = {
        .name = SLICE_LIT("two"),
        .alias = SLICE_LIT("o2"),
        .context = &marker_a,
        .run = noop_cmd,
        .is_dynamic = true,
    };
    CmdSpec replaced = {
        .name = SLICE_LIT("one"),
        .alias = SLICE_LIT("ox"),
        .usage = SLICE_LIT("usage: :one [x]"),
        .context = &marker_b,
        .run = noop_cmd,
        .is_dynamic = true,
    };
    status = cmd_reg_add(reg, &first);
    if (status == STATUS_OK) {
        status = cmd_reg_add(reg, &second);
    }
    if (status == STATUS_OK) {
        status = cmd_reg_replace(reg, &replaced);
        if (status != STATUS_OK) {
            const CmdView* kept = cmd_reg_find(reg, SLICE_LIT("o1"));
            TEST_ASSERT(kept != nullptr && kept->context == &marker_a);
        }
    }
    cmd_reg_destroy(reg);
    return status;
}

/**
 * sweep OOM injection points across standalone registry and workspace startup.
 */
static void test_oom_sweeps(void) {
    u64 reg_ooms = 0U;
    for (u64 fail_at = 0U; fail_at < OOM_MAX_STEPS; fail_at += 1U) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_at);
        ExecStatus status = run_reg_oom_scenario(fault_allocator_iface(&fault));
        fault_allocator_disarm(&fault);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (status == STATUS_OK) {
            break;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        reg_ooms += 1U;
    }
    TEST_ASSERT(reg_ooms > 0U);

    u64 ws_ooms = 0U;
    for (u64 fail_at = 0U; fail_at < OOM_MAX_STEPS; fail_at += 1U) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        Arena* scratch = nullptr;
        TEST_ASSERT(arena_create(ARENA_CAP, &scratch) == STATUS_OK);
        fault_allocator_arm(&fault, fail_at);
        Workspace* ws = nullptr;
        WsOpenSpec open = { .rows = 24U, .cols = 80U };
        ExecStatus status = ws_create(fault_allocator_iface(&fault), scratch, open, &ws);
        fault_allocator_disarm(&fault);
        if (status == STATUS_OK) {
            TEST_ASSERT(cmd_reg_count(ws_commands(ws)) == EXPECTED_BUILTINS);
            ws_destroy(ws);
        }
        arena_destroy(scratch);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (status == STATUS_OK) {
            break;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        ws_ooms += 1U;
    }
    TEST_ASSERT(ws_ooms > 0U);
    printf(
        "  oom sweep cmd_registry: reg=%" PRIu64 " ws=%" PRIu64 " fail-points\n", reg_ooms, ws_ooms
    );
}

/**
 * execute all CommandRegistry unit, integration, and OOM sweep tests.
 *
 * @return zero when all assertions succeed.
 */
int main(void) {
    const TestCase cases[] = {
        { "add_and_find", test_add_and_find },
        { "conflicts_and_invalid", test_conflicts_and_invalid },
        { "replace_rules", test_replace_rules },
        { "remove_rules", test_remove_rules },
        { "match_prefix", test_match_prefix },
        { "workspace_dispatch_and_complete", test_workspace_dispatch },
        { "oom_sweeps", test_oom_sweeps },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
