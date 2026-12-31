/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-30
 */
#include "ex_internal.h"

#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "filter.h"
#include "workspace_internal.h"
#include "ws_bus.h"
#include "grammar/grammar.h"
#include "lsp/host.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "term/layout.h"
#include "ui/ui_options.h"

static constexpr u32 EX_TABSTOP_MIN = 1U;
static constexpr u32 EX_TABSTOP_MAX = 32U;
static constexpr u32 EX_SYNTAX_MESSAGE_CAP = 32U;
static constexpr u32 EX_COMPLETION_DELAY_MAX = 5000U;
static constexpr u32 EX_COMPLETION_MIN_MAX = 32U;

typedef enum : u8 {
    EX_OPT_BOOL = 0,
    EX_OPT_UINT,
    EX_OPT_ENUM,
    EX_OPT_CUSTOM,
} ExOptionKind;

typedef enum : u8 {
    EX_OPT_LAYOUT = 1U << 0,
    EX_OPT_RESET_SCROLL = 1U << 1,
    EX_OPT_CLEAR_INDENT = 1U << 2,
    EX_OPT_STALE_TREE = 1U << 3,
    EX_OPT_NO_VALUE_COMP = 1U << 4,
    EX_OPT_NEGATED_VALUE = 1U << 5,
    EX_OPT_RESIZE = 1U << 6,
    EX_OPT_RELAYOUT = 1U << 7,
} ExOptionFlag;

typedef enum : u8 {
    EX_BOOL_CURSORLINE = 0,
    EX_BOOL_INDENT_GUIDES,
    EX_BOOL_INLAY_HINTS,
    EX_BOOL_SEMANTIC_TOKENS,
    EX_BOOL_ICONS,
    EX_BOOL_CLOCK,
    EX_BOOL_TREE_HIDDEN,
    EX_BOOL_TREE_FOLLOW,
    EX_BOOL_AUTO_PAIRS,
    EX_BOOL_AUTO_COMPLETION,
    EX_BOOL_MOUSE,
    EX_BOOL_WHICH_KEY,
    EX_BOOL_GIT_SIGNS,
    EX_BOOL_FIRST_RUN_HINT,
    EX_BOOL_CLIPBOARD,
    EX_BOOL_EXPANDTAB,
    EX_BOOL_WRAP,
    EX_BOOL_WORDWRAP,
    EX_BOOL_NUMBER,
    EX_BOOL_RELNUMBER,
} ExBoolField;

typedef enum : u8 {
    EX_UINT_TABSTOP = 0,
    EX_UINT_FILTER_JOBS,
    EX_UINT_COMP_DELAY,
    EX_UINT_COMP_MIN,
    EX_UINT_TREE_WIDTH,
} ExUintField;

typedef struct {
    Workspace* workspace;
    ByteSlice value;
    bool has_value;
    bool negated;
} ExOptRequest;

typedef struct ExOptionSpec ExOptionSpec;

typedef ExecStatus (*ExOptSetter)(const ExOptRequest* request, const ExOptionSpec* spec);
typedef ExecStatus (*ExOptCompleter)(const ExCompleteCtx* context, const ExOptionSpec* spec);

struct ExOptionSpec {
    const char* name;
    const char* alias;
    const char* negated;
    ExOptionKind kind;
    u8 flags;
    u8 field_id;
    u32 min_value;
    u32 max_value;
    const char* missing_msg;
    const char* error_msg;
    const char* const* values;
    u32 value_count;
    ExOptSetter set;
    ExOptCompleter complete;
};

static const char* const BOOL_VALUES[] = { "false", "true" };
static const char* const FILEFORMAT_VALUES[] = { "dos", "unix" };
static const char* const STATUSLINE_VALUES[] = { "plain", "powerline" };
static const char* const WIDTH_MODE_VALUES[] = { "legacy", "unicode" };
static const char* const BASELINE_VALUES[] = { "head", "index" };
static const char* const UNDO_VALUES[] = { "unlimited" };

/**
 * recompute layout configuration and invalidate caches for every open view.
 *
 * @param workspace active editor workspace.
 * @param reset_scroll true to reset vertical and horizontal scroll anchors.
 */
static void apply_layout(Workspace* workspace, bool reset_scroll) {
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        View* view = ws_view(workspace, view_id);
        view->cfg = ws_buffer_layout(workspace, ws_buffer_const(workspace, view->buffer));
        if (reset_scroll) {
            view->anchor.top_visual_row = 0;
            view->anchor.horiz_col = 0;
        }
        layout_cache_invalidate_all(view->cache);
    }
}

/**
 * locate the backing boolean option pointer for a table-driven bool field.
 *
 * @param options workspace options container.
 * @param field identifier from ExBoolField.
 * @return mutable pointer to the option storage.
 */
static bool* bool_slot(WsOptions* options, ExBoolField field) {
    switch (field) {
    case EX_BOOL_CURSORLINE:
        return &options->ui.cursorline;
    case EX_BOOL_INDENT_GUIDES:
        return &options->ui.indent_guides;
    case EX_BOOL_INLAY_HINTS:
        return &options->ui.inlay_hints;
    case EX_BOOL_SEMANTIC_TOKENS:
        return &options->ui.semantic_tokens;
    case EX_BOOL_ICONS:
        return &options->ui.icons;
    case EX_BOOL_CLOCK:
        return &options->ui.clock;
    case EX_BOOL_TREE_HIDDEN:
        return &options->ui.tree_hidden;
    case EX_BOOL_TREE_FOLLOW:
        return &options->ui.tree_follow;
    case EX_BOOL_AUTO_PAIRS:
        return &options->auto_pairs;
    case EX_BOOL_AUTO_COMPLETION:
        return &options->auto_completion;
    case EX_BOOL_MOUSE:
        return &options->ui.mouse;
    case EX_BOOL_WHICH_KEY:
        return &options->ui.which_key;
    case EX_BOOL_GIT_SIGNS:
        return &options->ui.git_signs;
    case EX_BOOL_FIRST_RUN_HINT:
        return &options->ui.first_run_hint;
    case EX_BOOL_CLIPBOARD:
        return &options->ui.clipboard;
    case EX_BOOL_EXPANDTAB:
        return &options->expandtab;
    case EX_BOOL_WRAP:
        return &options->layout.wrap;
    case EX_BOOL_WORDWRAP:
        return &options->layout.wordwrap;
    case EX_BOOL_NUMBER:
        return &options->layout.show_line_numbers;
    case EX_BOOL_RELNUMBER:
        return &options->layout.relative_line_numbers;
    }
    return &options->ui.icons;
}

/**
 * apply a boolean option from the declarative table and propagate side effects.
 *
 * @param request option update request.
 * @param spec matching option specification.
 * @return success on success, or STATUS_ERR_INVALID for an unrecognized boolean value.
 */
static ExecStatus set_bool(const ExOptRequest* request, const ExOptionSpec* spec) {
    bool enabled = !request->negated;
    if (request->has_value && !ex_parse_bool(request->value, &enabled)) {
        ws_set_error(request->workspace, "invalid boolean value");
        if ((spec->flags & EX_OPT_STALE_TREE) != 0U) {
            request->workspace->tree.stale = true;
        }
        return STATUS_ERR_INVALID;
    }
    ExBoolField field = static_cast(ExBoolField, spec->field_id);
    *bool_slot(&request->workspace->options, field) = enabled;
    if (field == EX_BOOL_EXPANDTAB) {
        request->workspace->options.expandtab_overridden = true;
        request->workspace->options.expandtab_from_rc = request->workspace->options.rc_loading;
    }
    if ((spec->flags & EX_OPT_CLEAR_INDENT) != 0U) {
        ws_refresh_language(request->workspace);
    }
    if ((spec->flags & EX_OPT_LAYOUT) != 0U) {
        bool reset_scroll = (spec->flags & EX_OPT_RESET_SCROLL) != 0U;
        apply_layout(request->workspace, reset_scroll);
    }
    return STATUS_OK;
}

/**
 * write a validated unsigned integer into the option field identified by spec.
 *
 * @param workspace active editor workspace.
 * @param spec matching option specification.
 * @param parsed validated integer within spec bounds.
 */
static void store_uint(Workspace* workspace, const ExOptionSpec* spec, u64 parsed) {
    ExUintField field = static_cast(ExUintField, spec->field_id);
    switch (field) {
    case EX_UINT_TABSTOP:
        workspace->options.layout.tabstop = narrow_u8(parsed);
        workspace->options.tabstop_overridden = true;
        workspace->options.tabstop_from_rc = workspace->options.rc_loading;
        break;
    case EX_UINT_FILTER_JOBS:
        workspace->options.filter_jobs = narrow_u32(parsed);
        break;
    case EX_UINT_COMP_DELAY:
        workspace->options.completion_delay_ms = narrow_u32(parsed);
        break;
    case EX_UINT_COMP_MIN:
        workspace->options.completion_min_chars = narrow_u32(parsed);
        break;
    case EX_UINT_TREE_WIDTH:
        workspace->options.ui.tree_width = narrow_u16(parsed);
        break;
    }
}

/**
 * parse, bounds-check, and store an unsigned integer option.
 *
 * @param request option update request.
 * @param spec matching option specification.
 * @return success on success, or STATUS_ERR_INVALID when missing or out of bounds.
 */
static ExecStatus set_uint(const ExOptRequest* request, const ExOptionSpec* spec) {
    u64 parsed = 0;
    if (!request->has_value || !ex_parse_u64(request->value, &parsed)) {
        ws_set_error(request->workspace, spec->error_msg);
        return STATUS_ERR_INVALID;
    }
    if (parsed < spec->min_value || parsed > spec->max_value) {
        ws_set_error(request->workspace, spec->error_msg);
        return STATUS_ERR_INVALID;
    }
    store_uint(request->workspace, spec, parsed);
    if ((spec->flags & EX_OPT_CLEAR_INDENT) != 0U) {
        ws_refresh_language(request->workspace);
    }
    if ((spec->flags & EX_OPT_LAYOUT) != 0U) {
        apply_layout(request->workspace, false);
    }
    if ((spec->flags & EX_OPT_RESIZE) != 0U) {
        ws_resize(
            request->workspace, request->workspace->view_dims.rows,
            request->workspace->view_dims.cols
        );
    }
    return STATUS_OK;
}

/**
 * toggle the focused buffer BOM flag from bom or nobom.
 *
 * @param request option update request.
 * @param spec matching option specification.
 * @return success on success, or STATUS_ERR_INVALID for an invalid boolean value.
 */
static ExecStatus set_bom(const ExOptRequest* request, [[maybe_unused]] const ExOptionSpec* spec) {
    bool enabled = !request->negated;
    if (request->has_value && !ex_parse_bool(request->value, &enabled)) {
        ws_set_error(request->workspace, "invalid boolean value");
        return STATUS_ERR_INVALID;
    }
    buffer_set_bom(ws_focused_buffer(request->workspace)->buf, enabled);
    return STATUS_OK;
}

/**
 * set the focused buffer line ending format to unix or dos.
 *
 * @param request option update request.
 * @param spec matching option specification.
 * @return success on success, or STATUS_ERR_INVALID for an unknown format.
 */
static ExecStatus set_fileformat(const ExOptRequest* request, const ExOptionSpec* spec) {
    if (!request->has_value) {
        ws_set_error(request->workspace, spec->error_msg);
        return STATUS_ERR_INVALID;
    }
    bool is_dos = slice_eq(request->value, SLICE_LIT("dos"));
    bool is_unix = slice_eq(request->value, SLICE_LIT("unix"));
    if (!is_dos && !is_unix) {
        ws_set_error(request->workspace, spec->error_msg);
        return STATUS_ERR_INVALID;
    }
    buffer_set_crlf(ws_focused_buffer(request->workspace)->buf, is_dos);
    return STATUS_OK;
}

/**
 * set the git sign baseline to index or head.
 *
 * @param request option update request.
 * @param spec matching option specification.
 * @return success on success, or STATUS_ERR_INVALID when missing or invalid.
 */
static ExecStatus set_baseline(const ExOptRequest* request, const ExOptionSpec* spec) {
    if (!request->has_value) {
        ws_set_error(request->workspace, spec->missing_msg);
        return STATUS_ERR_INVALID;
    }
    if (slice_eq(request->value, SLICE_LIT("index"))) {
        request->workspace->options.ui.git_sign_baseline = GIT_SIGN_BASELINE_INDEX;
        return STATUS_OK;
    }
    if (slice_eq(request->value, SLICE_LIT("head"))) {
        request->workspace->options.ui.git_sign_baseline = GIT_SIGN_BASELINE_HEAD;
        return STATUS_OK;
    }
    ws_set_error(request->workspace, spec->error_msg);
    return STATUS_ERR_INVALID;
}

/**
 * override terminal width calculation mode to unicode or legacy.
 *
 * @param request option update request.
 * @param spec matching option specification.
 * @return success on success, or STATUS_ERR_INVALID when missing or invalid.
 */
static ExecStatus set_width_mode(const ExOptRequest* request, const ExOptionSpec* spec) {
    if (!request->has_value) {
        ws_set_error(request->workspace, spec->missing_msg);
        return STATUS_ERR_INVALID;
    }
    if (slice_eq(request->value, SLICE_LIT("unicode"))) {
        ws_override_width(request->workspace, WIDTH_MODE_UNICODE);
        return STATUS_OK;
    }
    if (slice_eq(request->value, SLICE_LIT("legacy"))) {
        ws_override_width(request->workspace, WIDTH_MODE_LEGACY);
        return STATUS_OK;
    }
    ws_set_error(request->workspace, spec->error_msg);
    return STATUS_ERR_INVALID;
}

/**
 * set statusline rendering style to powerline or plain.
 *
 * @param request option update request.
 * @param spec matching option specification.
 * @return success on success, or STATUS_ERR_INVALID for an unknown style.
 */
static ExecStatus set_statusline(const ExOptRequest* request, const ExOptionSpec* spec) {
    if (!request->has_value) {
        ws_set_error(request->workspace, spec->error_msg);
        return STATUS_ERR_INVALID;
    }
    bool powerline = slice_eq(request->value, SLICE_LIT("powerline"));
    bool plain = slice_eq(request->value, SLICE_LIT("plain"));
    if (!powerline && !plain) {
        ws_set_error(request->workspace, spec->error_msg);
        return STATUS_ERR_INVALID;
    }
    request->workspace->options.ui.powerline = powerline;
    return STATUS_OK;
}

/**
 * set tabline visibility mode and relayout the workspace.
 *
 * @param request option update request.
 * @param spec matching option specification.
 * @return success on success, or STATUS_ERR_INVALID for an unknown mode.
 */
static ExecStatus set_tabline(const ExOptRequest* request, const ExOptionSpec* spec) {
    TablineMode mode = TABLINE_MULTIPLE;
    if (!request->has_value || !tabline_mode_from_name(request->value, &mode)) {
        ws_set_error(request->workspace, spec->error_msg);
        return STATUS_ERR_INVALID;
    }
    request->workspace->options.ui.tabline = mode;
    ws_relayout(request->workspace);
    return STATUS_OK;
}

/**
 * publish the active syntax or grammar language name for the focused buffer.
 *
 * @param workspace active editor workspace.
 * @param slot focused buffer slot.
 */
static void show_syntax(Workspace* workspace, const BufferSlot* slot) {
    u8 message[EX_SYNTAX_MESSAGE_CAP];
    ByteSlice label = SLICE_LIT("syntax: ");
    ByteSlice name = lexer_name(syntax_cache_kind(slot->syntax));
    if (grammar_parse_is_active(slot->gparse)) {
        name = grammar_lang_name(workspace->grammars, grammar_parse_lang(slot->gparse));
    }
    name = slice_take(name, EX_SYNTAX_MESSAGE_CAP - label.len);
    core_memcpy(message, label.ptr, label.len);
    core_memcpy(message + label.len, name.ptr, name.len);
    ws_post_message(workspace, slice_from_parts(message, label.len + name.len));
}

/**
 * query or override the focused buffer syntax lexer or tree-sitter grammar.
 *
 * @param request option update request.
 * @param spec matching option specification.
 * @return success on success, or an invalid or LSP sync error.
 */
static ExecStatus set_syntax(
    const ExOptRequest* request,
    [[maybe_unused]] const ExOptionSpec* spec
) {
    Workspace* workspace = request->workspace;
    BufferSlot* slot = ws_focused_buffer(workspace);
    if (!request->has_value) {
        show_syntax(workspace, slot);
        return STATUS_OK;
    }
    LexerKind kind = LEXER_PLAIN;
    GrammarId grammar = grammar_find(workspace->grammars, request->value);
    if (!grammar_id_is_null(grammar) && !grammar_lang_is_loaded(workspace->grammars, grammar)) {
        grammar = GRAMMAR_NULL;
    }
    bool known = !grammar_id_is_null(grammar);
    if (!known && slice_eq(request->value, SLICE_LIT("auto"))) {
        slot->syntax_overridden = false;
        return ws_redetect_syntax(workspace);
    }
    if (!known) {
        known = slice_eq(request->value, SLICE_LIT("off"));
    }
    if (!known) {
        known = lexer_from_name(request->value, &kind);
    }
    if (!known) {
        ws_set_error(workspace, "unknown syntax");
        return STATUS_ERR_INVALID;
    }
    if (!slice_eq(request->value, SLICE_LIT("off"))) {
        ByteSlice language = slice_empty();
        if (grammar_id_is_null(grammar)) {
            language = lexer_name(kind);
        } else {
            language = grammar_lang_name(workspace->grammars, grammar);
            if (slice_eq(language, SLICE_LIT("tsx"))) {
                language = SLICE_LIT("typescript");
            }
        }
        ws_set_buffer_language(slot, language);
    }
    slot->syntax_overridden = true;
    TRY(ws_set_language(workspace, slot, grammar, kind));
    return lsp_sync_buffer(workspace->lsp, ws_focused_view_const(workspace)->buffer.raw);
}

/**
 * set the workspace undo limit and propagate it to every open buffer.
 *
 * @param request option update request.
 * @param spec matching option specification.
 * @return success on success, or an invalid or buffer update error.
 */
static ExecStatus set_undolimit(const ExOptRequest* request, const ExOptionSpec* spec) {
    Workspace* workspace = request->workspace;
    if (!request->has_value) {
        ws_set_error(workspace, spec->missing_msg);
        return STATUS_ERR_INVALID;
    }
    u32 limit = UNDO_LIMIT_UNLIMITED;
    if (!slice_eq(request->value, SLICE_LIT("unlimited"))) {
        u64 parsed = 0;
        if (!ex_parse_u64(request->value, &parsed) || parsed >= UNDO_LIMIT_UNLIMITED) {
            ws_set_error(workspace, spec->error_msg);
            return STATUS_ERR_INVALID;
        }
        if (parsed > 0) {
            limit = narrow_u32(parsed);
        }
    }
    workspace->options.undo_limit = limit;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        ExecStatus status = buffer_cap_undo(ws_buffer(workspace, id)->buf, limit);
        if (status != STATUS_OK) {
            ws_set_error(workspace, "failed to update undolimit");
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * complete static option values from spec->values matching context->prefix.
 *
 * @param context shared completion state and prefix.
 * @param spec option specification supplying static value strings.
 * @return success on success, or an OOM error.
 */
static ExecStatus complete_static(const ExCompleteCtx* context, const ExOptionSpec* spec) {
    for (u32 index = 0; index < spec->value_count; index += 1U) {
        ByteSlice value = slice_from_cstr(spec->values[index]);
        if (slice_starts_with(value, context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, value));
        }
    }
    return STATUS_OK;
}

/**
 * complete tabline visibility mode names matching context->prefix.
 *
 * @param context shared completion state and prefix.
 * @param spec matching option specification.
 * @return success on success, or an OOM error.
 */
static ExecStatus complete_tabline(
    const ExCompleteCtx* context,
    [[maybe_unused]] const ExOptionSpec* spec
) {
    u32 count = tabline_mode_count();
    for (u32 index = 0; index < count; index += 1U) {
        ByteSlice name = tabline_mode_name(static_cast(TablineMode, index));
        if (slice_starts_with(name, context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, name));
        }
    }
    return STATUS_OK;
}

/**
 * complete syntax names covering auto, off, builtin lexers, and loaded grammars.
 *
 * @param context shared completion state and prefix.
 * @param spec matching option specification.
 * @return success on success, or an OOM error.
 */
static ExecStatus complete_syntax(
    const ExCompleteCtx* context,
    [[maybe_unused]] const ExOptionSpec* spec
) {
    ByteSlice extras[] = { SLICE_LIT("auto"), SLICE_LIT("off") };
    for (u32 index = 0; index < 2U; index += 1U) {
        if (slice_starts_with(extras[index], context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, extras[index]));
        }
    }
    u32 count = lexer_selectable_count();
    for (u32 index = 0; index < count; index += 1U) {
        ByteSlice name = lexer_name(lexer_selectable(index));
        if (slice_starts_with(name, context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, name));
        }
    }
    return ex_complete_langs(context, true);
}

#define BOOL_SPEC(opt_name, neg_name, opt_field, opt_flags) \
    { \
        .name = (opt_name), \
        .negated = (neg_name), \
        .kind = EX_OPT_BOOL, \
        .flags = (opt_flags), \
        .field_id = (opt_field), \
        .values = BOOL_VALUES, \
        .value_count = 2U, \
        .set = set_bool, \
        .complete = complete_static, \
    }

#define UINT_SPEC(opt_name, opt_field, lo, hi, err, opt_flags) \
    { \
        .name = (opt_name), \
        .kind = EX_OPT_UINT, \
        .flags = (opt_flags), \
        .field_id = (opt_field), \
        .min_value = (lo), \
        .max_value = (hi), \
        .error_msg = (err), \
        .set = set_uint, \
    }

static const ExOptionSpec OPTION_SPECS[] = {
    BOOL_SPEC("auto_completion", "noauto_completion", EX_BOOL_AUTO_COMPLETION, EX_OPT_LAYOUT),
    BOOL_SPEC("auto_pairs", "noauto_pairs", EX_BOOL_AUTO_PAIRS, EX_OPT_LAYOUT),
    {
        .name = "bom",
        .negated = "nobom",
        .kind = EX_OPT_CUSTOM,
        .flags = EX_OPT_NO_VALUE_COMP | EX_OPT_NEGATED_VALUE,
        .set = set_bom,
    },
    BOOL_SPEC("clipboard", "noclipboard", EX_BOOL_CLIPBOARD, 0U),
    BOOL_SPEC("clock", "noclock", EX_BOOL_CLOCK, EX_OPT_LAYOUT),
    UINT_SPEC(
        "completion_delay",
        EX_UINT_COMP_DELAY,
        0U,
        EX_COMPLETION_DELAY_MAX,
        "completion_delay must be between 0 and 5000 milliseconds",
        0U
    ),
    UINT_SPEC(
        "completion_min_chars",
        EX_UINT_COMP_MIN,
        0U,
        EX_COMPLETION_MIN_MAX,
        "completion_min_chars must be between 0 and 32",
        0U
    ),
    BOOL_SPEC("cursorline", "nocursorline", EX_BOOL_CURSORLINE, EX_OPT_LAYOUT),
    BOOL_SPEC("expandtab", "noexpandtab", EX_BOOL_EXPANDTAB, EX_OPT_LAYOUT | EX_OPT_CLEAR_INDENT),
    {
        .name = "fileformat",
        .alias = "ff",
        .kind = EX_OPT_ENUM,
        .error_msg = "fileformat must be unix or dos",
        .values = FILEFORMAT_VALUES,
        .value_count = 2U,
        .set = set_fileformat,
        .complete = complete_static,
    },
    UINT_SPEC(
        "filter_jobs",
        EX_UINT_FILTER_JOBS,
        1U,
        FILTER_JOBS_MAX,
        "filter_jobs must be between 1 and 128",
        0U
    ),
    {
        .name = "git_sign_baseline",
        .kind = EX_OPT_ENUM,
        .flags = EX_OPT_NO_VALUE_COMP,
        .missing_msg = "git_sign_baseline requires index or head",
        .error_msg = "git_sign_baseline must be index or head",
        .values = BASELINE_VALUES,
        .value_count = 2U,
        .set = set_baseline,
    },
    BOOL_SPEC("git_signs", "nogit_signs", EX_BOOL_GIT_SIGNS, EX_OPT_LAYOUT),
    BOOL_SPEC("first_run_hint", "nofirst_run_hint", EX_BOOL_FIRST_RUN_HINT, 0U),
    BOOL_SPEC("icons", "noicons", EX_BOOL_ICONS, EX_OPT_LAYOUT),
    BOOL_SPEC("indent_guides", "noindent_guides", EX_BOOL_INDENT_GUIDES, EX_OPT_LAYOUT),
    BOOL_SPEC("inlay_hints", "noinlay_hints", EX_BOOL_INLAY_HINTS, EX_OPT_LAYOUT),
    BOOL_SPEC("mouse", "nomouse", EX_BOOL_MOUSE, EX_OPT_LAYOUT),
    BOOL_SPEC("number", "nonumber", EX_BOOL_NUMBER, EX_OPT_LAYOUT),
    BOOL_SPEC("relativenumber", "norelativenumber", EX_BOOL_RELNUMBER, EX_OPT_LAYOUT),
    BOOL_SPEC("semantic_tokens", "nosemantic_tokens", EX_BOOL_SEMANTIC_TOKENS, EX_OPT_LAYOUT),
    {
        .name = "statusline",
        .kind = EX_OPT_ENUM,
        .error_msg = "statusline must be powerline or plain",
        .values = STATUSLINE_VALUES,
        .value_count = 2U,
        .set = set_statusline,
        .complete = complete_static,
    },
    {
        .name = "syntax",
        .kind = EX_OPT_CUSTOM,
        .set = set_syntax,
        .complete = complete_syntax,
    },
    {
        .name = "tabline",
        .kind = EX_OPT_ENUM,
        .flags = EX_OPT_RELAYOUT,
        .error_msg = "tabline must be always, multiple or never",
        .set = set_tabline,
        .complete = complete_tabline,
    },
    UINT_SPEC(
        "tabstop",
        EX_UINT_TABSTOP,
        EX_TABSTOP_MIN,
        EX_TABSTOP_MAX,
        "tabstop must be between 1 and 32",
        EX_OPT_LAYOUT | EX_OPT_CLEAR_INDENT
    ),
    BOOL_SPEC("tree_follow", "notree_follow", EX_BOOL_TREE_FOLLOW, EX_OPT_LAYOUT),
    BOOL_SPEC(
        "tree_hidden",
        "notree_hidden",
        EX_BOOL_TREE_HIDDEN,
        EX_OPT_LAYOUT | EX_OPT_STALE_TREE
    ),
    UINT_SPEC(
        "tree_width",
        EX_UINT_TREE_WIDTH,
        TREE_WIDTH_MIN,
        TREE_WIDTH_MAX,
        "tree_width must be between 12 and 80",
        EX_OPT_RESIZE
    ),
    {
        .name = "undolimit",
        .kind = EX_OPT_CUSTOM,
        .missing_msg = "undolimit requires a number or unlimited",
        .error_msg = "invalid undolimit",
        .values = UNDO_VALUES,
        .value_count = 1U,
        .set = set_undolimit,
        .complete = complete_static,
    },
    BOOL_SPEC("which_key", "nowhich_key", EX_BOOL_WHICH_KEY, EX_OPT_LAYOUT),
    {
        .name = "width_mode",
        .kind = EX_OPT_ENUM,
        .missing_msg = "width_mode requires unicode or legacy",
        .error_msg = "width_mode must be unicode or legacy",
        .values = WIDTH_MODE_VALUES,
        .value_count = 2U,
        .set = set_width_mode,
        .complete = complete_static,
    },
    BOOL_SPEC("wordwrap", "nowordwrap", EX_BOOL_WORDWRAP, EX_OPT_LAYOUT),
    BOOL_SPEC("wrap", "nowrap", EX_BOOL_WRAP, EX_OPT_LAYOUT | EX_OPT_RESET_SCROLL),
};

static constexpr u32 OPTION_SPEC_COUNT =
    static_cast(u32, sizeof(OPTION_SPECS) / sizeof(OPTION_SPECS[0]));

/**
 * locate the declarative option spec matching name, alias, or negated spelling.
 *
 * @param name option token supplied by the user.
 * @param has_value true when a value argument followed the option name.
 * @param out_negated destination set to true when the negated form matched.
 * @return matching spec pointer, or nullptr when no option matches.
 */
static const ExOptionSpec* find_option(ByteSlice name, bool has_value, bool* out_negated) {
    for (u32 index = 0; index < OPTION_SPEC_COUNT; index += 1U) {
        const ExOptionSpec* spec = &OPTION_SPECS[index];
        if (slice_eq(name, slice_from_cstr(spec->name))) {
            *out_negated = false;
            return spec;
        }
        bool has_alias = spec->alias != nullptr;
        if (has_alias && slice_eq(name, slice_from_cstr(spec->alias))) {
            *out_negated = false;
            return spec;
        }
        bool allow_neg_val = (spec->flags & EX_OPT_NEGATED_VALUE) != 0U;
        if (spec->negated != nullptr && slice_eq(name, slice_from_cstr(spec->negated))) {
            if (!has_value || allow_neg_val) {
                *out_negated = true;
                return spec;
            }
        }
    }
    return nullptr;
}

/**
 * apply one :set option command using the declarative option table.
 *
 * @param workspace active editor workspace.
 * @param args parsed option name and optional value slices.
 * @param arg_count number of entries in args.
 * @return success on success, or a validation or update error.
 */
[[nodiscard]] ExecStatus ex_option_set(Workspace* workspace, const ByteSlice* args, u32 arg_count) {
    if (arg_count < 1U || arg_count > 2U) {
        ws_set_error(workspace, "usage: :set <option> [value]");
        return STATUS_ERR_INVALID;
    }
    bool has_value = arg_count == 2U;
    ByteSlice value = slice_empty();
    if (has_value) {
        value = args[1];
    }
    bool negated = false;
    const ExOptionSpec* spec = find_option(args[0], has_value, &negated);
    if (spec == nullptr) {
        ws_set_error(workspace, "unknown option");
        return STATUS_ERR_INVALID;
    }
    ExOptRequest request = {
        .workspace = workspace,
        .value = value,
        .has_value = has_value,
        .negated = negated,
    };
    ExecStatus status = spec->set(&request, spec);
    if (status != STATUS_OK) {
        return status;
    }
    bool is_syntax_query = spec->set == set_syntax && !has_value;
    if (is_syntax_query || spec->set == set_width_mode) {
        return STATUS_OK;
    }
    WsEvent event = {
        .kind = WS_EVT_OPTIONS_CHANGED,
        .buffer = BUFFER_NULL,
        .view = VIEW_NULL,
        .path = slice_from_cstr(spec->name),
    };
    ws_bus_emit(workspace->bus, &event);
    return STATUS_OK;
}

/**
 * collect sorted :set option names matching the completion prefix.
 *
 * @param context shared completion state and prefix.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_option_complete_name(const ExCompleteCtx* context) {
    for (u32 index = 0; index < OPTION_SPEC_COUNT; index += 1U) {
        const ExOptionSpec* spec = &OPTION_SPECS[index];
        ByteSlice name = slice_from_cstr(spec->name);
        if (slice_starts_with(name, context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, name));
        }
        if (spec->negated != nullptr) {
            ByteSlice neg = slice_from_cstr(spec->negated);
            if (slice_starts_with(neg, context->prefix)) {
                TRY(ex_cand_push(context->list, context->frame, neg));
            }
        }
    }
    ex_sort_slices(context->list->items, context->list->count);
    return STATUS_OK;
}

/**
 * collect valid :set option values matching the completion prefix.
 *
 * @param context shared completion state and prefix.
 * @param option option name whose values are requested.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_option_complete_value(const ExCompleteCtx* context, ByteSlice option) {
    for (u32 index = 0; index < OPTION_SPEC_COUNT; index += 1U) {
        const ExOptionSpec* spec = &OPTION_SPECS[index];
        if (!slice_eq(option, slice_from_cstr(spec->name))) {
            continue;
        }
        if ((spec->flags & EX_OPT_NO_VALUE_COMP) != 0U || spec->complete == nullptr) {
            return STATUS_OK;
        }
        return spec->complete(context, spec);
    }
    return STATUS_OK;
}
