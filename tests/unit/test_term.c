/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2027-01-01
 */
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/scheduler.h"
#include "core/slice.h"
#include "core/types.h"
#include "fault_allocator.h"
#include "term/grid.h"
#include "term/input.h"
#include "term/osc52.h"
#include "test_harness.h"

/** check whether haystack contains needle as a contiguous byte slice. */
static bool slice_contains(ByteSlice haystack, ByteSlice needle) {
    if (needle.len == 0) {
        return true;
    }
    if (needle.len > haystack.len) {
        return false;
    }
    u64 limit = haystack.len - needle.len;
    for (u64 i = 0; i <= limit; i += 1ULL) {
        if (slice_eq(slice_sub(haystack, i, i + needle.len), needle)) {
            return true;
        }
    }
    return false;
}

/** test base64 encoding, decoding, and osc 52 sequence generation. */
static void test_osc52_and_base64(void) {
    ByteBuffer* enc = nullptr;
    ByteBuffer* dec = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &enc) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &dec) == STATUS_OK);

    const char* inputs[] = { "", "f", "fo", "foo", "foob", "fooba", "foobar" };
    const char* expected[] = { "", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy" };
    for (u32 i = 0; i < 7U; i += 1U) {
        ByteSlice in_s = slice_from_cstr(inputs[i]);
        TEST_ASSERT(base64_encode(in_s, enc) == STATUS_OK);
        TEST_ASSERT(slice_eq(byte_buffer_slice(enc), slice_from_cstr(expected[i])));
        TEST_ASSERT(base64_decode(byte_buffer_slice(enc), dec) == STATUS_OK);
        TEST_ASSERT(slice_eq(byte_buffer_slice(dec), in_s));
    }

    u8 all_bytes[256] = { 0 };
    for (u32 i = 0; i < 256U; i += 1U) {
        all_bytes[i] = static_cast(u8, i);
    }
    ByteSlice bin = slice_from_parts(all_bytes, 256ULL);
    TEST_ASSERT(base64_encode(bin, enc) == STATUS_OK);
    TEST_ASSERT(base64_decode(byte_buffer_slice(enc), dec) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(dec), bin));

    TEST_ASSERT(base64_decode(slice_from_cstr(" ZG 9\t2\r\n "), dec) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(dec), slice_from_cstr("dov")));

    TEST_ASSERT(base64_decode(slice_from_cstr("a"), dec) == STATUS_ERR_INVALID);
    TEST_ASSERT(base64_decode(slice_from_cstr("===="), dec) == STATUS_ERR_INVALID);
    TEST_ASSERT(base64_decode(slice_from_cstr("ab=c"), dec) == STATUS_ERR_INVALID);
    TEST_ASSERT(base64_decode(slice_from_cstr("ab=="), dec) == STATUS_OK);
    TEST_ASSERT(base64_decode(slice_from_cstr("ab!d"), dec) == STATUS_ERR_INVALID);

    TEST_ASSERT(osc52_build_copy(slice_from_cstr("hello"), enc) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(enc), slice_from_cstr("\x1b]52;c;aGVsbG8=\x07")));
    TEST_ASSERT(osc52_build_query(enc) == STATUS_OK);
    TEST_ASSERT(slice_eq(byte_buffer_slice(enc), slice_from_cstr("\x1b]52;c;?\x07")));

    byte_buffer_destroy(dec);
    byte_buffer_destroy(enc);
}

/** verify kitty keyboard protocol sequence decoding. */
static void check_input_kitty(InputParser* parser) {
    InputEvent ev = { 0 };
    bool has_ev = false;

    TEST_ASSERT(
        input_parser_push(
            parser, slice_from_cstr(
                        "\x1b[27u\x1b[9u\x1b[105;5u\x1b[13u\x1b[127u"
                        "\x1b[97;1:3u\x1b[120;12u\x1b[57348u\x1b[57364u"
                    )
        )
        == STATUS_OK
    );

    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_KEY && ev.as.key.code == KEY_ESC && ev.as.key.mods == 0);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_KEY && ev.as.key.code == KEY_TAB && ev.as.key.mods == 0);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(
        ev.kind == INPUT_EVENT_KEY && ev.as.key.code == KEY_CODEPOINT && ev.as.key.codepoint == 'i'
    );
    TEST_ASSERT(ev.as.key.mods == KEY_MOD_CTRL);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_KEY && ev.as.key.code == KEY_ENTER);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_KEY && ev.as.key.code == KEY_BACKSPACE);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(
        ev.kind == INPUT_EVENT_KEY && ev.as.key.code == KEY_CODEPOINT && ev.as.key.codepoint == 'x'
    );
    TEST_ASSERT(ev.as.key.mods == (KEY_MOD_SHIFT | KEY_MOD_ALT | KEY_MOD_SUPER));
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_KEY && ev.as.key.code == KEY_INSERT);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_KEY && ev.as.key.code == KEY_F1);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && !has_ev);
}

/** verify legacy escape sequence and utf-8 input decoding. */
static void check_input_legacy(InputParser* parser) {
    InputEvent ev = { 0 };
    bool has_ev = false;

    const u8 legacy_bytes[] = {
        0x1BU, 'O',   'A', 0x1BU, 'O',   'R',   0x1BU, '[',   '1',   ';',   '5',   'C', 0x1BU,
        '[',   '3',   ';', '2',   '~',   0x1BU, '[',   '5',   '~',   0x1BU, '[',   '1', '5',
        '~',   0x1BU, '[', 'Z',   0x1BU, 'x',   0x00U, 0x03U, 0xE4U, 0xB8U, 0xADU,
    };
    TEST_ASSERT(
        input_parser_push(parser, slice_from_parts(legacy_bytes, sizeof(legacy_bytes))) == STATUS_OK
    );

    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.as.key.code == KEY_UP && ev.as.key.mods == 0);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.as.key.code == KEY_F3 && ev.as.key.mods == 0);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.as.key.code == KEY_RIGHT && ev.as.key.mods == KEY_MOD_CTRL);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.as.key.code == KEY_DELETE && ev.as.key.mods == KEY_MOD_SHIFT);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.as.key.code == KEY_PAGE_UP && ev.as.key.mods == 0);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.as.key.code == KEY_F5 && ev.as.key.mods == 0);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.as.key.code == KEY_TAB && ev.as.key.mods == KEY_MOD_SHIFT);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(
        ev.as.key.code == KEY_CODEPOINT && ev.as.key.codepoint == 'x'
        && ev.as.key.mods == KEY_MOD_ALT
    );
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(
        ev.as.key.code == KEY_CODEPOINT && ev.as.key.codepoint == ' '
        && ev.as.key.mods == KEY_MOD_CTRL
    );
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(
        ev.as.key.code == KEY_CODEPOINT && ev.as.key.codepoint == 'c'
        && ev.as.key.mods == KEY_MOD_CTRL
    );
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(
        ev.as.key.code == KEY_CODEPOINT && ev.as.key.codepoint == 0x4E2DU && ev.as.key.mods == 0
    );
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && !has_ev);
}

/** verify pending escape flush and bracketed paste input parsing. */
static void check_input_paste(InputParser* parser) {
    InputEvent ev = { 0 };
    bool has_ev = false;

    const u8 lone_esc[1] = { 0x1BU };
    TEST_ASSERT(input_parser_push(parser, slice_from_parts(lone_esc, 1)) == STATUS_OK);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && !has_ev);
    TEST_ASSERT(input_parser_pending_esc(parser));
    TEST_ASSERT(input_parser_flush_esc(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_KEY && ev.as.key.code == KEY_ESC);
    TEST_ASSERT(!input_parser_pending_esc(parser));

    TEST_ASSERT(input_parser_push(parser, slice_from_cstr("\x1b[200~hello\x1b[20")) == STATUS_OK);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_PASTE_START);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_PASTE_CHUNK);
    TEST_ASSERT(slice_eq(ev.as.data.bytes, slice_from_cstr("hello")));
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && !has_ev);

    TEST_ASSERT(input_parser_push(parser, slice_from_cstr("1~a")) == STATUS_OK);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_PASTE_END);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_KEY && ev.as.key.codepoint == 'a');
}

/** verify terminal capability, mode, cursor, and osc 52 reply parsing. */
static void check_input_replies(InputParser* parser) {
    InputEvent ev = { 0 };
    bool has_ev = false;

    TEST_ASSERT(
        input_parser_push(
            parser,
            slice_from_cstr("\x1b[?1u\x1b[?62;1;2c\x1b[?2027;1$y\x1b[1;3R\x1b]52;c;aGk=\x07")
        )
        == STATUS_OK
    );
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_KITTY_CAPS && ev.as.kitty.flags == 1U);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_DA1);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(
        ev.kind == INPUT_EVENT_DEC_MODE_REPORT && ev.as.dec_mode.mode_number == 2027U
        && ev.as.dec_mode.mode_value == 1U
    );
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(
        ev.kind == INPUT_EVENT_CURSOR_POS && ev.as.cursor.row == 1U && ev.as.cursor.column == 3U
    );
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_OSC52_CLIPBOARD);
    TEST_ASSERT(slice_eq(ev.as.data.bytes, slice_from_cstr("hi")));

    TEST_ASSERT(input_parser_push(parser, slice_from_cstr("\x1b]52;c;eW8=\x1b")) == STATUS_OK);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && !has_ev);
    TEST_ASSERT(input_parser_push(parser, slice_from_cstr("\\")) == STATUS_OK);
    TEST_ASSERT(input_parser_next(parser, &ev, &has_ev) == STATUS_OK && has_ev);
    TEST_ASSERT(ev.kind == INPUT_EVENT_OSC52_CLIPBOARD);
    TEST_ASSERT(slice_eq(ev.as.data.bytes, slice_from_cstr("yo")));
}

/** test input parser across kitty, legacy, paste, and terminal reply sequences. */
static void test_input_parser(void) {
    InputParser* parser = nullptr;
    TEST_ASSERT(input_parser_create(test_allocator(), &parser) == STATUS_OK);
    check_input_kitty(parser);
    check_input_legacy(parser);
    check_input_paste(parser);
    check_input_replies(parser);
    input_parser_destroy(parser);
}

/** populate one test frame with styled ascii, wide cjk, and zwj emoji clusters. */
static void put_sample_frame(ScreenComposer* comp, ByteSlice family, const char* second) {
    CellStyle plain = { .foreground = color_default(), .background = color_default(), .attrs = 0U };
    CellStyle red = { .foreground = color_rgb(255, 0, 0),
                      .background = color_default(),
                      .attrs = 0U };
    CellStyle bold = {
        .foreground = color_default(),
        .background = color_default(),
        .attrs = CELL_ATTR_BOLD,
    };
    composer_begin_frame(comp);
    CellGrid* back = composer_back(comp);
    TEST_ASSERT(
        cell_grid_put(
            back,
            (CellPutSpec){
                .row = 0,
                .column = 0,
                .cluster = slice_from_cstr("a"),
                .width = 1,
                .style = red,
            }
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        cell_grid_put(
            back,
            (CellPutSpec){
                .row = 0,
                .column = 1,
                .cluster = slice_from_cstr(second),
                .width = 1,
                .style = plain,
            }
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        cell_grid_put(
            back,
            (CellPutSpec){
                .row = 0,
                .column = 2,
                .cluster = slice_from_cstr("\xE4\xB8\xAD"),
                .width = 2,
                .style = bold,
            }
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        cell_grid_put(
            back,
            (CellPutSpec){ .row = 1, .column = 0, .cluster = family, .width = 2, .style = plain }
        )
        == STATUS_OK
    );
}

/** verify screen composer full draw, noop diff, and single-cell update output. */
static void check_composer_frames(void) {
    ScreenComposer* comp = nullptr;
    TEST_ASSERT(composer_create(test_allocator(), 2U, 6U, &comp) == STATUS_OK);
    ByteSlice family = slice_from_cstr(
        "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D"
        "\xF0\x9F\x91\xA7\xE2\x80\x8D\xF0\x9F\x91\xA6"
    );
    TEST_ASSERT(family.len == 25ULL);
    ByteBuffer* ansi = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &ansi) == STATUS_OK);

    CursorSpec block = { .row = 0, .column = 1, .shape = CURSOR_BLOCK_STEADY, .visible = true };
    put_sample_frame(comp, family, "b");
    TEST_ASSERT(composer_flush(comp, block, ansi) == STATUS_OK);
    ByteSlice f1 = byte_buffer_slice(ansi);
    TEST_ASSERT(slice_starts_with(f1, slice_from_cstr("\x1b[?2026h")));
    TEST_ASSERT(slice_ends_with(f1, slice_from_cstr("\x1b[?2026l")));
    TEST_ASSERT(slice_contains(f1, slice_from_cstr("\x1b[38;2;255;0;0ma\x1b[39mb")));
    TEST_ASSERT(slice_contains(f1, slice_from_cstr("\xE4\xB8\xAD")));
    TEST_ASSERT(slice_contains(f1, family));

    put_sample_frame(comp, family, "b");
    TEST_ASSERT(composer_flush(comp, block, ansi) == STATUS_OK);
    ByteSlice f2 = byte_buffer_slice(ansi);
    TEST_ASSERT(!slice_contains(f2, family));
    TEST_ASSERT(!slice_contains(f2, slice_from_cstr("\xE4\xB8\xAD")));

    CursorSpec bar = { .row = 0, .column = 1, .shape = CURSOR_BAR_STEADY, .visible = true };
    put_sample_frame(comp, family, "Z");
    TEST_ASSERT(composer_flush(comp, bar, ansi) == STATUS_OK);
    ByteSlice f3 = byte_buffer_slice(ansi);
    TEST_ASSERT(slice_contains(f3, slice_from_cstr("\x1b[1;2H")));
    TEST_ASSERT(slice_contains(f3, slice_from_cstr("Z")));
    TEST_ASSERT(!slice_contains(f3, family));
    TEST_ASSERT(!slice_contains(f3, slice_from_cstr("\xE4\xB8\xAD")));

    byte_buffer_destroy(ansi);
    composer_destroy(comp);
}

/** verify cell grid wide-glyph overwrite and right-edge clipping rules. */
static void check_cell_grid_overwrite(void) {
    CellStyle plain = { .foreground = color_default(), .background = color_default(), .attrs = 0U };
    CellGrid* grid = nullptr;
    TEST_ASSERT(cell_grid_create(test_allocator(), 1U, 6U, &grid) == STATUS_OK);
    CellPutSpec wide = {
        .row = 0,
        .column = 1,
        .cluster = slice_from_cstr("\xE4\xB8\xAD"),
        .width = 2,
        .style = plain,
    };
    TEST_ASSERT(cell_grid_put(grid, wide) == STATUS_OK);
    TEST_ASSERT(cell_grid_at(grid, 0, 1)->width == 2U);
    TEST_ASSERT(cell_grid_at(grid, 0, 2)->width == 0U);
    CellPutSpec right = {
        .row = 0, .column = 2, .cluster = slice_from_cstr("x"), .width = 1, .style = plain
    };
    TEST_ASSERT(cell_grid_put(grid, right) == STATUS_OK);
    TEST_ASSERT(cell_grid_at(grid, 0, 1)->width == 1U);
    TEST_ASSERT(
        slice_eq(cell_grid_cell_bytes(grid, cell_grid_at(grid, 0, 1)), slice_from_cstr(" "))
    );
    TEST_ASSERT(cell_grid_at(grid, 0, 2)->width == 1U);
    TEST_ASSERT(
        slice_eq(cell_grid_cell_bytes(grid, cell_grid_at(grid, 0, 2)), slice_from_cstr("x"))
    );

    TEST_ASSERT(cell_grid_put(grid, wide) == STATUS_OK);
    CellPutSpec left = {
        .row = 0, .column = 1, .cluster = slice_from_cstr("y"), .width = 1, .style = plain
    };
    TEST_ASSERT(cell_grid_put(grid, left) == STATUS_OK);
    TEST_ASSERT(cell_grid_at(grid, 0, 1)->width == 1U);
    TEST_ASSERT(
        slice_eq(cell_grid_cell_bytes(grid, cell_grid_at(grid, 0, 1)), slice_from_cstr("y"))
    );
    TEST_ASSERT(cell_grid_at(grid, 0, 2)->width == 1U);
    TEST_ASSERT(
        slice_eq(cell_grid_cell_bytes(grid, cell_grid_at(grid, 0, 2)), slice_from_cstr(" "))
    );

    CellPutSpec edge = {
        .row = 0,
        .column = 5,
        .cluster = slice_from_cstr("\xE4\xB8\xAD"),
        .width = 2,
        .style = plain,
    };
    TEST_ASSERT(cell_grid_put(grid, edge) == STATUS_OK);
    TEST_ASSERT(cell_grid_at(grid, 0, 5)->width == 1U);
    TEST_ASSERT(
        slice_eq(cell_grid_cell_bytes(grid, cell_grid_at(grid, 0, 5)), slice_from_cstr(" "))
    );
    cell_grid_destroy(grid);
}

/** test screen composer diffing and cell grid wide-character handling. */
static void test_composer_grid(void) {
    check_composer_frames();
    check_cell_grid_overwrite();
}

/** checks a screen resize that runs out of memory leaves the screen usable at its old size. */
static void test_resize_oom(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    ScreenComposer* composer = nullptr;
    TEST_ASSERT(composer_create(fault_allocator_iface(&fault), 2U, 4U, &composer) == STATUS_OK);
    ByteBuffer* ansi = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &ansi) == STATUS_OK);

    ExecStatus status = STATUS_ERR_OOM;
    for (u64 point = 0U; status != STATUS_OK; point += 1U) {
        TEST_ASSERT(point < 4U);
        fault_allocator_arm(&fault, point);
        status = composer_resize(composer, 20U, 40U);
        fault_allocator_disarm(&fault);
        u16 rows = 2U;
        if (status == STATUS_OK) {
            rows = 20U;
        }
        for (u32 frame = 0U; frame < 2U; frame += 1U) {
            TEST_ASSERT(composer_rows(composer) == rows);
            TEST_ASSERT(cell_grid_rows(composer_back(composer)) == rows);
            composer_begin_frame(composer);
            TEST_ASSERT(composer_flush(composer, (CursorSpec){ 0 }, ansi) == STATUS_OK);
        }
    }
    byte_buffer_destroy(ansi);
    composer_destroy(composer);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

typedef struct {
    u64 remaining;
    u64 step_size;
    u64* output;
    u32 destroyed;
} CounterTask;

/**
 * advance a counter test task by one step and report whether it finished.
 *
 * @param context pointer to CounterTask state
 * @return done status when remaining hits zero, otherwise pending status
 */
static TaskStepStatus counter_task_step(void* context) {
    CounterTask* task = static_cast(CounterTask*, context);
    u64 chunk = min_u64(task->remaining, task->step_size);
    task->remaining -= chunk;
    if (task->output != nullptr) {
        *task->output += chunk;
    }
    if (task->remaining == 0) {
        return TASK_STEP_DONE;
    }
    return TASK_STEP_PENDING;
}

/**
 * record that the scheduler invoked teardown on a counter test task.
 *
 * @param context pointer to CounterTask state
 */
static void counter_task_destroy(void* context) {
    CounterTask* task = static_cast(CounterTask*, context);
    task->destroyed += 1U;
}

static const TaskVtable COUNTER_VTABLE = {
    .step = counter_task_step,
    .destroy = counter_task_destroy,
};

/** test cooperative task scheduler ticking and cancellation. */
static void test_task_scheduler(void) {
    TaskScheduler* sched = nullptr;
    TEST_ASSERT(scheduler_create(test_allocator(), &sched) == STATUS_OK);
    TEST_ASSERT(sched != nullptr);
    TEST_ASSERT(!scheduler_has_active(sched));

    u64 accum_a = 0;
    u64 accum_b = 0;
    CounterTask task_a = { .remaining = 100ULL, .step_size = 10ULL, .output = &accum_a };
    CounterTask task_b = { .remaining = 50ULL, .step_size = 10ULL, .output = &accum_b };
    TEST_ASSERT(scheduler_submit(sched, &COUNTER_VTABLE, &task_a, nullptr) == STATUS_OK);
    TEST_ASSERT(scheduler_submit(sched, &COUNTER_VTABLE, &task_b, nullptr) == STATUS_OK);
    TEST_ASSERT(scheduler_has_active(sched));

    u64 ticks = 0;
    while (scheduler_has_active(sched)) {
        u64 steps = scheduler_run_tick(sched, 0ULL);
        TEST_ASSERT(steps == 1ULL);
        ticks += 1ULL;
    }
    TEST_ASSERT(ticks == 15ULL);
    TEST_ASSERT(accum_a == 100ULL);
    TEST_ASSERT(accum_b == 50ULL);
    TEST_ASSERT(task_a.destroyed == 1U);
    TEST_ASSERT(task_b.destroyed == 1U);

    u64 accum_c = 0;
    CounterTask task_c = { .remaining = 500ULL, .step_size = 10ULL, .output = &accum_c };
    TEST_ASSERT(scheduler_submit(sched, &COUNTER_VTABLE, &task_c, nullptr) == STATUS_OK);
    TEST_ASSERT(scheduler_run_tick(sched, 0ULL) == 1ULL);
    TEST_ASSERT(accum_c == 10ULL);
    TEST_ASSERT(scheduler_has_active(sched));
    scheduler_cancel_all(sched);
    TEST_ASSERT(task_c.destroyed == 1U);
    TEST_ASSERT(!scheduler_has_active(sched));
    TEST_ASSERT(scheduler_run_tick(sched, DEFAULT_STEP_BUDGET_NS) == 0ULL);

    scheduler_destroy(sched);
}

/** run all terminal, composer, grid, and scheduler unit tests. */
int main(void) {
    const TestCase cases[] = {
        { "osc52_and_base64", test_osc52_and_base64 },
        { "input_parser_kitty_legacy", test_input_parser },
        { "composer_and_cell_grid", test_composer_grid },
        { "resize_oom", test_resize_oom },
        { "task_scheduler", test_task_scheduler },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
