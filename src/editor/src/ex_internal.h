/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/filter.h"
#include "workspace_internal.h"

constexpr u32 EX_MAX_ARGS = 32U;
constexpr u32 EX_MAX_SCALAR = 0x10FFFFU;

typedef struct {
    ByteSlice name;
    bool bang;
    ByteSlice args[EX_MAX_ARGS];
    u32 arg_count;
} ExCommand;

typedef struct {
    ByteSlice pattern;
    ByteSlice replace;
    bool global;
} ExSubstParts;

typedef struct {
    ByteSlice* items;
    u32 count;
    u32 capacity;
} ExCandList;

typedef struct {
    const Workspace* workspace;
    ExCandList* list;
    Arena* frame;
    ByteSlice prefix;
} ExCompleteCtx;

typedef struct {
    Workspace* workspace;
    Arena* scratch;
    const ExCommand* command;
} ExCmdCtx;

/**
 * report whether byte is an ASCII space or horizontal tab.
 *
 * @param byte input byte to classify.
 * @return true for space or tab, false otherwise.
 */
bool ex_is_space(u8 byte);

/**
 * parse an unsigned decimal integer strictly from all bytes of text.
 *
 * @param text input slice containing ASCII decimal digits.
 * @param out_value destination receiving the parsed value on success.
 * @return true when text is non-empty, numeric, and does not overflow u64.
 */
bool ex_parse_u64(ByteSlice text, u64* out_value);

/**
 * parse a boolean option value from true/on/1 or false/off/0.
 *
 * @param text input slice to decode.
 * @param out_value destination receiving the decoded boolean.
 * @return true when text matches a recognized boolean spelling.
 */
bool ex_parse_bool(ByteSlice text, bool* out_value);

/**
 * return the basename slice following the final slash in path.
 *
 * @param path input path slice.
 * @return slice after the last slash, or path itself when no slash exists.
 */
ByteSlice ex_path_base(ByteSlice path);

/**
 * test whether haystack contains needle as a contiguous byte sequence.
 *
 * @param haystack slice to search inside.
 * @param needle target byte sequence.
 * @return true when needle appears in haystack.
 */
bool ex_slice_contains(ByteSlice haystack, ByteSlice needle);

/**
 * detect a substitute command prefix followed by a valid delimiter byte.
 *
 * @param line command line with trailing CR already removed.
 * @param start offset of the command name inside line.
 * @param out_delim destination receiving the delimiter byte offset.
 * @return true when line starts a substitute command.
 */
bool ex_match_subst(ByteSlice line, u64 start, u64* out_delim);

/**
 * parse the pattern, replacement, and global flag of a substitute command.
 *
 * @param workspace active workspace for error reporting.
 * @param scratch arena used to store unescaped pattern and replacement bytes.
 * @param line full command line slice.
 * @param delim_index offset of the opening delimiter byte.
 * @param out_parts destination receiving decoded substitute components.
 * @return success on success, or an invalid or OOM error.
 */
[[nodiscard]] ExecStatus ex_parse_subst(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice line,
    u64 delim_index,
    ExSubstParts* out_parts
);

/**
 * strip leading colons, comments, and CR bytes from an ex command line.
 *
 * @param line raw input line.
 * @param out_end destination receiving the trimmed exclusive end offset.
 * @return starting offset of command text, or out_end when the line is empty or a comment.
 */
u64 ex_skip_leader(ByteSlice line, u64* out_end);

/**
 * read the command name and optional trailing bang marker starting at offset.
 *
 * @param workspace active workspace for error reporting.
 * @param line trimmed line slice.
 * @param start offset where command name begins.
 * @param out_command destination receiving name and bang fields.
 * @param out_next destination receiving offset immediately after name and optional bang.
 * @return success on success, or STATUS_ERR_INVALID for malformed command syntax.
 */
[[nodiscard]] ExecStatus ex_read_head(
    Workspace* workspace,
    ByteSlice line,
    u64 start,
    ExCommand* out_command,
    u64* out_next
);

/**
 * tokenize command arguments respecting single quotes, double quotes, and escapes.
 *
 * @param workspace active workspace for error reporting.
 * @param scratch arena backing unescaped argument bytes.
 * @param line trimmed line slice starting after the command head.
 * @param start offset where arguments begin.
 * @param out_command command receiving populated args and arg_count fields.
 * @return success on success, or an invalid or OOM error.
 */
[[nodiscard]] ExecStatus ex_parse_args(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice line,
    u64 start,
    ExCommand* out_command
);

/**
 * copy one completion candidate into the candidate list when capacity remains.
 *
 * @param list destination candidate list.
 * @param arena arena backing the copied slice.
 * @param text candidate bytes to copy.
 * @return success on success or when full, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_cand_push(ExCandList* list, Arena* arena, ByteSlice text);

/**
 * concatenate three slices into one completion candidate when capacity remains.
 *
 * @param list destination candidate list.
 * @param arena arena backing the joined slice.
 * @param prefix first slice part.
 * @param middle second slice part.
 * @param suffix third slice part.
 * @return success on success or when full, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_cand_join(
    ExCandList* list,
    Arena* arena,
    ByteSlice prefix,
    ByteSlice middle,
    ByteSlice suffix
);

/**
 * sort a slice array lexicographically in place using heapsort.
 *
 * @param items slice array to sort.
 * @param count number of entries in items.
 */
void ex_sort_slices(ByteSlice* items, u32 count);

/**
 * apply one :set option command using the declarative option table.
 *
 * @param workspace active editor workspace.
 * @param args parsed option name and optional value slices.
 * @param arg_count number of entries in args.
 * @return success on success, or a validation or update error.
 */
[[nodiscard]] ExecStatus ex_option_set(Workspace* workspace, const ByteSlice* args, u32 arg_count);

/**
 * collect sorted :set option names matching the completion prefix.
 *
 * @param context shared completion state and prefix.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_option_complete_name(const ExCompleteCtx* context);

/**
 * collect valid :set option values matching the completion prefix.
 *
 * @param context shared completion state and prefix.
 * @param option option name whose values are requested.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_option_complete_value(const ExCompleteCtx* context, ByteSlice option);

/**
 * report whether name identifies a shell filter ex command.
 *
 * @param name parsed command name slice.
 * @param out_kind destination receiving the matching filter kind.
 * @return true when name maps to pipe, insert-output, or append-output.
 */
bool ex_cmd_filter_kind(ByteSlice name, FilterKind* out_kind);

/**
 * dispatch one parsed ex command through the declarative command registry.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena for command execution.
 * @param command parsed command name, bang flag, and arguments.
 * @return handler status or a validation error.
 */
[[nodiscard]] ExecStatus ex_cmd_dispatch(
    Workspace* workspace,
    Arena* scratch,
    const ExCommand* command
);

/**
 * collect sorted command names and aliases matching the completion prefix.
 *
 * @param context shared completion state and prefix.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_cmd_complete_name(const ExCompleteCtx* context);

/**
 * collect argument completions for the command in tokens at token_index.
 *
 * @param context shared completion state and prefix.
 * @param tokens tokenized command line prefix.
 * @param token_count number of populated entries in tokens.
 * @param token_index zero-based index of the token being completed.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_cmd_complete_arg(
    const ExCompleteCtx* context,
    const ByteSlice* tokens,
    u32 token_count,
    u32 token_index
);

/**
 * complete filesystem path entries matching context->prefix.
 *
 * @param context shared completion state and prefix.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_complete_paths(const ExCompleteCtx* context);

/**
 * complete registered grammar language names matching context->prefix.
 *
 * @param context shared completion state and prefix.
 * @param syntax_only true to restrict results to loaded non-builtin grammar languages.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_complete_langs(const ExCompleteCtx* context, bool syntax_only);
