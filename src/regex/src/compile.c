/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-27
 */
#include "regex_internal.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/types.h"
#include "text/utf8.h"

#include <assert.h>

typedef enum : u8 {
    TK_EMIT = 0,
    TK_ALT_MID,
    TK_PATCH_X,
    TK_SAVE,
    TK_COPIES,
    TK_OPT,
    TK_STAR_END,
    TK_PLUS,
    TK_PLUS_END,
} TaskKind;

typedef struct {
    u32 node;
    u32 first;
    u32 second;
    u8 kind;
    u8 greedy;
} Task;

typedef struct {
    const RxAst* ast;
    ByteBuffer* instructions;
    ByteBuffer* tasks;
    u32 count;
    u64 work;
    bool reverse;
} Emitter;

/**
 * return a mutable pointer to an emitted bytecode instruction by index.
 *
 * @param emitter non-null bytecode emitter
 * @param inst_index valid instruction index
 * @return mutable pointer to the instruction entry
 */
[[nodiscard]] static RxInst* inst_at(Emitter* emitter, u32 inst_index) {
    return reinterpret_cast(
               RxInst*, static_cast(void*, byte_buffer_mutable_data(emitter->instructions))
           )
           + inst_index;
}

/**
 * append one bytecode instruction to the emitter output program.
 *
 * @param emitter non-null bytecode emitter
 * @param opcode instruction opcode
 * @param first first instruction operand
 * @param second second instruction operand
 * @param out_index optional output receiving the emitted instruction index
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus emit_inst(
    Emitter* emitter,
    RxOp opcode,
    u32 first,
    u32 second,
    u32* out_index
) {
    if (emitter->count >= REGEX_MAX_INSTS) {
        return STATUS_ERR_OVERFLOW;
    }
    RxInst inst = { .first = first, .second = second, .opcode = opcode };
    ExecStatus status =
        rx_buffer_append(emitter->instructions, &inst, static_cast(u64, sizeof(RxInst)));
    if (status != STATUS_OK) {
        return status;
    }
    if (out_index != nullptr) {
        *out_index = emitter->count;
    }
    emitter->count += 1;
    return STATUS_OK;
}

typedef struct {
    TaskKind kind;
    u32 node;
    u32 first;
    u32 second;
    bool greedy;
} CompileTask;

/**
 * push one iterative compilation task onto the emitter work stack.
 *
 * @param emitter non-null bytecode emitter
 * @param spec task descriptor containing kind, operands, and greediness
 * @return execution status from rx_buffer_append
 */
[[nodiscard]] static ExecStatus push_task(Emitter* emitter, CompileTask spec) {
    u8 greedy_flag = 0U;
    if (spec.greedy) {
        greedy_flag = 1U;
    }
    Task task = {
        .node = spec.node,
        .first = spec.first,
        .second = spec.second,
        .kind = spec.kind,
        .greedy = greedy_flag,
    };
    return rx_buffer_append(emitter->tasks, &task, static_cast(u64, sizeof(Task)));
}

/**
 * emit bytecode for a leaf syntax tree node.
 *
 * @param emitter non-null bytecode emitter
 * @param node non-null leaf AST node
 * @return execution status from emit_inst
 */
[[nodiscard]] static ExecStatus emit_leaf(Emitter* emitter, const RxNode* node) {
    switch (static_cast(RxNodeKind, node->kind)) {
    case RXN_CHAR:
        return emit_inst(emitter, RXOP_CHAR, node->first, 0, nullptr);
    case RXN_RAW:
        return emit_inst(emitter, RXOP_RAW, node->first, 0, nullptr);
    case RXN_ANY:
        return emit_inst(emitter, RXOP_ANY, 0, 0, nullptr);
    case RXN_CLASS:
        return emit_inst(emitter, RXOP_CLASS, node->first, 0, nullptr);
    case RXN_ASSERT:
        return emit_inst(emitter, RXOP_ASSERT, node->flag, 0, nullptr);
    case RXN_EMPTY:
    case RXN_CAT:
    case RXN_ALT:
    case RXN_REPEAT:
    case RXN_GROUP:
        break;
    }
    assert(false);
    return STATUS_ERR_INVALID;
}

/**
 * schedule iterative emission tasks for a repetition syntax tree node.
 *
 * @param emitter non-null bytecode emitter
 * @param node non-null repeat AST node
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus expand_repeat(Emitter* emitter, const RxNode* node) {
    bool greedy = node->flag != 0;
    u32 child = node->first;
    ExecStatus status = STATUS_OK;
    if (node->maximum == RX_REPEAT_INF && node->minimum == 0) {
        u32 split = 0;
        u32 next = emitter->count + 1;
        u32 first_target = RX_NONE;
        u32 second_target = next;
        if (greedy) {
            first_target = next;
            second_target = RX_NONE;
        }
        status = emit_inst(emitter, RXOP_SPLIT, first_target, second_target, &split);
        if (status != STATUS_OK) {
            return status;
        }
        status = push_task(
            emitter, (CompileTask){ .kind = TK_STAR_END, .first = split, .greedy = greedy }
        );
        if (status != STATUS_OK) {
            return status;
        }
        return push_task(emitter, (CompileTask){ .kind = TK_EMIT, .node = child });
    }
    if (node->maximum == RX_REPEAT_INF) {
        status =
            push_task(emitter, (CompileTask){ .kind = TK_PLUS, .node = child, .greedy = greedy });
        if (status != STATUS_OK) {
            return status;
        }
        return push_task(
            emitter, (CompileTask){
                         .kind = TK_COPIES,
                         .node = child,
                         .first = static_cast(u32, node->minimum) - 1U,
                     }
        );
    }
    if (node->maximum > node->minimum) {
        status = push_task(
            emitter, (CompileTask){
                         .kind = TK_OPT,
                         .node = child,
                         .first = static_cast(u32, node->maximum - node->minimum),
                         .second = RX_NONE,
                         .greedy = greedy,
                     }
        );
        if (status != STATUS_OK) {
            return status;
        }
    }
    return push_task(
        emitter, (CompileTask){ .kind = TK_COPIES, .node = child, .first = node->minimum }
    );
}

/**
 * expand one syntax tree node into bytecode or follow-up compilation tasks.
 *
 * @param emitter non-null bytecode emitter
 * @param node_index index of the AST node to emit
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus expand_node(Emitter* emitter, u32 node_index) {
    const RxNode* node = rx_ast_node(emitter->ast, node_index);
    switch (static_cast(RxNodeKind, node->kind)) {
    case RXN_EMPTY:
        return STATUS_OK;
    case RXN_CHAR:
    case RXN_RAW:
    case RXN_ANY:
    case RXN_CLASS:
    case RXN_ASSERT:
        return emit_leaf(emitter, node);
    case RXN_CAT: {
        u32 first = node->first;
        u32 second = node->second;
        if (emitter->reverse) {
            first = node->second;
            second = node->first;
        }
        ExecStatus status = push_task(emitter, (CompileTask){ .kind = TK_EMIT, .node = second });
        if (status != STATUS_OK) {
            return status;
        }
        return push_task(emitter, (CompileTask){ .kind = TK_EMIT, .node = first });
    }
    case RXN_ALT: {
        u32 split = 0;
        ExecStatus status = emit_inst(emitter, RXOP_SPLIT, emitter->count + 1, RX_NONE, &split);
        if (status != STATUS_OK) {
            return status;
        }
        status = push_task(
            emitter, (CompileTask){ .kind = TK_ALT_MID, .node = node->second, .first = split }
        );
        if (status != STATUS_OK) {
            return status;
        }
        return push_task(emitter, (CompileTask){ .kind = TK_EMIT, .node = node->first });
    }
    case RXN_REPEAT:
        return expand_repeat(emitter, node);
    case RXN_GROUP: {
        if (node->flag == 0 || emitter->reverse) {
            return push_task(emitter, (CompileTask){ .kind = TK_EMIT, .node = node->first });
        }
        ExecStatus status = emit_inst(emitter, RXOP_SAVE, node->second * 2U, 0, nullptr);
        if (status != STATUS_OK) {
            return status;
        }
        status =
            push_task(emitter, (CompileTask){ .kind = TK_SAVE, .first = node->second * 2U + 1U });
        if (status != STATUS_OK) {
            return status;
        }
        return push_task(emitter, (CompileTask){ .kind = TK_EMIT, .node = node->first });
    }
    }
    assert(false);
    return STATUS_ERR_INVALID;
}

/**
 * emit or backpatch one optional repetition step for bounded quantifiers.
 *
 * @param emitter non-null bytecode emitter
 * @param task non-null optional repetition task
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus run_opt(Emitter* emitter, const Task* task) {
    bool greedy = task->greedy != 0;
    if (task->first > 0) {
        u32 split = 0;
        u32 next = emitter->count + 1;
        u32 first_target = task->second;
        u32 second_target = next;
        if (greedy) {
            first_target = next;
            second_target = task->second;
        }
        ExecStatus status = emit_inst(emitter, RXOP_SPLIT, first_target, second_target, &split);
        if (status != STATUS_OK) {
            return status;
        }
        status = push_task(
            emitter, (CompileTask){
                         .kind = TK_OPT,
                         .node = task->node,
                         .first = task->first - 1U,
                         .second = split,
                         .greedy = greedy,
                     }
        );
        if (status != STATUS_OK) {
            return status;
        }
        return push_task(emitter, (CompileTask){ .kind = TK_EMIT, .node = task->node });
    }
    u32 cursor = task->second;
    while (cursor != RX_NONE) {
        RxInst* inst = inst_at(emitter, cursor);
        u32* field = &inst->first;
        if (greedy) {
            field = &inst->second;
        }
        u32 next = *field;
        *field = emitter->count;
        cursor = next;
    }
    return STATUS_OK;
}

/**
 * emit the mid-alternation jump and schedule backpatching and the right branch.
 *
 * @param emitter non-null bytecode emitter
 * @param task non-null alternation mid task
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus run_alt_mid(Emitter* emitter, const Task* task) {
    u32 jump = 0;
    ExecStatus status = emit_inst(emitter, RXOP_JMP, RX_NONE, 0, &jump);
    if (status != STATUS_OK) {
        return status;
    }
    inst_at(emitter, task->first)->second = emitter->count;
    status = push_task(emitter, (CompileTask){ .kind = TK_PATCH_X, .first = jump });
    if (status != STATUS_OK) {
        return status;
    }
    return push_task(emitter, (CompileTask){ .kind = TK_EMIT, .node = task->node });
}

/**
 * emit the loop-back jump for a zero-or-more quantifier and patch the split exit.
 *
 * @param emitter non-null bytecode emitter
 * @param task non-null star completion task
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus run_star_end(Emitter* emitter, const Task* task) {
    ExecStatus status = emit_inst(emitter, RXOP_JMP, task->first, 0, nullptr);
    if (status != STATUS_OK) {
        return status;
    }
    if (task->greedy != 0) {
        inst_at(emitter, task->first)->second = emitter->count;
    } else {
        inst_at(emitter, task->first)->first = emitter->count;
    }
    return STATUS_OK;
}

/**
 * execute one popped compilation task from the explicit work stack.
 *
 * @param emitter non-null bytecode emitter
 * @param task non-null task descriptor
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus run_task(Emitter* emitter, const Task* task) {
    switch (static_cast(TaskKind, task->kind)) {
    case TK_EMIT:
        return expand_node(emitter, task->node);
    case TK_ALT_MID:
        return run_alt_mid(emitter, task);
    case TK_PATCH_X:
        inst_at(emitter, task->first)->first = emitter->count;
        return STATUS_OK;
    case TK_SAVE:
        return emit_inst(emitter, RXOP_SAVE, task->first, 0, nullptr);
    case TK_COPIES: {
        if (task->first == 0) {
            return STATUS_OK;
        }
        CompileTask next_copy = {
            .kind = TK_COPIES,
            .node = task->node,
            .first = task->first - 1U,
        };
        ExecStatus status = push_task(emitter, next_copy);
        if (status != STATUS_OK) {
            return status;
        }
        return push_task(emitter, (CompileTask){ .kind = TK_EMIT, .node = task->node });
    }
    case TK_OPT:
        return run_opt(emitter, task);
    case TK_STAR_END:
        return run_star_end(emitter, task);
    case TK_PLUS: {
        CompileTask plus_end = {
            .kind = TK_PLUS_END,
            .first = emitter->count,
            .greedy = task->greedy != 0,
        };
        ExecStatus status = push_task(emitter, plus_end);
        if (status != STATUS_OK) {
            return status;
        }
        return push_task(emitter, (CompileTask){ .kind = TK_EMIT, .node = task->node });
    }
    case TK_PLUS_END: {
        u32 next = emitter->count + 1;
        if (task->greedy != 0) {
            return emit_inst(emitter, RXOP_SPLIT, task->first, next, nullptr);
        }
        return emit_inst(emitter, RXOP_SPLIT, next, task->first, nullptr);
    }
    }
    assert(false);
    return STATUS_ERR_INVALID;
}

/**
 * process all tasks on the explicit compilation stack until empty or capped.
 *
 * @param emitter non-null bytecode emitter
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus drain_tasks(Emitter* emitter) {
    while (byte_buffer_length(emitter->tasks) > 0) {
        if (emitter->work >= RX_MAX_WORK) {
            return STATUS_ERR_OVERFLOW;
        }
        emitter->work += 1;
        u64 remaining = byte_buffer_length(emitter->tasks) - static_cast(u64, sizeof(Task));
        Task task = { 0 };
        core_memcpy(
            &task, byte_buffer_data(emitter->tasks) + remaining, static_cast(u64, sizeof(Task))
        );
        ExecStatus status = byte_buffer_resize(emitter->tasks, remaining);
        if (status != STATUS_OK) {
            return status;
        }
        status = run_task(emitter, &task);
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * compile one forward or reverse bytecode program from a parsed syntax tree.
 *
 * @param ast non-null parsed syntax tree
 * @param reverse true to emit the reversed program for backward search
 * @param out_program non-null output receiving the owned instruction buffer
 * @param out_count non-null output receiving the emitted instruction count
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus build_program(
    const RxAst* ast,
    bool reverse,
    ByteBuffer** out_program,
    u32* out_count
) {
    Emitter emitter = { .ast = ast, .count = 0, .work = 0, .reverse = reverse };
    ExecStatus status = byte_buffer_create(ast->allocator, 0, &emitter.instructions);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_create(ast->allocator, 0, &emitter.tasks);
    if (status != STATUS_OK) {
        byte_buffer_destroy(emitter.instructions);
        return status;
    }
    status = emit_inst(&emitter, RXOP_SAVE, 0, 0, nullptr);
    if (status == STATUS_OK) {
        status = push_task(&emitter, (CompileTask){ .kind = TK_EMIT, .node = ast->root });
    }
    if (status == STATUS_OK) {
        status = drain_tasks(&emitter);
    }
    if (status == STATUS_OK) {
        status = emit_inst(&emitter, RXOP_SAVE, 1, 0, nullptr);
    }
    if (status == STATUS_OK) {
        status = emit_inst(&emitter, RXOP_MATCH, 0, 0, nullptr);
    }
    byte_buffer_destroy(emitter.tasks);
    if (status != STATUS_OK) {
        byte_buffer_destroy(emitter.instructions);
        return status;
    }
    *out_program = emitter.instructions;
    *out_count = emitter.count;
    return STATUS_OK;
}

/**
 * extract a leading sequence of literal UTF-8 characters for fast prefix skipping.
 *
 * @param regex non-null compiled regex handle with forward bytecode populated
 */
static void extract_prefix(Regex* regex) {
    const RxInst* program = rx_program_insts(regex->forward);
    regex->prefix_length = 0;
    for (u32 pc = 0; pc < regex->forward_count; pc += 1) {
        if (program[pc].opcode == RXOP_SAVE) {
            continue;
        }
        if (program[pc].opcode != RXOP_CHAR) {
            return;
        }
        u8 encoded[4] = { 0 };
        u8 byte_count = utf8_encode(program[pc].first, encoded);
        if (byte_count == 0) {
            return;
        }
        if (static_cast(u32, regex->prefix_length) + byte_count > REGEX_PREFIX_MAX) {
            return;
        }
        for (u8 index = 0; index < byte_count; index += 1) {
            regex->prefix[regex->prefix_length + index] = encoded[index];
        }
        regex->prefix_length = u8_from_u32(static_cast(u32, regex->prefix_length) + byte_count);
    }
}

/**
 * compile a parsed syntax tree into forward and reverse bytecode programs.
 *
 * @param ast non-null parsed syntax tree
 * @param regex non-null destination compiled regex handle
 * @param out_error non-null output receiving compilation errors
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus rx_compile_ast(RxAst* ast, Regex* regex, RegexError* out_error) {
    ExecStatus status = build_program(ast, false, &regex->forward, &regex->forward_count);
    if (status == STATUS_OK) {
        status = build_program(ast, true, &regex->reverse, &regex->reverse_count);
        if (status != STATUS_OK) {
            byte_buffer_destroy(regex->forward);
            regex->forward = nullptr;
        }
    }
    if (status == STATUS_ERR_OVERFLOW) {
        *out_error = (RegexError){ .kind = REGEX_ERR_TOO_LARGE, .offset = 0 };
        return STATUS_ERR_INVALID;
    }
    if (status != STATUS_OK) {
        return status;
    }
    regex->ranges = ast->ranges;
    regex->classes = ast->classes;
    ast->ranges = nullptr;
    ast->classes = nullptr;
    regex->group_count = ast->group_count + 1U;
    extract_prefix(regex);
    return STATUS_OK;
}

/**
 * compile a UTF-8 regular expression pattern using the supplied allocator.
 *
 * @param allocator valid allocator owning the compiled handle and internal tables
 * @param pattern pattern bytes to compile
 * @param out_regex non-null output receiving the compiled handle, set to null on error
 * @param out_error non-null output receiving error details on invalid patterns
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus regex_compile(
    Allocator allocator,
    ByteSlice pattern,
    Regex** out_regex,
    RegexError* out_error
) {
    if (out_regex == nullptr || out_error == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_regex = nullptr;
    *out_error = (RegexError){ .kind = REGEX_ERR_NONE, .offset = 0 };
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    void* memory = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(Regex)), static_cast(u64, alignof(Regex)), &memory
    );
    if (status != STATUS_OK) {
        return status;
    }
    Regex* regex = static_cast(Regex*, memory);
    regex->allocator = allocator;
    RxAst ast = { 0 };
    status = rx_ast_init(&ast, allocator);
    if (status == STATUS_OK) {
        status = rx_parse(&ast, pattern, out_error);
    }
    if (status == STATUS_OK) {
        status = rx_compile_ast(&ast, regex, out_error);
    }
    rx_ast_destroy(&ast);
    if (status != STATUS_OK) {
        regex_destroy(regex);
        return status;
    }
    *out_regex = regex;
    return STATUS_OK;
}

/**
 * release a compiled regular expression and all owned tables.
 *
 * @param regex compiled handle to destroy, or null for a no-op
 */
void regex_destroy(Regex* regex) {
    if (regex == nullptr) {
        return;
    }
    Allocator allocator = regex->allocator;
    byte_buffer_destroy(regex->forward);
    byte_buffer_destroy(regex->reverse);
    byte_buffer_destroy(regex->ranges);
    byte_buffer_destroy(regex->classes);
    allocator_free(allocator, regex, static_cast(u64, sizeof(Regex)));
}

/**
 * initialize an empty syntax tree backed by allocator.
 *
 * @param ast non-null syntax tree to initialize
 * @param allocator valid allocator owning the syntax tree buffers
 * @return execution status; STATUS_OK on success or an allocation error
 */
[[nodiscard]] ExecStatus rx_ast_init(RxAst* ast, Allocator allocator) {
    *ast = (RxAst){ .allocator = allocator };
    ExecStatus status = byte_buffer_create(allocator, 0, &ast->nodes);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &ast->ranges);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &ast->classes);
    }
    if (status != STATUS_OK) {
        rx_ast_destroy(ast);
    }
    return status;
}

/**
 * release all buffers owned by a syntax tree.
 *
 * @param ast non-null syntax tree to destroy
 */
void rx_ast_destroy(RxAst* ast) {
    byte_buffer_destroy(ast->nodes);
    byte_buffer_destroy(ast->ranges);
    byte_buffer_destroy(ast->classes);
    ast->nodes = nullptr;
    ast->ranges = nullptr;
    ast->classes = nullptr;
}

/**
 * append a node to a syntax tree and return its node index.
 *
 * @param ast non-null target syntax tree
 * @param node node payload to append
 * @param out_index non-null output receiving the appended node index
 * @return execution status; STATUS_OK on success, STATUS_ERR_OVERFLOW, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus rx_ast_add(RxAst* ast, RxNode node, u32* out_index) {
    u64 count = byte_buffer_length(ast->nodes) / static_cast(u64, sizeof(RxNode));
    if (count >= RX_NONE - 1) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus status = rx_buffer_append(ast->nodes, &node, static_cast(u64, sizeof(RxNode)));
    if (status != STATUS_OK) {
        return status;
    }
    *out_index = u32_from_u64(count);
    return STATUS_OK;
}

/**
 * test whether a Unicode codepoint belongs to a compiled character class.
 *
 * @param regex non-null compiled regex handle
 * @param class_index index into the regex class table
 * @param codepoint unicode scalar value to test
 * @return true when codepoint is contained in the class
 */
[[nodiscard]] bool rx_class_has(const Regex* regex, u32 class_index, u32 codepoint) {
    const RxClass* class_info = &rx_classes(regex)[class_index];
    if (codepoint < 128) {
        return ((class_info->ascii[codepoint >> 6] >> (codepoint & 63U)) & 1ULL) != 0;
    }
    const RxRange* ranges = rx_ranges(regex) + class_info->first;
    u32 low = 0;
    u32 high = class_info->count;
    while (low < high) {
        u32 middle = low + (high - low) / 2;
        if (codepoint < ranges[middle].low) {
            high = middle;
        } else if (codepoint > ranges[middle].high) {
            low = middle + 1;
        } else {
            return true;
        }
    }
    return false;
}

/**
 * test whether an ASCII byte counts as a regex word character.
 *
 * @param byte byte value to classify
 * @return true for ASCII digits, letters, and underscore
 */
[[nodiscard]] bool rx_is_word_byte(u8 byte) {
    return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'z')
           || (byte >= 'A' && byte <= 'Z') || byte == '_';
}
