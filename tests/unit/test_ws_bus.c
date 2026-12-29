/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "core/allocator.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex.h"
#include "fault_allocator.h"
#include "test_harness.h"
#include "workspace.h"
#include "workspace_internal.h"
#include "ws_bus.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static constexpr u64 OOM_MAX_STEPS = 4096U;
static constexpr u32 REC_CAP = 32U;

typedef struct {
    u32 tags[REC_CAP];
    WsEventKind kinds[REC_CAP];
    u32 buffers[REC_CAP];
    u32 views[REC_CAP];
    u64 path_lens[REC_CAP];
    u32 count;
} Recorder;

typedef struct {
    Recorder* rec;
    u32 tag;
} TaggedRec;

/**
 * record the observer tag and received event fields into the test recorder.
 *
 * @param context tagged recorder pointer.
 * @param event emitted lifecycle event payload.
 */
static void record_cb(void* context, const WsEvent* event) {
    TaggedRec* item = static_cast(TaggedRec*, context);
    Recorder* rec = item->rec;
    TEST_ASSERT(rec->count < REC_CAP);
    u32 slot = rec->count;
    rec->tags[slot] = item->tag;
    rec->kinds[slot] = event->kind;
    rec->buffers[slot] = event->buffer.raw;
    rec->views[slot] = event->view.raw;
    rec->path_lens[slot] = event->path.len;
    rec->count += 1U;
}

/**
 * verify subscribe order, event payload delivery, duplicate-free ids, and unsubscribe.
 */
static void test_basic_dispatch(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    WsBus* bus = nullptr;
    TEST_ASSERT(ws_bus_create(fault_allocator_iface(&fault), &bus) == STATUS_OK);
    TEST_ASSERT(ws_bus_count(bus) == 0U);

    Recorder rec = { 0 };
    TaggedRec first = { .rec = &rec, .tag = 1U };
    TaggedRec second = { .rec = &rec, .tag = 2U };
    TaggedRec third = { .rec = &rec, .tag = 3U };
    u32 id1 = 0U;
    u32 id2 = 0U;
    u32 id3 = 0U;
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &first, record_cb, "first" }, &id1) == STATUS_OK
    );
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &second, record_cb, "second" }, &id2) == STATUS_OK
    );
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &third, record_cb, "third" }, &id3) == STATUS_OK
    );
    TEST_ASSERT(id1 != 0U && id2 != 0U);
    TEST_ASSERT(id3 != 0U && id1 != id2);
    TEST_ASSERT(id2 != id3 && id1 != id3);

    WsEvent evt = {
        .kind = WS_EVT_BUF_SAVED,
        .buffer = { .raw = 7U },
        .view = { .raw = 3U },
        .path = SLICE_LIT("notes.md"),
    };
    ws_bus_emit(bus, &evt);
    TEST_ASSERT(rec.count == 3U);
    TEST_ASSERT(rec.tags[0] == 1U && rec.tags[1] == 2U);
    TEST_ASSERT(rec.tags[2] == 3U);
    TEST_ASSERT(rec.kinds[0] == WS_EVT_BUF_SAVED);
    TEST_ASSERT(rec.buffers[1] == 7U && rec.views[1] == 3U);
    TEST_ASSERT(rec.path_lens[2] == 8U);

    ws_bus_unsubscribe(bus, id2);
    ws_bus_unsubscribe(bus, 0U);
    ws_bus_unsubscribe(bus, 9999U);
    TEST_ASSERT(ws_bus_count(bus) == 2U);

    rec.count = 0U;
    ws_bus_emit(bus, &evt);
    TEST_ASSERT(rec.count == 2U);
    TEST_ASSERT(rec.tags[0] == 1U && rec.tags[1] == 3U);

    ws_bus_destroy(bus);
    ws_bus_destroy(nullptr);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

typedef struct {
    WsBus* bus;
    u32 self_id;
    u32 sibling_id;
    u32 hits;
} UnsubCtx;

/**
 * unsubscribe both itself and a sibling observer while dispatch is active.
 *
 * @param context unsubscribe test state.
 * @param event emitted lifecycle event payload.
 */
static void unsub_cb(void* context, const WsEvent* event) {
    static_cast(void, event);
    UnsubCtx* state = static_cast(UnsubCtx*, context);
    state->hits += 1U;
    ws_bus_unsubscribe(state->bus, state->self_id);
    ws_bus_unsubscribe(state->bus, state->sibling_id);
}

/**
 * verify reentrant self and sibling unsubscribe during emit skips the removed sibling safely.
 */
static void test_reentrant_unsubscribe(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    WsBus* bus = nullptr;
    TEST_ASSERT(ws_bus_create(fault_allocator_iface(&fault), &bus) == STATUS_OK);

    Recorder rec = { 0 };
    TaggedRec sibling = { .rec = &rec, .tag = 20U };
    TaggedRec tail = { .rec = &rec, .tag = 30U };
    UnsubCtx remover = { .bus = bus };
    u32 tail_id = 0U;
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &remover, unsub_cb, "remover" }, &remover.self_id)
        == STATUS_OK
    );
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &sibling, record_cb, "sibling" }, &remover.sibling_id)
        == STATUS_OK
    );
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &tail, record_cb, "tail" }, &tail_id) == STATUS_OK
    );

    WsEvent evt = { .kind = WS_EVT_FOCUS_CHANGED };
    ws_bus_emit(bus, &evt);
    TEST_ASSERT(remover.hits == 1U);
    TEST_ASSERT(rec.count == 1U);
    TEST_ASSERT(rec.tags[0] == 30U);
    TEST_ASSERT(ws_bus_count(bus) == 1U);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 0U), "tail") == 0);

    rec.count = 0U;
    ws_bus_emit(bus, &evt);
    TEST_ASSERT(remover.hits == 1U);
    TEST_ASSERT(rec.count == 1U);
    TEST_ASSERT(rec.tags[0] == 30U);

    ws_bus_destroy(bus);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

static constexpr u32 GROW_ADDS = 16U;

typedef struct {
    WsBus* bus;
    TaggedRec extras[GROW_ADDS];
    u32 extra_ids[GROW_ADDS];
    u32 self_id;
    bool added;
} GrowCtx;

/**
 * subscribe enough new observers during emit to force backing array reallocation.
 *
 * @param context growth test state.
 * @param event emitted lifecycle event payload.
 */
static void grow_cb(void* context, const WsEvent* event) {
    static_cast(void, event);
    GrowCtx* state = static_cast(GrowCtx*, context);
    if (state->added) {
        return;
    }
    state->added = true;
    for (u32 idx = 0; idx < GROW_ADDS; idx += 1U) {
        ExecStatus status = ws_bus_subscribe(
            state->bus, (WsObserver){ &state->extras[idx], record_cb, "extra" },
            &state->extra_ids[idx]
        );
        TEST_ASSERT(status == STATUS_OK);
    }
}

/**
 * verify reentrant subscribe during emit reallocates safely and skips the in-flight event.
 */
static void test_reentrant_subscribe(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    WsBus* bus = nullptr;
    TEST_ASSERT(ws_bus_create(fault_allocator_iface(&fault), &bus) == STATUS_OK);

    Recorder rec = { 0 };
    GrowCtx grower = { .bus = bus };
    TaggedRec after = { .rec = &rec, .tag = 99U };
    u32 after_id = 0U;
    for (u32 idx = 0; idx < GROW_ADDS; idx += 1U) {
        grower.extras[idx] = (TaggedRec){ .rec = &rec, .tag = 100U + idx };
    }
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &grower, grow_cb, "grower" }, &grower.self_id)
        == STATUS_OK
    );
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &after, record_cb, "after" }, &after_id) == STATUS_OK
    );

    WsEvent evt = { .kind = WS_EVT_OPTIONS_CHANGED };
    ws_bus_emit(bus, &evt);
    TEST_ASSERT(grower.added);
    TEST_ASSERT(rec.count == 1U);
    TEST_ASSERT(rec.tags[0] == 99U);
    TEST_ASSERT(ws_bus_count(bus) == 2U + GROW_ADDS);

    rec.count = 0U;
    ws_bus_emit(bus, &evt);
    TEST_ASSERT(rec.count == 1U + GROW_ADDS);
    TEST_ASSERT(rec.tags[0] == 99U);
    TEST_ASSERT(rec.tags[1] == 100U);

    ws_bus_destroy(bus);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

typedef struct {
    WsBus* bus;
    u32 self_id;
    u32 depth_hits;
    bool nested_done;
} NestCtx;

/**
 * emit a nested event and unsubscribe self while nested dispatch is active.
 *
 * @param context nested emit test state.
 * @param event emitted lifecycle event payload.
 */
static void nest_cb(void* context, const WsEvent* event) {
    NestCtx* state = static_cast(NestCtx*, context);
    state->depth_hits += 1U;
    if (!state->nested_done && event->kind == WS_EVT_BUF_OPENED) {
        state->nested_done = true;
        WsEvent inner = { .kind = WS_EVT_THEME_CHANGED };
        ws_bus_emit(state->bus, &inner);
        ws_bus_unsubscribe(state->bus, state->self_id);
    }
}

/**
 * verify nested emit preserves outer dispatch integrity and defers compaction to depth zero.
 */
static void test_nested_emit(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    WsBus* bus = nullptr;
    TEST_ASSERT(ws_bus_create(fault_allocator_iface(&fault), &bus) == STATUS_OK);

    Recorder rec = { 0 };
    TaggedRec tail = { .rec = &rec, .tag = 7U };
    NestCtx nester = { .bus = bus };
    u32 tail_id = 0U;
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &nester, nest_cb, "nester" }, &nester.self_id)
        == STATUS_OK
    );
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &tail, record_cb, "tail" }, &tail_id) == STATUS_OK
    );

    WsEvent outer = { .kind = WS_EVT_BUF_OPENED };
    ws_bus_emit(bus, &outer);
    TEST_ASSERT(nester.depth_hits == 2U);
    TEST_ASSERT(rec.count == 2U);
    TEST_ASSERT(rec.kinds[0] == WS_EVT_THEME_CHANGED);
    TEST_ASSERT(rec.kinds[1] == WS_EVT_BUF_OPENED);
    TEST_ASSERT(ws_bus_count(bus) == 1U);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 0U), "tail") == 0);

    ws_bus_destroy(bus);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify ws_bus_count and ws_bus_name_at handle null, unnamed, removal, and bounds safely.
 */
static void test_introspection(void) {
    TEST_ASSERT(ws_bus_count(nullptr) == 0U);
    TEST_ASSERT(ws_bus_name_at(nullptr, 0U) == nullptr);

    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    WsBus* bus = nullptr;
    TEST_ASSERT(ws_bus_create(fault_allocator_iface(&fault), &bus) == STATUS_OK);

    Recorder rec = { 0 };
    TaggedRec item = { .rec = &rec, .tag = 1U };
    u32 id_alpha = 0U;
    u32 id_unnamed = 0U;
    u32 id_beta = 0U;
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &item, record_cb, "alpha" }, &id_alpha) == STATUS_OK
    );
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &item, record_cb, nullptr }, &id_unnamed) == STATUS_OK
    );
    TEST_ASSERT(
        ws_bus_subscribe(bus, (WsObserver){ &item, record_cb, "beta" }, &id_beta) == STATUS_OK
    );

    TEST_ASSERT(ws_bus_count(bus) == 3U);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 0U), "alpha") == 0);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 1U), "") == 0);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 2U), "beta") == 0);
    TEST_ASSERT(ws_bus_name_at(bus, 3U) == nullptr);

    ws_bus_unsubscribe(bus, id_unnamed);
    TEST_ASSERT(ws_bus_count(bus) == 2U);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 0U), "alpha") == 0);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 1U), "beta") == 0);
    TEST_ASSERT(ws_bus_name_at(bus, 2U) == nullptr);

    ws_bus_destroy(bus);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * run a full create, subscribe, emit, unsubscribe, and destroy cycle under allocator.
 *
 * @param allocator allocator under test.
 * @return execution status STATUS_OK on success, or an allocation error.
 */
static ExecStatus run_oom_cycle(Allocator allocator) {
    ExecStatus status = STATUS_OK;
    WsBus* bus = nullptr;
    Recorder rec = { 0 };
    TaggedRec items[12];
    u32 ids[12] = { 0 };

    TRY_CLEANUP(ws_bus_create(allocator, &bus));
    for (u32 idx = 0; idx < 12U; idx += 1U) {
        items[idx] = (TaggedRec){ .rec = &rec, .tag = idx };
        TRY_CLEANUP(
            ws_bus_subscribe(bus, (WsObserver){ &items[idx], record_cb, "sub" }, &ids[idx])
        );
    }
    WsEvent evt = { .kind = WS_EVT_BUF_RELOADED };
    ws_bus_emit(bus, &evt);
    TEST_ASSERT(rec.count == 12U);
    ws_bus_unsubscribe(bus, ids[0]);
    ws_bus_unsubscribe(bus, ids[5]);
    TEST_ASSERT(ws_bus_count(bus) == 10U);

cleanup:
    ws_bus_destroy(bus);
    return status;
}

/**
 * sweep FaultAllocator fail points across WsBus create, subscribe, emit, and destroy.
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
            fprintf(stdout, "  oom sweep ws_bus: %" PRIu64 " fail-points\n", fail_point);
            return;
        }
        TEST_ASSERT(status == STATUS_ERR_OOM);
        fail_point += 1U;
    }
    TEST_ASSERT(false);
}

/**
 * verify a live workspace registers the expected built-in observers and emits lifecycle events.
 */
static void test_workspace_integration(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    Workspace* ws = nullptr;
    TEST_ASSERT(
        ws_create(
            fault_allocator_iface(&fault), scratch, (WsOpenSpec){ .rows = 24, .cols = 80 }, &ws
        )
        == STATUS_OK
    );

    const WsBus* bus = ws_bus_const(ws);
    TEST_ASSERT(bus != nullptr);
    TEST_ASSERT(ws_bus_count(bus) == 5U);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 0U), "gitsigns") == 0);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 1U), "tree") == 0);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 2U), "words") == 0);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 3U), "complete") == 0);
    TEST_ASSERT(strcmp(ws_bus_name_at(bus, 4U), "githunk") == 0);

    Recorder rec = { 0 };
    TaggedRec probe = { .rec = &rec, .tag = 1U };
    u32 probe_id = 0U;
    TEST_ASSERT(
        ws_bus_subscribe(ws_bus(ws), (WsObserver){ &probe, record_cb, "probe" }, &probe_id)
        == STATUS_OK
    );
    ws->tree.stale = false;
    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT("set tree_hidden true")) == STATUS_OK);
    TEST_ASSERT(rec.count == 1U && rec.kinds[0] == WS_EVT_OPTIONS_CHANGED);
    TEST_ASSERT(ws->tree.stale);
    TEST_ASSERT(ex_exec_line(ws, scratch, SLICE_LIT("theme default")) == STATUS_OK);
    TEST_ASSERT(rec.count == 2U && rec.kinds[1] == WS_EVT_THEME_CHANGED);
    BufferId extra = BUFFER_NULL;
    TEST_ASSERT(ws_new_scratch(ws, &extra) == STATUS_OK);
    TEST_ASSERT(rec.count == 3U && rec.kinds[2] == WS_EVT_BUF_OPENED);
    TEST_ASSERT(rec.buffers[2] == extra.raw);
    ViewId view = ws_next_view(ws, VIEW_NULL);
    ws_focus_view(ws, view);
    TEST_ASSERT(rec.count == 4U && rec.kinds[3] == WS_EVT_FOCUS_CHANGED);
    TEST_ASSERT(ws_close_buffer(ws, extra, true) == STATUS_OK);
    TEST_ASSERT(rec.count == 5U && rec.kinds[4] == WS_EVT_BUF_CLOSED);
    TEST_ASSERT(rec.buffers[4] == extra.raw);
    ws_bus_unsubscribe(ws_bus(ws), probe_id);

    ws_destroy(ws);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * run all workspace event bus unit tests.
 *
 * @return zero on success.
 */
int main(void) {
    const TestCase cases[] = {
        { "basic_dispatch", test_basic_dispatch },
        { "reentrant_unsubscribe", test_reentrant_unsubscribe },
        { "reentrant_subscribe", test_reentrant_subscribe },
        { "nested_emit", test_nested_emit },
        { "introspection", test_introspection },
        { "oom_sweep", test_oom_sweep },
        { "workspace_integration", test_workspace_integration },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
