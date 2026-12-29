/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "core/allocator.h"
#include "core/arena.h"
#include "core/types.h"
#include "fault_allocator.h"
#include "overlay.h"
#include "term/grid.h"
#include "term/input.h"
#include "test_harness.h"
#include "workspace.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static constexpr u64 OOM_MAX_STEPS = 4096U;
static constexpr u32 ORDER_CAP = 16U;

typedef struct {
    u32 events[ORDER_CAP];
    u32 event_count;
    u32 renders[ORDER_CAP];
    u32 render_count;
    u32 dismisses[ORDER_CAP];
    u32 dismiss_count;
} OrderLog;

typedef struct {
    OrderLog* log;
    u32 tag;
    bool active;
    bool consume;
    ExecStatus event_status;
    ExecStatus render_status;
} StubOverlay;

/**
 * return whether the stub overlay is active.
 *
 * @param context stub overlay state.
 * @return true when stub is marked active.
 */
[[nodiscard]] static bool stub_active(const void* context) {
    const StubOverlay* stub = static_cast(const StubOverlay*, context);
    return stub->active;
}

/**
 * record an event dispatch in the shared log and optionally consume it.
 *
 * @param context stub overlay state.
 * @param event incoming input event.
 * @param frame per-frame scratch arena.
 * @param out_consumed output set to stub's consume flag.
 * @return configured event_status.
 */
[[nodiscard]] static ExecStatus stub_event(
    void* context,
    const InputEvent* event,
    Arena* frame,
    bool* out_consumed
) {
    static_cast(void, event);
    static_cast(void, frame);
    StubOverlay* stub = static_cast(StubOverlay*, context);
    TEST_ASSERT(stub->log->event_count < ORDER_CAP);
    stub->log->events[stub->log->event_count] = stub->tag;
    stub->log->event_count += 1U;
    *out_consumed = stub->consume;
    return stub->event_status;
}

/**
 * record a render pass in the shared log.
 *
 * @param context stub overlay state.
 * @param grid destination cell grid.
 * @param frame per-frame scratch arena.
 * @return configured render_status.
 */
[[nodiscard]] static ExecStatus stub_render(void* context, CellGrid* grid, Arena* frame) {
    static_cast(void, grid);
    static_cast(void, frame);
    StubOverlay* stub = static_cast(StubOverlay*, context);
    TEST_ASSERT(stub->log->render_count < ORDER_CAP);
    stub->log->renders[stub->log->render_count] = stub->tag;
    stub->log->render_count += 1U;
    return stub->render_status;
}

/**
 * record dismissal in the shared log and deactivate the stub overlay.
 *
 * @param context stub overlay state.
 */
static void stub_dismiss(void* context) {
    StubOverlay* stub = static_cast(StubOverlay*, context);
    TEST_ASSERT(stub->log->dismiss_count < ORDER_CAP);
    stub->log->dismisses[stub->log->dismiss_count] = stub->tag;
    stub->log->dismiss_count += 1U;
    stub->active = false;
}

static const OverlayVtable FULL_VT = {
    .name = "full",
    .is_active = stub_active,
    .handle_event = stub_event,
    .render = stub_render,
    .dismiss = stub_dismiss,
};

static const OverlayVtable LOW_VT = {
    .name = "low",
    .is_active = stub_active,
    .handle_event = stub_event,
    .render = stub_render,
    .dismiss = stub_dismiss,
};

static const OverlayVtable MID_VT = {
    .name = "mid",
    .is_active = stub_active,
    .handle_event = stub_event,
    .render = stub_render,
    .dismiss = stub_dismiss,
};

static const OverlayVtable HIGH_VT = {
    .name = "high",
    .is_active = stub_active,
    .handle_event = stub_event,
    .render = stub_render,
    .dismiss = stub_dismiss,
};

static const OverlayVtable NO_DISMISS_VT = {
    .name = "no_dismiss",
    .is_active = stub_active,
    .handle_event = nullptr,
    .render = stub_render,
    .dismiss = nullptr,
};

/**
 * verify higher priority receives events first and renders last, including tie order.
 */
static void test_priority_order(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    CellGrid* grid = nullptr;
    OverlayStack* stack = nullptr;
    TEST_ASSERT(arena_create(4096U, &frame) == STATUS_OK);
    TEST_ASSERT(cell_grid_create(fault_allocator_iface(&fault), 4U, 8U, &grid) == STATUS_OK);
    TEST_ASSERT(overlay_stack_create(fault_allocator_iface(&fault), &stack) == STATUS_OK);

    OrderLog log = { 0 };
    StubOverlay high = { .log = &log, .tag = 3U, .active = true };
    StubOverlay low = { .log = &log, .tag = 1U, .active = true };
    StubOverlay mid = { .log = &log, .tag = 2U, .active = true };
    StubOverlay mid_tie = { .log = &log, .tag = 20U, .active = true };

    TEST_ASSERT(overlay_stack_register(stack, (OverlayEntry){ &high, &HIGH_VT, 50 }) == STATUS_OK);
    TEST_ASSERT(overlay_stack_register(stack, (OverlayEntry){ &low, &LOW_VT, -5 }) == STATUS_OK);
    TEST_ASSERT(overlay_stack_register(stack, (OverlayEntry){ &mid, &MID_VT, 10 }) == STATUS_OK);
    TEST_ASSERT(
        overlay_stack_register(stack, (OverlayEntry){ &mid_tie, &FULL_VT, 10 }) == STATUS_OK
    );

    InputEvent event = { .kind = INPUT_EVENT_KEY };
    bool consumed = true;
    TEST_ASSERT(overlay_stack_dispatch(stack, &event, frame, &consumed) == STATUS_OK);
    TEST_ASSERT(!consumed);
    TEST_ASSERT(log.event_count == 4U);
    TEST_ASSERT(log.events[0] == 3U && log.events[1] == 20U);
    TEST_ASSERT(log.events[2] == 2U && log.events[3] == 1U);

    TEST_ASSERT(overlay_stack_render(stack, grid, frame) == STATUS_OK);
    TEST_ASSERT(log.render_count == 4U);
    TEST_ASSERT(log.renders[0] == 1U && log.renders[1] == 2U);
    TEST_ASSERT(log.renders[2] == 20U && log.renders[3] == 3U);

    overlay_stack_destroy(stack);
    cell_grid_destroy(grid);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify a consuming overlay short-circuits lower-priority dispatch and propagates errors.
 */
static void test_consumption_and_errors(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    CellGrid* grid = nullptr;
    OverlayStack* stack = nullptr;
    TEST_ASSERT(arena_create(4096U, &frame) == STATUS_OK);
    TEST_ASSERT(cell_grid_create(fault_allocator_iface(&fault), 4U, 8U, &grid) == STATUS_OK);
    TEST_ASSERT(overlay_stack_create(fault_allocator_iface(&fault), &stack) == STATUS_OK);

    OrderLog log = { 0 };
    StubOverlay low = { .log = &log, .tag = 1U, .active = true };
    StubOverlay mid = { .log = &log, .tag = 2U, .active = true, .consume = true };
    StubOverlay high = { .log = &log, .tag = 3U, .active = true };
    TEST_ASSERT(overlay_stack_register(stack, (OverlayEntry){ &low, &LOW_VT, 1 }) == STATUS_OK);
    TEST_ASSERT(overlay_stack_register(stack, (OverlayEntry){ &mid, &MID_VT, 2 }) == STATUS_OK);
    TEST_ASSERT(overlay_stack_register(stack, (OverlayEntry){ &high, &HIGH_VT, 3 }) == STATUS_OK);

    InputEvent event = { .kind = INPUT_EVENT_KEY };
    bool consumed = false;
    TEST_ASSERT(overlay_stack_dispatch(stack, &event, frame, &consumed) == STATUS_OK);
    TEST_ASSERT(consumed);
    TEST_ASSERT(log.event_count == 2U);
    TEST_ASSERT(log.events[0] == 3U && log.events[1] == 2U);

    high.event_status = STATUS_ERR_INVALID;
    log.event_count = 0U;
    TEST_ASSERT(overlay_stack_dispatch(stack, &event, frame, &consumed) == STATUS_ERR_INVALID);
    TEST_ASSERT(!consumed);
    TEST_ASSERT(log.event_count == 1U && log.events[0] == 3U);

    mid.render_status = STATUS_ERR_OOM;
    TEST_ASSERT(overlay_stack_render(stack, grid, frame) == STATUS_ERR_OOM);
    TEST_ASSERT(log.render_count == 2U);
    TEST_ASSERT(log.renders[0] == 1U && log.renders[1] == 2U);

    overlay_stack_destroy(stack);
    cell_grid_destroy(grid);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify inactive overlays are skipped and dismiss_top targets only highest active dismissible.
 */
static void test_active_filter_and_dismiss(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    CellGrid* grid = nullptr;
    OverlayStack* stack = nullptr;
    TEST_ASSERT(arena_create(4096U, &frame) == STATUS_OK);
    TEST_ASSERT(cell_grid_create(fault_allocator_iface(&fault), 4U, 8U, &grid) == STATUS_OK);
    TEST_ASSERT(overlay_stack_create(fault_allocator_iface(&fault), &stack) == STATUS_OK);

    OrderLog log = { 0 };
    StubOverlay low = { .log = &log, .tag = 1U, .active = true };
    StubOverlay mid = { .log = &log, .tag = 2U, .active = false };
    StubOverlay top_no_dismiss = { .log = &log, .tag = 3U, .active = true };
    TEST_ASSERT(overlay_stack_register(stack, (OverlayEntry){ &low, &LOW_VT, 1 }) == STATUS_OK);
    TEST_ASSERT(overlay_stack_register(stack, (OverlayEntry){ &mid, &MID_VT, 5 }) == STATUS_OK);
    TEST_ASSERT(
        overlay_stack_register(stack, (OverlayEntry){ &top_no_dismiss, &NO_DISMISS_VT, 9 })
        == STATUS_OK
    );

    InputEvent event = { .kind = INPUT_EVENT_KEY };
    bool consumed = false;
    TEST_ASSERT(overlay_stack_dispatch(stack, &event, frame, &consumed) == STATUS_OK);
    TEST_ASSERT(log.event_count == 1U && log.events[0] == 1U);

    TEST_ASSERT(overlay_stack_render(stack, grid, frame) == STATUS_OK);
    TEST_ASSERT(log.render_count == 2U);
    TEST_ASSERT(log.renders[0] == 1U && log.renders[1] == 3U);

    TEST_ASSERT(overlay_stack_dismiss_top(stack));
    TEST_ASSERT(log.dismiss_count == 1U && log.dismisses[0] == 1U);
    TEST_ASSERT(!low.active);
    TEST_ASSERT(!overlay_stack_dismiss_top(stack));
    TEST_ASSERT(!overlay_stack_dismiss_top(nullptr));

    overlay_stack_destroy(stack);
    cell_grid_destroy(grid);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify invalid registration rejections and count/info_at introspection.
 */
static void test_introspection_and_validation(void) {
    TEST_ASSERT(overlay_stack_count(nullptr) == 0U);
    OverlayInfo empty = overlay_stack_info_at(nullptr, 0U);
    TEST_ASSERT(empty.name == nullptr && empty.priority == 0 && !empty.active);

    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    OverlayStack* stack = nullptr;
    TEST_ASSERT(overlay_stack_create(fault_allocator_iface(&fault), &stack) == STATUS_OK);

    static const OverlayVtable NO_NAME = { .name = nullptr, .is_active = stub_active };
    static const OverlayVtable NO_ACTIVE = { .name = "bad", .is_active = nullptr };
    TEST_ASSERT(
        overlay_stack_register(stack, (OverlayEntry){ nullptr, nullptr, 0 }) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(
        overlay_stack_register(stack, (OverlayEntry){ nullptr, &NO_NAME, 0 }) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(
        overlay_stack_register(stack, (OverlayEntry){ nullptr, &NO_ACTIVE, 0 })
        == STATUS_ERR_INVALID
    );

    OrderLog log = { 0 };
    StubOverlay low = { .log = &log, .tag = 1U, .active = false };
    StubOverlay high = { .log = &log, .tag = 2U, .active = true };
    TEST_ASSERT(overlay_stack_register(stack, (OverlayEntry){ &high, &HIGH_VT, 40 }) == STATUS_OK);
    TEST_ASSERT(overlay_stack_register(stack, (OverlayEntry){ &low, &LOW_VT, 10 }) == STATUS_OK);

    TEST_ASSERT(overlay_stack_count(stack) == 2U);
    OverlayInfo first = overlay_stack_info_at(stack, 0U);
    OverlayInfo second = overlay_stack_info_at(stack, 1U);
    OverlayInfo past = overlay_stack_info_at(stack, 2U);
    TEST_ASSERT(strcmp(first.name, "low") == 0 && first.priority == 10 && !first.active);
    TEST_ASSERT(strcmp(second.name, "high") == 0 && second.priority == 40 && second.active);
    TEST_ASSERT(past.name == nullptr);

    overlay_stack_destroy(stack);
    overlay_stack_destroy(nullptr);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * run a create, multi-register, dispatch, dismiss, and destroy cycle under allocator.
 *
 * @param allocator allocator under test.
 * @return execution status STATUS_OK on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus run_oom_cycle(Allocator allocator) {
    ExecStatus status = STATUS_OK;
    OverlayStack* stack = nullptr;
    OrderLog log = { 0 };
    StubOverlay items[12];
    TRY_CLEANUP(overlay_stack_create(allocator, &stack));
    for (u32 idx = 0U; idx < 12U; idx += 1U) {
        items[idx] = (StubOverlay){ .log = &log, .tag = idx, .active = true };
        TRY_CLEANUP(overlay_stack_register(
            stack, (OverlayEntry){ &items[idx], &FULL_VT, static_cast(i32, 12U - idx) }
        ));
    }
    TEST_ASSERT(overlay_stack_count(stack) == 12U);
    TEST_ASSERT(overlay_stack_dismiss_top(stack));
    TEST_ASSERT(log.dismiss_count == 1U && log.dismisses[0] == 0U);

cleanup:
    overlay_stack_destroy(stack);
    return status;
}

/**
 * sweep FaultAllocator fail points across overlay stack create, register, and destroy.
 */
static void test_oom_sweep(void) {
    u64 fail_point = 0U;
    while (fail_point < OOM_MAX_STEPS) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        fault_allocator_arm(&fault, fail_point);
        ExecStatus status = run_oom_cycle(fault_allocator_iface(&fault));
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (fault.total_failures == 0U) {
            TEST_ASSERT(status == STATUS_OK);
            fprintf(stdout, "  oom sweep overlay: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * verify a live workspace registers the built-in overlays in expected priority order.
 */
static void test_workspace_integration(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    Workspace* ws = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    TEST_ASSERT(
        ws_create(
            fault_allocator_iface(&fault), scratch, (WsOpenSpec){ .rows = 24, .cols = 80 }, &ws
        )
        == STATUS_OK
    );

    const OverlayStack* stack = ws_overlays_const(ws);
    TEST_ASSERT(stack != nullptr && ws_overlays(ws) == stack);
    TEST_ASSERT(overlay_stack_count(stack) == 7U);
    static const char* const NAMES[7] = {
        "signature", "completion", "hover", "githunk", "which_key", "prompt", "picker",
    };
    static constexpr i32 PRIOS[7] = {
        OVERLAY_PRIO_SIGNATURE, OVERLAY_PRIO_COMPLETION, OVERLAY_PRIO_HOVER,  OVERLAY_PRIO_GITHUNK,
        OVERLAY_PRIO_WHICH_KEY, OVERLAY_PRIO_PROMPT,     OVERLAY_PRIO_PICKER,
    };
    for (u32 idx = 0U; idx < 7U; idx += 1U) {
        OverlayInfo info = overlay_stack_info_at(stack, idx);
        TEST_ASSERT(info.name != nullptr && strcmp(info.name, NAMES[idx]) == 0);
        TEST_ASSERT(info.priority == PRIOS[idx] && !info.active);
    }

    ws_destroy(ws);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * run all overlay stack unit tests.
 *
 * @return zero on success.
 */
int main(void) {
    const TestCase cases[] = {
        { "priority_order", test_priority_order },
        { "consumption_and_errors", test_consumption_and_errors },
        { "active_filter_and_dismiss", test_active_filter_and_dismiss },
        { "introspection_and_validation", test_introspection_and_validation },
        { "oom_sweep", test_oom_sweep },
        { "workspace_integration", test_workspace_integration },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
