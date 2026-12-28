/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-28
 */
#include "regex/regex.h"

#include "buffer/text_source.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "regex_internal.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>

static constexpr u32 STACK_EXPLORE = UINT32_MAX;
static constexpr u32 DEADLINE_CHECK_MASK = 63;

typedef struct {
    TextSource source;
    u64 total;
    ByteSlice chunk;
    u64 base;
    bool loaded;
} Reader;

typedef struct {
    u32 codepoint;
    u8 byte_count;
    bool raw;
    u8 first_byte;
    u8 last_byte;
} DecodedToken;

typedef struct {
    bool has_prev;
    bool has_next;
    u8 prev_byte;
    u8 next_byte;
} BoundaryCtx;

typedef struct {
    u32 pc;
    u32 slot;
    u64 value;
} StackEntry;

typedef enum : u8 {
    SKIP_FOUND = 0,
    SKIP_NONE,
    SKIP_BUDGET,
} SkipResult;

struct RegexSearch {
    Allocator allocator;
    const Regex* regex;
    ByteBuffer* pending;
    ByteBuffer* live;
    ByteBuffer* marks;
    ByteBuffer* stack;
    u64 best[REGEX_SLOT_COUNT];
    u64 scratch[REGEX_SLOT_COUNT];
    u64 position;
    u64 bound;
    u64 must_end;
    u64 found_start;
    u64 found_end;
    u32 thread_limit;
    u32 slot_count;
    u32 stride;
    u32 pending_count;
    u32 generation;
    RegexDir direction;
    RegexPhase phase;
    bool matched;
    bool started;
    bool anchored;
    bool finished;
    RegexMatch result;
};

/**
 * initialize a cached chunk reader over a text source.
 *
 * @param reader non-null reader to initialize
 * @param source valid text source
 */
static void reader_init(Reader* reader, TextSource source) {
    reader->source = source;
    reader->total = text_source_total_bytes(source);
    reader->chunk = slice_empty();
    reader->base = 0;
    reader->loaded = false;
}

/**
 * read up to count bytes starting at offset across chunk boundaries.
 *
 * @param reader non-null initialized reader
 * @param offset starting byte offset
 * @param count maximum number of bytes to copy
 * @param output destination buffer holding at least count bytes
 * @return number of bytes copied
 */
[[nodiscard]] static u32 read_window(const Reader* reader, u64 offset, u32 count, u8* output) {
    if (offset >= reader->total) {
        return 0;
    }
    u32 copied = 0;
    u64 cursor = offset;
    while (copied < count && cursor < reader->total) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk = text_source_chunk_at(reader->source, byte_offset(cursor), &chunk_start);
        if (chunk.len == 0) {
            break;
        }
        assert(chunk_start.raw <= cursor);
        ByteSlice available = slice_drop(chunk, cursor - chunk_start.raw);
        u32 take = u32_from_u64(min_u64(available.len, static_cast(u64, count - copied)));
        core_memcpy(output + copied, available.ptr, take);
        copied += take;
        cursor += take;
    }
    return copied;
}

/**
 * ensure the reader caches a contiguous chunk containing offset.
 *
 * @param reader non-null initialized reader
 * @param offset byte offset strictly below reader total
 */
static void load_forward(Reader* reader, u64 offset) {
    assert(offset < reader->total);
    if (reader->loaded) {
        bool in_chunk = offset >= reader->base && offset - reader->base < reader->chunk.len;
        if (in_chunk) {
            return;
        }
    }
    ByteOffset chunk_start = byte_offset(0);
    reader->chunk = text_source_chunk_at(reader->source, byte_offset(offset), &chunk_start);
    assert(reader->chunk.len > 0);
    assert(chunk_start.raw <= offset && offset - chunk_start.raw < reader->chunk.len);
    reader->base = chunk_start.raw;
    reader->loaded = true;
}

/**
 * ensure the reader caches a contiguous chunk ending at or covering just before offset.
 *
 * @param reader non-null initialized reader
 * @param offset byte offset strictly above zero and at most reader total
 */
static void load_backward(Reader* reader, u64 offset) {
    assert(offset > 0 && offset <= reader->total);
    if (reader->loaded) {
        bool in_chunk = offset > reader->base && offset - reader->base <= reader->chunk.len;
        if (in_chunk) {
            return;
        }
    }
    ByteOffset chunk_start = byte_offset(0);
    reader->chunk = text_source_chunk_before(reader->source, byte_offset(offset), &chunk_start);
    assert(reader->chunk.len > 0);
    assert(chunk_start.raw < offset && offset - chunk_start.raw == reader->chunk.len);
    reader->base = chunk_start.raw;
    reader->loaded = true;
}

/**
 * convert a decoded UTF-8 token and its backing slice into a search token record.
 *
 * @param decoded non-null UTF-8 token record
 * @param source backing byte slice containing the token bytes
 * @param start_offset byte index of the token inside source
 * @return populated search token
 */
[[nodiscard]] static DecodedToken make_token(
    const TextToken* decoded,
    ByteSlice source,
    u64 start_offset
) {
    u32 codepoint = decoded->codepoint;
    if (decoded->is_raw_byte) {
        codepoint = static_cast(u32, decoded->raw_byte);
    }
    return (DecodedToken){
        .codepoint = codepoint,
        .byte_count = decoded->byte_len,
        .raw = decoded->is_raw_byte,
        .first_byte = source.ptr[start_offset],
        .last_byte = source.ptr[start_offset + decoded->byte_len - 1U],
    };
}

/**
 * decode the UTF-8 codepoint or raw byte starting at offset.
 *
 * @param reader non-null initialized reader
 * @param offset byte offset strictly below reader total
 * @return decoded forward token
 */
[[nodiscard]] static DecodedToken decode_forward(Reader* reader, u64 offset) {
    load_forward(reader, offset);
    u64 local_offset = offset - reader->base;
    u64 available = reader->chunk.len - local_offset;
    ByteSlice source = reader->chunk;
    u8 window[4] = { 0 };
    if (available < 4 && offset + available < reader->total) {
        u32 read_count = read_window(reader, offset, 4, window);
        source = slice_from_parts(window, read_count);
        local_offset = 0;
    }
    TextToken decoded = { 0 };
    [[maybe_unused]] bool ok = utf8_decode_next(source, local_offset, &decoded);
    assert(ok);
    return make_token(&decoded, source, local_offset);
}

/**
 * decode the UTF-8 codepoint or raw byte immediately preceding offset.
 *
 * @param reader non-null initialized reader
 * @param offset byte offset strictly above zero and at most reader total
 * @return decoded backward token
 */
[[nodiscard]] static DecodedToken decode_backward(Reader* reader, u64 offset) {
    load_backward(reader, offset);
    u64 local_offset = offset - reader->base;
    ByteSlice source = reader->chunk;
    u8 window[4] = { 0 };
    if (local_offset < 4 && reader->base > 0) {
        u64 start = 0;
        if (offset > 4) {
            start = offset - 4;
        }
        u32 read_count = read_window(reader, start, u32_from_u64(offset - start), window);
        source = slice_from_parts(window, read_count);
        local_offset = read_count;
    }
    TextToken decoded = { 0 };
    [[maybe_unused]] bool ok = utf8_decode_prev(source, local_offset, &decoded);
    assert(ok);
    return make_token(&decoded, source, local_offset - decoded.byte_len);
}

/**
 * return the byte length of the UTF-8 token or raw invalid byte at offset.
 *
 * @param source valid text source
 * @param offset byte offset within source
 * @return token length in bytes, or zero when offset is at or past end
 */
[[nodiscard]] u8 rx_token_len_at(TextSource source, u64 offset) {
    Reader reader = { 0 };
    reader_init(&reader, source);
    if (offset >= reader.total) {
        return 0;
    }
    return decode_forward(&reader, offset).byte_count;
}

/**
 * read the single bytes immediately before and after offset for assertions.
 *
 * @param reader non-null initialized reader
 * @param offset byte offset to inspect
 * @return surrounding byte context
 */
[[nodiscard]] static BoundaryCtx fetch_context(const Reader* reader, u64 offset) {
    BoundaryCtx context = { .has_prev = false, .has_next = false, .prev_byte = 0, .next_byte = 0 };
    u8 byte = 0;
    if (offset > 0 && read_window(reader, offset - 1, 1, &byte) == 1) {
        context.has_prev = true;
        context.prev_byte = byte;
    }
    if (offset < reader->total && read_window(reader, offset, 1, &byte) == 1) {
        context.has_next = true;
        context.next_byte = byte;
    }
    return context;
}

/**
 * evaluate a zero-width boundary assertion against surrounding bytes.
 *
 * @param kind assertion kind from RxAssertKind
 * @param context non-null surrounding byte context
 * @return true when the assertion holds at the current position
 */
[[nodiscard]] static bool assertion_holds(u8 kind, const BoundaryCtx* context) {
    bool prev_word = context->has_prev && rx_is_word_byte(context->prev_byte);
    bool next_word = context->has_next && rx_is_word_byte(context->next_byte);
    switch (static_cast(RxAssertKind, kind)) {
    case RXA_BOL:
        return !context->has_prev || context->prev_byte == '\n';
    case RXA_EOL:
        return !context->has_next || context->next_byte == '\n';
    case RXA_WORD:
        return prev_word != next_word;
    case RXA_NOT_WORD:
        return prev_word == next_word;
    }
    return false;
}

/**
 * test whether a consuming bytecode instruction matches a decoded token.
 *
 * @param regex non-null compiled regex handle
 * @param inst non-null bytecode instruction
 * @param token non-null decoded input token
 * @return true when the instruction consumes and matches token
 */
[[nodiscard]] static bool token_matches(
    const Regex* regex,
    const RxInst* inst,
    const DecodedToken* token
) {
    switch (static_cast(RxOp, inst->opcode)) {
    case RXOP_CHAR:
        return !token->raw && token->codepoint == inst->first;
    case RXOP_RAW:
        return token->raw && token->codepoint == inst->first;
    case RXOP_ANY:
        return token->raw || token->codepoint != '\n';
    case RXOP_CLASS:
        return !token->raw && rx_class_has(regex, inst->first, token->codepoint);
    case RXOP_SPLIT:
    case RXOP_JMP:
    case RXOP_SAVE:
    case RXOP_ASSERT:
    case RXOP_MATCH:
        return false;
    }
    return false;
}

/**
 * return a mutable 64-bit word view of a thread state buffer.
 *
 * @param buffer non-null byte buffer storing thread rows
 * @return mutable word pointer
 */
[[nodiscard]] static u64* buffer_words(ByteBuffer* buffer) {
    return reinterpret_cast(u64*, static_cast(void*, byte_buffer_mutable_data(buffer)));
}

/**
 * return a read-only 64-bit word view of a thread state buffer.
 *
 * @param buffer non-null byte buffer storing thread rows
 * @return read-only word pointer
 */
[[nodiscard]] static const u64* buffer_words_const(const ByteBuffer* buffer) {
    return reinterpret_cast(const u64*, static_cast(const void*, byte_buffer_data(buffer)));
}

/**
 * select the forward or reverse bytecode program matching the search direction.
 *
 * @param search non-null search cursor
 * @return read-only pointer to the active bytecode program
 */
[[nodiscard]] static const RxInst* program_for(const RegexSearch* search) {
    if (search->direction == REGEX_DIR_BACKWARD) {
        return rx_program_insts(search->regex->reverse);
    }
    return rx_program_insts(search->regex->forward);
}

/**
 * advance the visited-state generation counter, zeroing marks on wraparound.
 *
 * @param search non-null search cursor
 */
static void next_generation(RegexSearch* search) {
    search->generation += 1;
    if (search->generation == 0) {
        core_memset(byte_buffer_mutable_data(search->marks), 0, byte_buffer_length(search->marks));
        search->generation = 1;
    }
}

/**
 * append a pending thread with copied capture slots onto the next queue.
 *
 * @param search non-null search cursor
 * @param pc bytecode program counter for the thread
 * @param captures capture slot array of length search->slot_count
 */
static void push_pending(RegexSearch* search, u32 pc, const u64* captures) {
    u64* slot =
        buffer_words(search->pending) + static_cast(u64, search->pending_count) * search->stride;
    slot[0] = pc;
    core_memcpy(slot + 1, captures, static_cast(u64, search->slot_count) * sizeof(u64));
    search->pending_count += 1;
}

typedef struct {
    RegexSearch* search;
    const RxInst* program;
    const BoundaryCtx* context;
    u32* marks;
    StackEntry* stack;
    u64* live;
    u64* current;
    u64 offset;
    u32 live_count;
} ClosureCtx;

/**
 * record a consuming or matching instruction as a live thread with current capture slots.
 *
 * @param closure non-null closure expansion context
 * @param pc bytecode instruction index to append
 */
static void record_live_thread(ClosureCtx* closure, u32 pc) {
    u64* target = closure->live + static_cast(u64, closure->live_count) * closure->search->stride;
    target[0] = pc;
    core_memcpy(
        target + 1, closure->current, static_cast(u64, closure->search->slot_count) * sizeof(u64)
    );
    closure->live_count += 1;
}

/**
 * follow epsilon transitions starting from initial_pc using the explicit closure stack.
 *
 * @param closure non-null closure expansion context
 * @param initial_pc starting bytecode instruction index
 */
static void expand_closure_thread(ClosureCtx* closure, u32 initial_pc) {
    u32 stack_top = 0;
    closure->stack[stack_top] = (StackEntry){ .pc = initial_pc, .slot = STACK_EXPLORE };
    stack_top += 1;
    while (stack_top > 0) {
        stack_top -= 1;
        StackEntry entry = closure->stack[stack_top];
        if (entry.slot != STACK_EXPLORE) {
            closure->current[entry.slot] = entry.value;
            continue;
        }
        u32 pc = entry.pc;
        bool running = true;
        while (running && closure->marks[pc] != closure->search->generation) {
            closure->marks[pc] = closure->search->generation;
            const RxInst* inst = &closure->program[pc];
            switch (static_cast(RxOp, inst->opcode)) {
            case RXOP_JMP:
                pc = inst->first;
                break;
            case RXOP_SPLIT:
                closure->stack[stack_top] =
                    (StackEntry){ .pc = inst->second, .slot = STACK_EXPLORE };
                stack_top += 1;
                pc = inst->first;
                break;
            case RXOP_SAVE:
                closure->stack[stack_top] = (StackEntry){
                    .slot = inst->first,
                    .value = closure->current[inst->first],
                };
                stack_top += 1;
                closure->current[inst->first] = closure->offset;
                pc += 1;
                break;
            case RXOP_ASSERT:
                running = assertion_holds(u8_from_u32(inst->first), closure->context);
                if (running) {
                    pc += 1U;
                }
                break;
            case RXOP_CHAR:
            case RXOP_RAW:
            case RXOP_ANY:
            case RXOP_CLASS:
            case RXOP_MATCH:
                record_live_thread(closure, pc);
                running = false;
                break;
            }
        }
    }
}

/**
 * expand epsilon transitions for all pending threads into the live thread list.
 *
 * @param search non-null search cursor
 * @param program active bytecode instruction array
 * @param context non-null surrounding byte context at offset
 * @param offset current byte offset in the text source
 * @return number of live threads produced
 */
[[nodiscard]] static u32 run_closure(
    RegexSearch* search,
    const RxInst* program,
    const BoundaryCtx* context,
    u64 offset
) {
    next_generation(search);
    ClosureCtx ctx = {
        .search = search,
        .program = program,
        .context = context,
        .marks =
            reinterpret_cast(u32*, static_cast(void*, byte_buffer_mutable_data(search->marks))),
        .stack = reinterpret_cast(
            StackEntry*, static_cast(void*, byte_buffer_mutable_data(search->stack))
        ),
        .live = buffer_words(search->live),
        .current = search->scratch,
        .offset = offset,
        .live_count = 0,
    };
    const u64* pending = buffer_words_const(search->pending);
    for (u32 thread_index = 0; thread_index < search->pending_count; thread_index += 1) {
        const u64* thread = pending + static_cast(u64, thread_index) * search->stride;
        core_memcpy(ctx.current, thread + 1, static_cast(u64, search->slot_count) * sizeof(u64));
        expand_closure_thread(&ctx, u32_from_u64(thread[0]));
    }
    return ctx.live_count;
}

typedef struct {
    const RxInst* program;
    u32 live_count;
    u64 offset;
    const DecodedToken* token;
    bool consumable;
} AdvanceSpec;

/**
 * advance live threads across one input token, recording the highest-priority match.
 *
 * @param search non-null search cursor
 * @param spec non-null step parameters holding program, thread count, offset, and token
 */
static void advance_threads(RegexSearch* search, const AdvanceSpec* spec) {
    const u64* live = buffer_words_const(search->live);
    search->pending_count = 0;
    for (u32 index = 0; index < spec->live_count; index += 1) {
        const u64* thread = live + static_cast(u64, index) * search->stride;
        u32 pc = u32_from_u64(thread[0]);
        const RxInst* inst = &spec->program[pc];
        if (inst->opcode == RXOP_MATCH) {
            if (search->must_end == REGEX_NO_POS || search->must_end == spec->offset) {
                search->matched = true;
                core_memcpy(
                    search->best, thread + 1, static_cast(u64, search->slot_count) * sizeof(u64)
                );
                return;
            }
            continue;
        }
        if (spec->consumable && token_matches(search->regex, inst, spec->token)) {
            push_pending(search, pc + 1, thread + 1);
        }
    }
}

/**
 * report whether the byte or monotonic deadline budget has been exhausted.
 *
 * @param budget execution budget for the current step
 * @param spent bytes scanned during the current step
 * @param iterations position steps executed during the current step
 * @return true when stepping should yield
 */
[[nodiscard]] static bool budget_hit(RegexBudget budget, u64 spent, u32 iterations) {
    if (spent >= budget.max_bytes) {
        return true;
    }
    return budget.deadline_ns != 0 && (iterations & DEADLINE_CHECK_MASK) == 0
           && fs_monotonic_ns() >= budget.deadline_ns;
}

/**
 * verify that the cached chunk matches the available prefix bytes at offset.
 *
 * @param reader non-null reader with chunk cached around offset
 * @param regex non-null compiled regex handle
 * @param offset candidate match start byte offset
 * @return true when all prefix bytes within the current chunk match
 */
[[nodiscard]] static bool prefix_fits(const Reader* reader, const Regex* regex, u64 offset) {
    u64 local_offset = offset - reader->base;
    u64 count = min_u64(reader->chunk.len - local_offset, static_cast(u64, regex->prefix_length));
    for (u64 index = 0; index < count; index += 1) {
        if (reader->chunk.ptr[local_offset + index] != regex->prefix[index]) {
            return false;
        }
    }
    return true;
}

/**
 * scan forward to the next candidate occurrence of the pattern literal prefix.
 *
 * @param search non-null search cursor
 * @param reader non-null initialized reader
 * @param budget execution budget for the current step
 * @param spent non-null counter accumulating scanned bytes
 * @return outcome indicating candidate found, exhausted range, or budget hit
 */
[[nodiscard]] static SkipResult skip_to_prefix(
    RegexSearch* search,
    Reader* reader,
    RegexBudget budget,
    u64* spent
) {
    while (search->position < search->bound) {
        load_forward(reader, search->position);
        u64 local_offset = search->position - reader->base;
        u64 end_offset = min_u64(reader->chunk.len, search->bound - reader->base);
        ByteSlice haystack = slice_sub(reader->chunk, local_offset, end_offset);
        u64 found_index = 0;
        if (slice_find_byte(haystack, search->regex->prefix[0], &found_index)) {
            u64 candidate = search->position + found_index;
            *spent += found_index;
            search->position = candidate;
            if (prefix_fits(reader, search->regex, candidate)) {
                return SKIP_FOUND;
            }
            search->position = candidate + 1;
            *spent += 1;
        } else {
            *spent += haystack.len;
            search->position += haystack.len;
        }
        if (budget_hit(budget, *spent, 0)) {
            return SKIP_BUDGET;
        }
    }
    return SKIP_NONE;
}

/**
 * copy raw capture slot offsets into the public RegexMatch result struct.
 *
 * @param search non-null search cursor with a recorded match
 */
static void fill_result(RegexSearch* search) {
    search->result = (RegexMatch){ 0 };
    for (u32 group_index = 0; group_index < search->regex->group_count; group_index += 1) {
        u64 start = search->best[2U * group_index];
        u64 end = search->best[2U * group_index + 1U];
        bool is_set = start != REGEX_NO_POS && end != REGEX_NO_POS;
        u64 span_start = 0;
        u64 span_end = 0;
        if (is_set) {
            span_start = start;
            span_end = end;
        }
        search->result.group[group_index] = (RegexSpan){
            .start = span_start,
            .end = span_end,
            .set = is_set,
        };
    }
}

/**
 * reset per-run matching flags and clear all best capture slots.
 *
 * @param search non-null search cursor
 */
static void clear_run(RegexSearch* search) {
    search->pending_count = 0;
    search->matched = false;
    search->started = false;
    search->anchored = false;
    search->must_end = REGEX_NO_POS;
    for (u32 index = 0; index < REGEX_SLOT_COUNT; index += 1) {
        search->best[index] = REGEX_NO_POS;
    }
}

/**
 * transition a completed backward match into its forward capture recovery pass.
 *
 * @param search non-null search cursor with a backward match in best[0..1]
 */
static void begin_recapture(RegexSearch* search) {
    search->found_end = search->best[0];
    search->found_start = search->best[1];
    clear_run(search);
    search->phase = REGEX_PHASE_RECAPTURE;
    search->direction = REGEX_DIR_FORWARD;
    search->position = search->found_start;
    search->bound = search->found_end;
    search->must_end = search->found_end;
    search->anchored = true;
}

/**
 * mark a search cursor as finished and return its terminal step outcome.
 *
 * @param search non-null search cursor
 * @param found true when a match was found
 * @return step outcome of REGEX_STEP_FOUND or REGEX_STEP_NOT_FOUND
 */
[[nodiscard]] static RegexStep finish_search(RegexSearch* search, bool found) {
    search->finished = true;
    search->phase = REGEX_PHASE_DONE;
    search->matched = found;
    if (found) {
        return REGEX_STEP_FOUND;
    }
    return REGEX_STEP_NOT_FOUND;
}

typedef struct {
    Reader reader;
    BoundaryCtx context;
    u64 spent;
    u32 iterations;
} SearchRun;

typedef enum : u8 {
    POS_CONTINUE = 0,
    POS_DONE,
    POS_BUDGET,
} PosOutcome;

/**
 * decode the next token in the search direction and update boundary lookahead bytes.
 *
 * @param search non-null search cursor
 * @param run non-null per-call execution state
 * @param offset current byte offset in the text source
 * @param out_token non-null output receiving the decoded token
 * @return true when the decoded token lies within the search boundary
 */
static bool load_step_token(
    const RegexSearch* search,
    SearchRun* run,
    u64 offset,
    DecodedToken* out_token
) {
    bool forward = search->direction == REGEX_DIR_FORWARD;
    bool have_token = offset > 0;
    if (forward) {
        have_token = offset < run->reader.total;
    }
    if (!have_token) {
        if (forward) {
            run->context.has_next = false;
        } else {
            run->context.has_prev = false;
        }
        return false;
    }
    if (forward) {
        *out_token = decode_forward(&run->reader, offset);
    } else {
        *out_token = decode_backward(&run->reader, offset);
    }
    if (forward) {
        run->context.has_next = true;
        run->context.next_byte = out_token->first_byte;
        return offset + out_token->byte_count <= search->bound;
    }
    run->context.has_prev = true;
    run->context.prev_byte = out_token->last_byte;
    return offset - out_token->byte_count >= search->bound;
}

/**
 * seed a fresh unanchored or initial anchored start thread at pc 0.
 *
 * @param search non-null search cursor
 */
static void seed_start_thread(RegexSearch* search) {
    if (search->matched) {
        return;
    }
    if (search->anchored && search->started) {
        return;
    }
    u64* start =
        buffer_words(search->pending) + static_cast(u64, search->pending_count) * search->stride;
    start[0] = 0;
    for (u32 index = 0; index < search->slot_count; index += 1) {
        start[1 + index] = REGEX_NO_POS;
    }
    search->pending_count += 1;
}

/**
 * execute one token step of the Pike VM at search->position.
 *
 * @param search non-null search cursor
 * @param run non-null per-call execution state
 * @param budget execution budget for the current step
 * @return outcome indicating continue, phase complete, or budget exhausted
 */
[[nodiscard]] static PosOutcome step_position(
    RegexSearch* search,
    SearchRun* run,
    RegexBudget budget
) {
    bool forward = search->direction == REGEX_DIR_FORWARD;
    bool can_skip = forward && !search->anchored;
    bool need_skip = !search->matched && search->pending_count == 0;
    if (can_skip && need_skip) {
        if (search->regex->prefix_length > 0) {
            SkipResult skip = skip_to_prefix(search, &run->reader, budget, &run->spent);
            if (skip == SKIP_NONE) {
                return POS_DONE;
            }
            run->context = fetch_context(&run->reader, search->position);
            if (skip == SKIP_BUDGET) {
                return POS_BUDGET;
            }
        }
    }
    u64 offset = search->position;
    DecodedToken token = { 0 };
    bool consumable = load_step_token(search, run, offset, &token);
    const RxInst* program = program_for(search);
    seed_start_thread(search);
    search->started = true;
    AdvanceSpec advance = {
        .program = program,
        .live_count = run_closure(search, program, &run->context, offset),
        .offset = offset,
        .token = &token,
        .consumable = consumable,
    };
    advance_threads(search, &advance);
    if (!consumable) {
        return POS_DONE;
    }
    run->spent += token.byte_count;
    if (forward) {
        search->position = offset + token.byte_count;
        run->context.has_prev = true;
        run->context.prev_byte = token.last_byte;
    } else {
        search->position = offset - token.byte_count;
        run->context.has_next = true;
        run->context.next_byte = token.first_byte;
    }
    bool at_end = search->matched || search->anchored;
    if (search->pending_count == 0 && at_end) {
        return POS_DONE;
    }
    run->iterations += 1;
    if (budget_hit(budget, run->spent, run->iterations)) {
        return POS_BUDGET;
    }
    return POS_CONTINUE;
}

/**
 * resolve the end of a search phase, triggering recapture for backward matches.
 *
 * @param search non-null search cursor
 * @return terminal step outcome, or REGEX_STEP_MORE when recapture must run
 */
[[nodiscard]] static RegexStep conclude_phase(RegexSearch* search) {
    if (search->phase == REGEX_PHASE_RECAPTURE) {
        assert(search->matched);
        fill_result(search);
        return finish_search(search, search->matched);
    }
    if (!search->matched) {
        return finish_search(search, false);
    }
    if (search->direction == REGEX_DIR_FORWARD) {
        fill_result(search);
        return finish_search(search, true);
    }
    return REGEX_STEP_MORE;
}

/**
 * report whether the remaining search range is inverted and cannot match.
 *
 * @param search non-null search cursor
 * @return true when no positions remain inside [bound, position] or [position, bound]
 */
[[nodiscard]] static bool search_range_empty(const RegexSearch* search) {
    if (search->direction == REGEX_DIR_FORWARD) {
        return search->position > search->bound;
    }
    return search->position < search->bound;
}

/**
 * advance a resumable search cursor within the provided text source and budget.
 *
 * @param search non-null search handle
 * @param source valid text source supplying bytes for this step
 * @param budget byte and monotonic deadline limits for this slice
 * @return step outcome indicating more work needed, match found, or no match
 */
[[nodiscard]] RegexStep regex_search_step(
    RegexSearch* search,
    TextSource source,
    RegexBudget budget
) {
    assert(search != nullptr);
    if (search->finished) {
        if (search->matched) {
            return REGEX_STEP_FOUND;
        }
        return REGEX_STEP_NOT_FOUND;
    }
    SearchRun run = { .spent = 0, .iterations = 0 };
    reader_init(&run.reader, source);
    u64 total = run.reader.total;
    search->position = min_u64(search->position, total);
    search->bound = min_u64(search->bound, total);
    if (search_range_empty(search)) {
        return finish_search(search, false);
    }
    run.context = fetch_context(&run.reader, search->position);
    for (;;) {
        PosOutcome outcome = step_position(search, &run, budget);
        if (outcome == POS_BUDGET) {
            return REGEX_STEP_MORE;
        }
        if (outcome == POS_CONTINUE) {
            continue;
        }
        RegexStep result = conclude_phase(search);
        if (result != REGEX_STEP_MORE) {
            return result;
        }
        begin_recapture(search);
        run.context = fetch_context(&run.reader, search->position);
    }
}

/**
 * return the match spans captured by the most recent successful search step.
 *
 * @param search non-null finished search handle with a match
 * @return captured group spans
 */
[[nodiscard]] RegexMatch regex_search_match(const RegexSearch* search) {
    assert(search != nullptr);
    assert(search->finished && search->matched);
    return search->result;
}

/**
 * return the current scan byte offset of a resumable search cursor.
 *
 * @param search search handle, or null
 * @return current byte offset, or zero when search is null
 */
[[nodiscard]] u64 regex_search_pos(const RegexSearch* search) {
    if (search == nullptr) {
        return 0;
    }
    return search->position;
}

/**
 * allocate working thread queues, generation marks, and closure stack buffers.
 *
 * @param search non-null search cursor with sizing fields populated
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus alloc_arrays(RegexSearch* search) {
    u64 thread_cap = static_cast(u64, search->thread_limit) + 1U;
    u64 thread_bytes =
        thread_cap * static_cast(u64, search->stride) * static_cast(u64, sizeof(u64));
    ExecStatus status = byte_buffer_resize(search->pending, thread_bytes);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_resize(search->live, thread_bytes);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_resize(
        search->marks, static_cast(u64, search->thread_limit) * static_cast(u64, sizeof(u32))
    );
    if (status != STATUS_OK) {
        return status;
    }
    core_memset(byte_buffer_mutable_data(search->marks), 0, byte_buffer_length(search->marks));
    return byte_buffer_resize(
        search->stack,
        (static_cast(u64, search->thread_limit) * 2U + 2U) * static_cast(u64, sizeof(StackEntry))
    );
}

/**
 * reset a resumable search cursor for a fresh unanchored scan range.
 *
 * @param search non-null search handle to reset
 * @param direction forward or backward scan direction
 * @param range starting and inclusive boundary byte offsets
 */
void regex_search_reset(RegexSearch* search, RegexDir direction, RegexRangeSpec range) {
    assert(search != nullptr);
    clear_run(search);
    search->direction = direction;
    search->phase = REGEX_PHASE_MAIN;
    search->position = range.from_offset;
    search->bound = range.bound_offset;
    search->finished = false;
}

/**
 * allocate a resumable search cursor over a compiled regular expression.
 *
 * @param allocator valid allocator owning the search handle and working buffers
 * @param regex non-null compiled regular expression that must outlive the search
 * @param spec search direction, offset bounds, and anchoring mode
 * @param out_search non-null output receiving the created search handle, set to null on error
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus regex_search_create(
    Allocator allocator,
    const Regex* regex,
    RegexSearchSpec spec,
    RegexSearch** out_search
) {
    if (out_search == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_search = nullptr;
    if (!allocator_is_valid(allocator) || regex == nullptr) {
        return STATUS_ERR_INVALID;
    }
    void* memory = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(RegexSearch)), static_cast(u64, alignof(RegexSearch)),
        &memory
    );
    if (status != STATUS_OK) {
        return status;
    }
    RegexSearch* search = static_cast(RegexSearch*, memory);
    search->allocator = allocator;
    search->regex = regex;
    search->thread_limit = max_u32(regex->forward_count, regex->reverse_count);
    search->slot_count = 2U * regex->group_count;
    search->stride = 1U + search->slot_count;
    status = byte_buffer_create(allocator, 0, &search->pending);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &search->live);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &search->marks);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &search->stack);
    }
    if (status == STATUS_OK) {
        status = alloc_arrays(search);
    }
    if (status != STATUS_OK) {
        regex_search_destroy(search);
        return status;
    }
    RegexRangeSpec range = { .from_offset = spec.from_offset, .bound_offset = spec.bound_offset };
    regex_search_reset(search, spec.direction, range);
    search->anchored = spec.anchored;
    *out_search = search;
    return STATUS_OK;
}

/**
 * release a resumable search cursor and its working storage.
 *
 * @param search handle to destroy, or null for a no-op
 */
void regex_search_destroy(RegexSearch* search) {
    if (search == nullptr) {
        return;
    }
    Allocator allocator = search->allocator;
    byte_buffer_destroy(search->pending);
    byte_buffer_destroy(search->live);
    byte_buffer_destroy(search->marks);
    byte_buffer_destroy(search->stack);
    allocator_free(allocator, search, static_cast(u64, sizeof(RegexSearch)));
}
