/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-30
 */
#include "mruby_internal.h"

#include "core/clock.h"
#include "core/types.h"
#include "script/script.h"

#include <mruby.h>
#include <mruby/error.h>
#include <mruby/variable.h>

static constexpr u32 CHECK_STEPS = 128U;
static constexpr u32 GRACE_STEPS = 256U;
static constexpr u64 NS_PER_MS = 1000000ULL;
static constexpr ScriptLimits DEFAULT_LIMITS = {
    .snippet_ms = 2000U,
    .event_ms = 2000U,
    .command_ms = 10000U,
};

static void budget_hook(
    mrb_state* mrb,
    const struct mrb_irep* irep,
    const mrb_code* code,
    mrb_value* regs
);

/**
 * define and root the timeout class inside a protected mruby call.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data unused.
 * @return nil after initialization.
 */
static mrb_value init_budget_body(mrb_state* mrb, void* user_data) {
    static_cast(void, user_data);
    ScriptVm* vm = vm_from_mrb(mrb);
    vm->timeout_cls = mrb_define_class_under(mrb, vm->novus_mod, "Timeout", E_EXCEPTION);
    mrb_iv_set(
        mrb, mrb_obj_value(vm->novus_mod), mrb_intern_lit(mrb, "__novus_timeout_class"),
        mrb_obj_value(vm->timeout_cls)
    );
    mrb->code_fetch_hook = budget_hook;
    return mrb_nil_value();
}

/**
 * raise the timeout exception, naming the limit of the current budget.
 *
 * @param mrb active mruby interpreter state.
 * @param user_data unused.
 * @return unreachable nil value.
 */
mrb_value script_raise_timeout(mrb_state* mrb, void* user_data) {
    static_cast(void, user_data);
    const ScriptVm* vm = vm_from_mrb(mrb);
    mrb_raisef(
        mrb, vm->timeout_cls, "stopped: Ruby code used more than %i ms of processor time",
        static_cast(mrb_int, vm->budget.limit_ms)
    );
    return mrb_nil_value();
}

/**
 * report whether the running budget has used up its processor time.
 *
 * one thread cannot use more processor time than has passed on the wall clock,
 * so the expensive processor clock is read only once enough wall time is gone.
 *
 * @param budget budget with a deadline.
 * @return true once the deadline has passed.
 */
static bool deadline_passed(ScriptBudget* budget) {
    const u64 wall = clock_mono_ns();
    if (wall < budget->check_at_ns) {
        return false;
    }
    const u64 used = clock_cpu_ns();
    if (used >= budget->deadline_ns) {
        return true;
    }
    budget->check_at_ns = wall + (budget->deadline_ns - used);
    return false;
}

/**
 * raise a timeout between two instructions once the budget is spent.
 *
 * the first raise leaves a short grace for ensure blocks. after it, code that
 * rescued the exception gets a single instruction between raises: enough to
 * enter a handler, whose own first instruction still counts as covered by it,
 * but not enough to retry.
 *
 * @param mrb active mruby interpreter state.
 * @param irep unused code being executed.
 * @param code unused next instruction.
 * @param regs unused registers.
 */
static void budget_hook(
    mrb_state* mrb,
    const struct mrb_irep* irep,
    const mrb_code* code,
    mrb_value* regs
) {
    static_cast(void, irep);
    static_cast(void, code);
    static_cast(void, regs);
    ScriptVm* vm = vm_from_mrb(mrb);
    ScriptBudget* budget = &vm->budget;
    if (budget->deadline_ns == 0U) {
        return;
    }
    if (budget->steps > 1U) {
        budget->steps -= 1U;
        return;
    }
    if (budget->spent) {
        budget->steps = 2U;
    } else if (!deadline_passed(budget)) {
        budget->steps = CHECK_STEPS;
        return;
    } else {
        budget->spent = true;
        budget->steps = GRACE_STEPS;
    }
    static_cast(void, script_raise_timeout(mrb, nullptr));
}

/**
 * define the timeout exception and start checking the budget between instructions.
 *
 * it derives from Exception, so a plain rescue does not catch it. the class is
 * rooted, because a script can remove the constant that names it.
 *
 * @param vm active scripting runtime under initialization.
 */
ExecStatus script_init_budget(ScriptVm* vm) {
    mrb_state* mrb = vm->mrb;
    vm->limits = DEFAULT_LIMITS;
    mrb_bool failed = false;
    static_cast(void, mrb_protect_error(mrb, init_budget_body, nullptr, &failed));
    if (failed) {
        return STATUS_ERR_OOM;
    }
    return STATUS_OK;
}

/**
 * replace the processor time limits.
 *
 * @param vm non-null scripting runtime handle.
 * @param limits new limits; zero removes a limit.
 */
void script_vm_set_limits(ScriptVm* vm, ScriptLimits limits) {
    vm->limits = limits;
}

/**
 * start timing a Ruby call. inside another timed call the earlier deadline holds.
 *
 * @param vm active scripting runtime.
 * @param limit_ms processor time allowed in milliseconds, or zero for no limit.
 * @return previous budget, to be passed to script_budget_end.
 */
[[nodiscard]] ScriptBudget script_budget_begin(ScriptVm* vm, u32 limit_ms) {
    const ScriptBudget previous = vm->budget;
    if (limit_ms == 0U || previous.spent) {
        return previous;
    }
    const u64 allowed = static_cast(u64, limit_ms) * NS_PER_MS;
    const u64 deadline = clock_cpu_ns() + allowed;
    if (previous.deadline_ns == 0U || deadline < previous.deadline_ns) {
        vm->budget = (ScriptBudget){
            .deadline_ns = deadline,
            .check_at_ns = clock_mono_ns() + allowed,
            .limit_ms = limit_ms,
            .steps = CHECK_STEPS,
        };
    }
    return previous;
}

/**
 * stop timing a Ruby call and resume the budget of the call around it, checking
 * that one at its next instruction.
 *
 * @param vm active scripting runtime.
 * @param previous budget returned by the matching script_budget_begin.
 */
void script_budget_end(ScriptVm* vm, ScriptBudget previous) {
    const bool shared = vm->budget.deadline_ns == previous.deadline_ns;
    if (shared && vm->budget.spent) {
        return;
    }
    vm->budget = previous;
    if (!previous.spent) {
        vm->budget.steps = 1U;
    }
}
