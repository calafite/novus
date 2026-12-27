/*
 * author: Walter Linhares
 * created: 2026-11-04
 * modified: 2026-12-27
 */

#include "editor/ex.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "config/config.h"
#include "config/langconf.h"
#include "editor/feedback.h"
#include "editor/filter.h"
#include "editor/grammar_cmd.h"
#include "editor/grammar_install.h"
#include "editor/keyhelp.h"
#include "editor/keymap.h"
#include "editor/lsp_cmd.h"
#include "editor/msgbuf.h"
#include "editor/picker.h"
#include "editor/search.h"
#include "editor/structural.h"
#include "editor/theme.h"
#include "editor/toggle_comment.h"
#include "editor/tree.h"
#include "editor/workspace.h"
#include "lsp/feature.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"
#include "lsp/host.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "term/grid.h"
#include "term/input.h"
#include "term/layout.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"
#include "ui/ui_options.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t EX_MAX_ARGS = 32;
constexpr uint32_t EX_TABSTOP_MIN = 1;
constexpr uint32_t EX_TABSTOP_MAX = 32;
constexpr uint32_t MAX_SCALAR = 0x10FFFFU;

static const char* const COMMAND_NAMES[] = {
    "?",
    "append-output",
    "b",
    "bd",
    "bdelete",
    "bn",
    "bnext",
    "bp",
    "bprev",
    "buffer",
    "buffers",
    "config-errors",
    "config-reload",
    "e",
    "edit",
    "enew",
    "files",
    "fmt",
    "format",
    "grammar",
    "grammar-install",
    "highlights",
    "insert-output",
    "language",
    "languages",
    "ls",
    "lsp",
    "lsp-info",
    "lsp-restart",
    "lsp-stop",
    "lsp_root",
    "map",
    "messages",
    "only",
    "palette",
    "pipe",
    "q",
    "qa",
    "qall",
    "quit",
    "s",
    "set",
    "sp",
    "split",
    "substitute",
    "theme",
    "toggle-comment",
    "tree",
    "tree-focus",
    "tree-refresh",
    "tree-toggle",
    "unmap",
    "vs",
    "vsplit",
    "w",
    "wa",
    "wall",
    "wq",
    "wqa",
    "write",
    "x",
    "xa",
};

constexpr uint32_t COMMAND_NAME_COUNT =
    (uint32_t)(sizeof(COMMAND_NAMES) / sizeof(COMMAND_NAMES[0]));

static const char* const SET_OPTIONS[] = {
    "auto_completion",
    "auto_pairs",
    "bom",
    "clock",
    "completion_delay",
    "completion_min_chars",
    "cursorline",
    "expandtab",
    "fileformat",
    "filter_jobs",
    "git_sign_baseline",
    "git_signs",
    "icons",
    "indent_guides",
    "inlay_hints",
    "mouse",
    "noauto_completion",
    "noauto_pairs",
    "nobom",
    "noclock",
    "nocursorline",
    "noexpandtab",
    "nogit_signs",
    "noicons",
    "noindent_guides",
    "noinlay_hints",
    "nomouse",
    "nonumber",
    "norelativenumber",
    "nosemantic_tokens",
    "notree_follow",
    "notree_hidden",
    "nowhich_key",
    "nowordwrap",
    "nowrap",
    "number",
    "relativenumber",
    "semantic_tokens",
    "statusline",
    "syntax",
    "tabline",
    "tabstop",
    "tree_follow",
    "tree_hidden",
    "tree_width",
    "undolimit",
    "which_key",
    "width_mode",
    "wordwrap",
    "wrap",
};

typedef enum : uint8_t {
    UIOPT_CURSORLINE = 0,
    UIOPT_INDENT_GUIDES,
    UIOPT_INLAY_HINTS,
    UIOPT_SEMANTIC_TOKENS,
    UIOPT_ICONS,
    UIOPT_CLOCK,
    UIOPT_TREE_HIDDEN,
    UIOPT_TREE_FOLLOW,
    UIOPT_AUTO_PAIRS,
    UIOPT_AUTO_COMPLETION,
    UIOPT_MOUSE,
    UIOPT_WHICH_KEY,
    UIOPT_GIT_SIGNS,
} UiBoolOption;

typedef struct {
    const char* name;
    const char* negated;
    UiBoolOption id;
} UiBoolEntry;

static const UiBoolEntry UI_BOOL_OPTIONS[] = {
    { "cursorline", "nocursorline", UIOPT_CURSORLINE },
    { "indent_guides", "noindent_guides", UIOPT_INDENT_GUIDES },
    { "inlay_hints", "noinlay_hints", UIOPT_INLAY_HINTS },
    { "semantic_tokens", "nosemantic_tokens", UIOPT_SEMANTIC_TOKENS },
    { "icons", "noicons", UIOPT_ICONS },
    { "clock", "noclock", UIOPT_CLOCK },
    { "tree_hidden", "notree_hidden", UIOPT_TREE_HIDDEN },
    { "tree_follow", "notree_follow", UIOPT_TREE_FOLLOW },
    { "auto_pairs", "noauto_pairs", UIOPT_AUTO_PAIRS },
    { "auto_completion", "noauto_completion", UIOPT_AUTO_COMPLETION },
    { "mouse", "nomouse", UIOPT_MOUSE },
    { "which_key", "nowhich_key", UIOPT_WHICH_KEY },
    { "git_signs", "nogit_signs", UIOPT_GIT_SIGNS },
};

static bool* ui_bool_option(WsOptions* options, UiBoolOption id) {
    switch (id) {
    case UIOPT_CURSORLINE:
        return &options->ui.cursorline;
    case UIOPT_INDENT_GUIDES:
        return &options->ui.indent_guides;
    case UIOPT_INLAY_HINTS:
        return &options->ui.inlay_hints;
    case UIOPT_SEMANTIC_TOKENS:
        return &options->ui.semantic_tokens;
    case UIOPT_ICONS:
        return &options->ui.icons;
    case UIOPT_CLOCK:
        return &options->ui.clock;
    case UIOPT_TREE_HIDDEN:
        return &options->ui.tree_hidden;
    case UIOPT_TREE_FOLLOW:
        return &options->ui.tree_follow;
    case UIOPT_AUTO_PAIRS:
        return &options->auto_pairs;
    case UIOPT_AUTO_COMPLETION:
        return &options->auto_completion;
    case UIOPT_MOUSE:
        return &options->ui.mouse;
    case UIOPT_WHICH_KEY:
        return &options->ui.which_key;
    case UIOPT_GIT_SIGNS:
        return &options->ui.git_signs;
    }
    return &options->ui.icons;
}

constexpr uint32_t EX_SYNTAX_MESSAGE_CAP = 32;
constexpr uint32_t COMPLETION_DELAY_MAX_MS = 5000;
constexpr uint32_t COMPLETION_MIN_CHARS_MAX = 32;

constexpr uint32_t SET_OPTION_COUNT = (uint32_t)(sizeof(SET_OPTIONS) / sizeof(SET_OPTIONS[0]));

static bool is_space_byte(uint8_t ch) {
    return ch == ' ' || ch == '\t';
}

static bool parse_u64(ByteSlice text, uint64_t* out) {
    if (text.len == 0) {
        return false;
    }
    uint64_t val = 0;
    for (uint64_t i = 0; i < text.len; i += 1U) {
        uint8_t ch = text.ptr[i];
        if (ch < '0' || ch > '9') {
            return false;
        }
        uint64_t digit = (uint64_t)(ch - '0');
        if (val > (UINT64_MAX - digit) / 10U) {
            return false;
        }
        val = val * 10U + digit;
    }
    *out = val;
    return true;
}

static bool parse_bool_val(ByteSlice text, bool* out) {
    if (slice_eq(text, slice_from_cstr("true")) || slice_eq(text, slice_from_cstr("on"))
        || slice_eq(text, slice_from_cstr("1"))) {
        *out = true;
        return true;
    }
    if (slice_eq(text, slice_from_cstr("false")) || slice_eq(text, slice_from_cstr("off"))
        || slice_eq(text, slice_from_cstr("0"))) {
        *out = false;
        return true;
    }
    return false;
}

static ByteSlice path_basename(ByteSlice path) {
    uint64_t last_slash = UINT64_MAX;
    for (uint64_t i = path.len; i > 0; i -= 1U) {
        if (path.ptr[i - 1U] == '/') {
            last_slash = i - 1U;
            break;
        }
    }
    if (last_slash == UINT64_MAX) {
        return path;
    }
    return slice_drop(path, last_slash + 1U);
}

static bool slice_contains(ByteSlice hay, ByteSlice needle) {
    if (needle.len == 0) {
        return true;
    }
    if (needle.len > hay.len) {
        return false;
    }
    for (uint64_t i = 0; i + needle.len <= hay.len; i += 1U) {
        if (slice_eq(slice_sub(hay, i, i + needle.len), needle)) {
            return true;
        }
    }
    return false;
}

static void report_save_error(Workspace* ws, ExecStatus st) {
    switch (st) {
    case STATUS_OK:
        break;
    case STATUS_ERR_CONFLICT:
        ws_set_error(ws, "file changed on disk: use :w! to overwrite");
        break;
    case STATUS_ERR_INVALID:
        ws_set_error(ws, "no file name");
        break;
    case STATUS_ERR_NOT_FOUND:
        ws_set_error(ws, "save failed: path not found");
        break;
    case STATUS_ERR_OOM:
        ws_set_error(ws, "out of memory");
        break;
    case STATUS_ERR_IO:
    case STATUS_ERR_OVERFLOW:
    case STATUS_ERR_BUSY:
        ws_set_error(ws, "save failed: I/O error");
        break;
    }
}

static ExecStatus check_write_collision(
    Workspace* ws,
    Arena* scratch,
    BufferId cur_id,
    ByteSlice path
) {
    HeapBuf real = { 0 };
    heap_buf_init(&real);
    ExecStatus st = fs_resolve_target_path(scratch, path, &real);
    ByteSlice key = st == STATUS_OK ? slice_from_parts(real.data, real.len) : path;
    BufferId other = ws_buffer_find_path(ws, key);
    heap_buf_destroy(&real);
    if (!buffer_id_is_null(other) && !buffer_id_eq(other, cur_id)) {
        ws_set_error(ws, "file already open in another buffer");
        return STATUS_ERR_CONFLICT;
    }
    return STATUS_OK;
}

static ExecStatus exec_write(
    Workspace* ws,
    Arena* scratch,
    ByteSlice path,
    bool has_path,
    bool bang,
    bool then_quit,
    bool* out_deferred
) {
    *out_deferred = false;
    BufferId cur_id = ws_focused_view_const(ws)->buffer;
    if (!has_path) {
        bool deferred = false;
        ExecStatus fst = config_write(ws, bang, then_quit, &deferred);
        if (fst != STATUS_OK || deferred) {
            *out_deferred = deferred;
            return fst;
        }
    }
    if (has_path) {
        if (path.len == 0) {
            ws_set_error(ws, "no file name");
            return STATUS_ERR_INVALID;
        }
        ExecStatus col_st = check_write_collision(ws, scratch, cur_id, path);
        if (col_st != STATUS_OK) {
            return col_st;
        }
    }
    ExecStatus st = ws_save_buffer(ws, cur_id, scratch, has_path ? path : slice_empty(), bang);
    report_save_error(ws, st);
    if (st == STATUS_OK) {
        feedback_file(ws, cur_id, "written");
    }
    return st;
}

static ExecStatus exec_write_all(Workspace* ws, Arena* scratch, bool bang) {
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const BufferSlot* slot = ws_buffer_const(ws, id);
        if (ws_buffer_dirty(ws, id) && slot->buf.file_path.len > 0) {
            ExecStatus st = ws_save_buffer(ws, id, scratch, slice_empty(), bang);
            if (st != STATUS_OK) {
                report_save_error(ws, st);
                return st;
            }
        }
    }
    ws_set_message(ws, "all saved");
    return STATUS_OK;
}

static ExecStatus exec_quit(Workspace* ws, bool bang) {
    if (ws_view_count(ws) > 1U) {
        return ws_close_view(ws, ws->focus);
    }
    if (!ws_try_quit(ws, bang)) {
        ws_set_error(ws, "unsaved changes: use :q! to quit");
        return STATUS_ERR_BUSY;
    }
    return STATUS_OK;
}

static ExecStatus resolve_buffer_target(
    Workspace* ws,
    Arena* scratch,
    ByteSlice target,
    BufferId* out
) {
    if (target.len == 0) {
        ws_set_error(ws, "buffer not found");
        return STATUS_ERR_NOT_FOUND;
    }
    uint64_t num = 0;
    if (parse_u64(target, &num) && num > 0 && num <= UINT32_MAX) {
        uint32_t raw_id = u32_from_u64(num);
        if (slab_is_live(ws->buffers, raw_id)) {
            *out = (BufferId){ .raw = raw_id };
            return STATUS_OK;
        }
        uint64_t ord = 1;
        for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
             id = ws_buffer_next_id(ws, id)) {
            if (ord == num) {
                *out = id;
                return STATUS_OK;
            }
            ord += 1U;
        }
    }

    HeapBuf real = { 0 };
    heap_buf_init(&real);
    bool have_real = fs_resolve_target_path(scratch, target, &real) == STATUS_OK;
    ByteSlice resolved = have_real ? slice_from_parts(real.data, real.len) : slice_empty();
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const BufferSlot* slot = ws_buffer_const(ws, id);
        ByteSlice fp = slice_from_parts(slot->buf.file_path.data, slot->buf.file_path.len);
        ByteSlice rp = slice_from_parts(slot->real_path.data, slot->real_path.len);
        if ((fp.len > 0 && slice_eq(fp, target)) || (rp.len > 0 && slice_eq(rp, target))
            || (have_real && rp.len > 0 && slice_eq(rp, resolved))) {
            heap_buf_destroy(&real);
            *out = id;
            return STATUS_OK;
        }
    }
    heap_buf_destroy(&real);

    BufferId base_match = BUFFER_NULL;
    uint32_t base_count = 0;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const BufferSlot* slot = ws_buffer_const(ws, id);
        ByteSlice fp = slice_from_parts(slot->buf.file_path.data, slot->buf.file_path.len);
        if (fp.len > 0 && slice_eq(path_basename(fp), target)) {
            base_match = id;
            base_count += 1U;
        }
    }
    if (base_count == 1U) {
        *out = base_match;
        return STATUS_OK;
    }
    if (base_count > 1U) {
        ws_set_error(ws, "ambiguous buffer match");
        return STATUS_ERR_CONFLICT;
    }

    BufferId sub_match = BUFFER_NULL;
    uint32_t sub_count = 0;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const BufferSlot* slot = ws_buffer_const(ws, id);
        ByteSlice fp = slice_from_parts(slot->buf.file_path.data, slot->buf.file_path.len);
        ByteSlice rp = slice_from_parts(slot->real_path.data, slot->real_path.len);
        ByteSlice hay = fp.len > 0 ? fp : rp;
        if (hay.len > 0 && slice_contains(hay, target)) {
            sub_match = id;
            sub_count += 1U;
        }
    }
    if (sub_count == 1U) {
        *out = sub_match;
        return STATUS_OK;
    }
    if (sub_count > 1U) {
        ws_set_error(ws, "ambiguous buffer match");
        return STATUS_ERR_CONFLICT;
    }
    ws_set_error(ws, "buffer not found");
    return STATUS_ERR_NOT_FOUND;
}

static void apply_layout_to_views(Workspace* ws, bool reset_scroll) {
    for (ViewId id = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_view_next_id(ws, id)) {
        View* view = ws_view(ws, id);
        view->cfg = ws_buffer_layout(ws, ws_buffer_const(ws, view->buffer));
        if (reset_scroll) {
            view->anchor.top_visual_row = 0;
            view->anchor.horiz_col = 0;
        }
        layout_cache_invalidate_all(&view->cache);
    }
}

static ExecStatus exec_set_bool(
    Workspace* ws,
    ByteSlice val,
    bool has_val,
    bool forced_val,
    bool* target_opt,
    bool affects_layout,
    bool reset_scroll
) {
    bool v = forced_val;
    if (has_val && !parse_bool_val(val, &v)) {
        ws_set_error(ws, "invalid boolean value");
        return STATUS_ERR_INVALID;
    }
    *target_opt = v;
    if (affects_layout) {
        apply_layout_to_views(ws, reset_scroll);
    }
    return STATUS_OK;
}

static ExecStatus exec_set_syntax(Workspace* ws, ByteSlice val, bool has_val) {
    BufferSlot* slot = ws_focused_buffer(ws);
    if (!has_val) {
        uint8_t msg[EX_SYNTAX_MESSAGE_CAP];
        ByteSlice label = slice_from_cstr("syntax: ");
        ByteSlice name = lexer_name(slot->syntax.kind);
        if (gparse_active(&slot->gparse)) {
            name = grammar_name(&ws->grammars, slot->gparse.lang);
        }
        name = slice_take(name, EX_SYNTAX_MESSAGE_CAP - label.len);
        core_memcpy(msg, label.ptr, label.len);
        core_memcpy(msg + label.len, name.ptr, name.len);
        ws_set_message_bytes(ws, slice_from_parts(msg, label.len + name.len));
        return STATUS_OK;
    }
    LexerKind kind = LEXER_PLAIN;
    GrammarId lang = grammar_find(&ws->grammars, val);
    if (!grammar_id_is_null(lang) && !grammar_lang(&ws->grammars, lang)->loaded) {
        lang = GRAMMAR_NULL;
    }
    if (!grammar_id_is_null(lang)) {
        slot->syntax_overridden = true;
    } else if (slice_eq(val, slice_from_cstr("auto"))) {
        slot->syntax_overridden = false;
        return ws_redetect_syntax(ws);
    } else if (slice_eq(val, slice_from_cstr("off"))) {
        slot->syntax_overridden = true;
    } else if (lexer_from_name(val, &kind)) {
        slot->syntax_overridden = true;
    } else {
        ws_set_error(ws, "unknown syntax");
        return STATUS_ERR_INVALID;
    }
    ExecStatus st = ws_set_buffer_language(ws, slot, lang, kind);
    if (st == STATUS_OK) {
        st = lsp_sync_buffer(ws, ws_focused_view_const(ws)->buffer);
    }
    return st;
}

/*
 * applies one option from the command line. values are validated before updating workspace
 * state, and invalid names or values leave the prior setting unchanged.
 */
static ExecStatus exec_set(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    if (argc < 1U || argc > 2U) {
        ws_set_error(ws, "usage: :set <option> [value]");
        return STATUS_ERR_INVALID;
    }
    ByteSlice opt = args[0];
    bool has_val = argc == 2U;
    ByteSlice val = has_val ? args[1] : slice_empty();

    if (slice_eq(opt, slice_from_cstr("tabstop"))) {
        uint64_t n = 0;
        if (!has_val || !parse_u64(val, &n) || n < EX_TABSTOP_MIN || n > EX_TABSTOP_MAX) {
            ws_set_error(ws, "tabstop must be between 1 and 32");
            return STATUS_ERR_INVALID;
        }
        ws->options.layout.tabstop = u8_from_u64(n);
        ws_focused_buffer(ws)->indent = (LangIndent){ 0 };
        apply_layout_to_views(ws, false);
        return STATUS_OK;
    }
    if (slice_eq(opt, slice_from_cstr("fileformat")) || slice_eq(opt, slice_from_cstr("ff"))) {
        bool dos = slice_eq(val, slice_from_cstr("dos"));
        if (!has_val || (!dos && !slice_eq(val, slice_from_cstr("unix")))) {
            ws_set_error(ws, "fileformat must be unix or dos");
            return STATUS_ERR_INVALID;
        }
        buffer_set_crlf(&ws_focused_buffer(ws)->buf, dos);
        return STATUS_OK;
    }
    if (slice_eq(opt, slice_from_cstr("bom")) || slice_eq(opt, slice_from_cstr("nobom"))) {
        bool on = slice_eq(opt, slice_from_cstr("bom"));
        if (has_val && !parse_bool_val(val, &on)) {
            ws_set_error(ws, "invalid boolean value");
            return STATUS_ERR_INVALID;
        }
        buffer_set_bom(&ws_focused_buffer(ws)->buf, on);
        return STATUS_OK;
    }
    if (slice_eq(opt, slice_from_cstr("expandtab"))
        || (slice_eq(opt, slice_from_cstr("noexpandtab")) && !has_val)) {
        bool negated = slice_eq(opt, slice_from_cstr("noexpandtab"));
        ExecStatus st =
            exec_set_bool(ws, val, has_val, !negated, &ws->options.expandtab, false, false);
        if (st == STATUS_OK) {
            ws_focused_buffer(ws)->indent = (LangIndent){ 0 };
            apply_layout_to_views(ws, false);
        }
        return st;
    }
    if (slice_eq(opt, slice_from_cstr("wrap"))) {
        return exec_set_bool(ws, val, has_val, true, &ws->options.layout.wrap, true, true);
    }
    if (slice_eq(opt, slice_from_cstr("nowrap")) && !has_val) {
        return exec_set_bool(ws, val, false, false, &ws->options.layout.wrap, true, true);
    }
    if (slice_eq(opt, slice_from_cstr("wordwrap"))) {
        return exec_set_bool(ws, val, has_val, true, &ws->options.layout.wordwrap, true, false);
    }
    if (slice_eq(opt, slice_from_cstr("nowordwrap")) && !has_val) {
        return exec_set_bool(ws, val, false, false, &ws->options.layout.wordwrap, true, false);
    }
    if (slice_eq(opt, slice_from_cstr("number"))) {
        return exec_set_bool(
            ws, val, has_val, true, &ws->options.layout.show_line_numbers, true, false
        );
    }
    if (slice_eq(opt, slice_from_cstr("nonumber")) && !has_val) {
        return exec_set_bool(
            ws, val, false, false, &ws->options.layout.show_line_numbers, true, false
        );
    }
    if (slice_eq(opt, slice_from_cstr("relativenumber"))) {
        return exec_set_bool(
            ws, val, has_val, true, &ws->options.layout.relative_line_numbers, true, false
        );
    }
    if (slice_eq(opt, slice_from_cstr("norelativenumber")) && !has_val) {
        return exec_set_bool(
            ws, val, false, false, &ws->options.layout.relative_line_numbers, true, false
        );
    }
    if (slice_eq(opt, slice_from_cstr("git_sign_baseline"))) {
        if (!has_val) {
            ws_set_error(ws, "git_sign_baseline requires index or head");
            return STATUS_ERR_INVALID;
        }
        if (slice_eq(val, slice_from_cstr("index"))) {
            ws->options.ui.git_sign_baseline = GIT_SIGN_BASELINE_INDEX;
            return STATUS_OK;
        }
        if (slice_eq(val, slice_from_cstr("head"))) {
            ws->options.ui.git_sign_baseline = GIT_SIGN_BASELINE_HEAD;
            return STATUS_OK;
        }
        ws_set_error(ws, "git_sign_baseline must be index or head");
        return STATUS_ERR_INVALID;
    }
    if (slice_eq(opt, slice_from_cstr("width_mode"))) {
        if (!has_val) {
            ws_set_error(ws, "width_mode requires unicode or legacy");
            return STATUS_ERR_INVALID;
        }
        if (slice_eq(val, slice_from_cstr("unicode"))) {
            ws_override_width_mode(ws, WIDTH_MODE_UNICODE);
            return STATUS_OK;
        }
        if (slice_eq(val, slice_from_cstr("legacy"))) {
            ws_override_width_mode(ws, WIDTH_MODE_LEGACY);
            return STATUS_OK;
        }
        ws_set_error(ws, "width_mode must be unicode or legacy");
        return STATUS_ERR_INVALID;
    }
    if (slice_eq(opt, slice_from_cstr("syntax"))) {
        return exec_set_syntax(ws, val, has_val);
    }
    if (slice_eq(opt, slice_from_cstr("filter_jobs"))) {
        uint64_t n = 0;
        if (!has_val || !parse_u64(val, &n) || n < 1U || n > FILTER_JOBS_MAX) {
            ws_set_error(ws, "filter_jobs must be between 1 and 128");
            return STATUS_ERR_INVALID;
        }
        ws->options.filter_jobs = u32_from_u64(n);
        return STATUS_OK;
    }
    if (slice_eq(opt, slice_from_cstr("undolimit"))) {
        if (!has_val) {
            ws_set_error(ws, "undolimit requires a number or unlimited");
            return STATUS_ERR_INVALID;
        }
        uint32_t limit = UNDO_LIMIT_UNLIMITED;
        if (!slice_eq(val, slice_from_cstr("unlimited"))) {
            uint64_t n = 0;
            if (!parse_u64(val, &n) || n >= UNDO_LIMIT_UNLIMITED) {
                ws_set_error(ws, "invalid undolimit");
                return STATUS_ERR_INVALID;
            }
            if (n > 0) {
                limit = u32_from_u64(n);
            }
        }
        ws->options.undo_limit = limit;
        for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
             id = ws_buffer_next_id(ws, id)) {
            ExecStatus st = buffer_set_undo_limit(&ws_buffer(ws, id)->buf, limit);
            if (st != STATUS_OK) {
                ws_set_error(ws, "failed to update undolimit");
                return st;
            }
        }
        return STATUS_OK;
    }
    for (uint32_t i = 0; i < sizeof(UI_BOOL_OPTIONS) / sizeof(UI_BOOL_OPTIONS[0]); i += 1U) {
        const UiBoolEntry* entry = &UI_BOOL_OPTIONS[i];
        bool positive = slice_eq(opt, slice_from_cstr(entry->name));
        bool negative = slice_eq(opt, slice_from_cstr(entry->negated)) && !has_val;
        if (positive || negative) {
            ExecStatus bool_st = exec_set_bool(
                ws, val, has_val, positive, ui_bool_option(&ws->options, entry->id), true, false
            );
            ws->tree.stale = ws->tree.stale || entry->id == UIOPT_TREE_HIDDEN;
            return bool_st;
        }
    }
    if (slice_eq(opt, slice_from_cstr("completion_delay"))) {
        uint64_t n = 0;
        if (!has_val || !parse_u64(val, &n) || n > COMPLETION_DELAY_MAX_MS) {
            ws_set_error(ws, "completion_delay must be between 0 and 5000 milliseconds");
            return STATUS_ERR_INVALID;
        }
        ws->options.completion_delay_ms = u32_from_u64(n);
        return STATUS_OK;
    }
    if (slice_eq(opt, slice_from_cstr("completion_min_chars"))) {
        uint64_t n = 0;
        if (!has_val || !parse_u64(val, &n) || n > COMPLETION_MIN_CHARS_MAX) {
            ws_set_error(ws, "completion_min_chars must be between 0 and 32");
            return STATUS_ERR_INVALID;
        }
        ws->options.completion_min_chars = u32_from_u64(n);
        return STATUS_OK;
    }
    if (slice_eq(opt, slice_from_cstr("tree_width"))) {
        uint64_t n = 0;
        if (!has_val || !parse_u64(val, &n) || n < TREE_WIDTH_MIN || n > TREE_WIDTH_MAX) {
            ws_set_error(ws, "tree_width must be between 12 and 80");
            return STATUS_ERR_INVALID;
        }
        ws->options.ui.tree_width = u16_from_u64(n);
        ws_resize(ws, ws->rows, ws->cols);
        return STATUS_OK;
    }
    if (slice_eq(opt, slice_from_cstr("tabline"))) {
        TablineMode mode = TABLINE_MULTIPLE;
        if (!has_val || !tabline_mode_from_name(val, &mode)) {
            ws_set_error(ws, "tabline must be always, multiple or never");
            return STATUS_ERR_INVALID;
        }
        ws->options.ui.tabline = mode;
        ws_relayout(ws);
        return STATUS_OK;
    }
    if (slice_eq(opt, slice_from_cstr("statusline"))) {
        bool powerline = slice_eq(val, slice_from_cstr("powerline"));
        if (!has_val || (!powerline && !slice_eq(val, slice_from_cstr("plain")))) {
            ws_set_error(ws, "statusline must be powerline or plain");
            return STATUS_ERR_INVALID;
        }
        ws->options.ui.powerline = powerline;
        return STATUS_OK;
    }
    ws_set_error(ws, "unknown option");
    return STATUS_ERR_INVALID;
}

static ExecStatus exec_map(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    if (argc != 3U) {
        ws_set_error(ws, "usage: :map <mode> <lhs> <rhs>");
        return STATUS_ERR_INVALID;
    }
    KeymapId base_map = KEYMAP_NORMAL;
    if (!keymap_id_from_name(args[0], &base_map)) {
        ws_set_error(ws, "unknown keymap mode");
        return STATUS_ERR_INVALID;
    }
    KeymapId target_map = KEYMAP_NORMAL;
    KeyChord chord = { 0 };
    if (!keymap_parse_lhs(base_map, args[1], &target_map, &chord)) {
        ws_set_error(ws, "invalid key binding");
        return STATUS_ERR_INVALID;
    }
    if (args[2].len > 0 && args[2].ptr[0] == ':') {
        return keymap_bind_command(&ws->keymap, target_map, chord, args[2]);
    }
    Action act = ACT_NONE;
    if (!keymap_action_from_name(args[2], &act)) {
        ws_set_error(ws, "unknown action");
        return STATUS_ERR_INVALID;
    }
    return keymap_bind(&ws->keymap, target_map, chord, act);
}

static ExecStatus exec_unmap(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    if (argc != 2U) {
        ws_set_error(ws, "usage: :unmap <mode> <lhs>");
        return STATUS_ERR_INVALID;
    }
    KeymapId base_map = KEYMAP_NORMAL;
    if (!keymap_id_from_name(args[0], &base_map)) {
        ws_set_error(ws, "unknown keymap mode");
        return STATUS_ERR_INVALID;
    }
    KeymapId target_map = KEYMAP_NORMAL;
    KeyChord chord = { 0 };
    if (!keymap_parse_lhs(base_map, args[1], &target_map, &chord)) {
        ws_set_error(ws, "invalid key binding");
        return STATUS_ERR_INVALID;
    }
    if (!keymap_unbind(&ws->keymap, target_map, chord)) {
        ws_set_error(ws, "mapping not found");
        return STATUS_ERR_NOT_FOUND;
    }
    return STATUS_OK;
}

static ExecStatus exec_palette(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    if (argc < 1U || argc > 2U) {
        ws_set_error(ws, "usage: :palette <slot> <color> or :palette <preset>");
        return STATUS_ERR_INVALID;
    }
    if (argc == 1U) {
        Theme t = { 0 };
        if (!theme_preset(args[0], &t)) {
            ws_set_error(ws, "unknown theme preset");
            return STATUS_ERR_INVALID;
        }
        ws->theme = t;
        return STATUS_OK;
    }
    CellColor color = color_default();
    if (!theme_parse_color(args[1], &color)) {
        ws_set_error(ws, "invalid color (expected #RRGGBB or default)");
        return STATUS_ERR_INVALID;
    }
    if (!theme_set_slot(&ws->theme, args[0], color)) {
        ws_set_error(ws, "unknown palette slot");
        return STATUS_ERR_INVALID;
    }
    return STATUS_OK;
}

static ExecStatus exec_theme(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    if (argc != 1U) {
        ws_set_error(ws, "usage: :theme <preset>");
        return STATUS_ERR_INVALID;
    }
    Theme t = { 0 };
    if (!theme_preset(args[0], &t)) {
        ws_set_error(ws, "unknown theme");
        return STATUS_ERR_INVALID;
    }
    ws->theme = t;
    return STATUS_OK;
}

static void report_opened(Workspace* ws, BufferId id) {
    if (ws_buffer_const(ws, id)->buf.has_disk_stat) {
        feedback_file(ws, id, "opened");
        return;
    }
    MsgBuf msg = { 0 };
    const Buffer* buf = &ws_buffer_const(ws, id)->buf;
    msgbuf_append(&msg, slice_from_cstr("\""));
    msgbuf_append(&msg, slice_from_parts(buf->file_path.data, buf->file_path.len));
    msgbuf_append(&msg, slice_from_cstr("\" [New]"));
    msgbuf_publish(ws, &msg);
}

static ExecStatus exec_messages(Workspace* ws) {
    if (ws->msg_history_count == 0) {
        ws_set_message(ws, "no messages");
        return STATUS_OK;
    }
    HeapBuf text = { 0 };
    heap_buf_init(&text);
    ExecStatus st = STATUS_OK;
    for (uint32_t i = 0; st == STATUS_OK && i < ws->msg_history_count; i += 1U) {
        uint32_t idx = (ws->msg_history_head + i) % EDITOR_MSG_HISTORY_CAP;
        const MsgHistoryEntry* entry = &ws->msg_history[idx];
        if (entry->is_error) {
            st = heap_buf_append(&text, "error: ", 7U);
        }
        if (st == STATUS_OK && entry->len > 0) {
            st = heap_buf_append(&text, entry->text, entry->len);
        }
        if (st == STATUS_OK) {
            st = heap_buf_append(&text, "\n", 1U);
        }
    }
    BufferId id = ws->messages_buffer;
    if (st == STATUS_OK && (buffer_id_is_null(id) || !slab_is_live(ws->buffers, id.raw))) {
        st = ws_new_scratch(ws, &id);
        if (st == STATUS_OK) {
            ws->messages_buffer = id;
        }
    }
    if (st == STATUS_OK) {
        BufferSlot* slot = ws_buffer(ws, id);
        uint64_t old_len = buffer_total_bytes(&slot->buf);
        st = buffer_apply_edit(
            &slot->buf, 0, old_len, slice_from_parts(text.data, text.len), slice_empty(),
            slice_empty(), nullptr
        );
        if (st == STATUS_OK) {
            slot->buf.saved_undo_id = undo_tree_current(slot->buf.undo);
        }
    }
    heap_buf_destroy(&text);
    if (st == STATUS_OK) {
        for (ViewId v = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(v);
             v = ws_view_next_id(ws, v)) {
            if (!view_id_eq(v, ws->focus) && buffer_id_eq(ws_view_const(ws, v)->buffer, id)) {
                st = ws_set_view_buffer(ws, v, id);
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
        st = ws_show_opened_buffer(ws, ws->focus, id);
    }
    return st;
}

/*
 * purpose: execute one parsed ex command in the active workspace.
 * invariants: command arguments remain borrowed from the command frame.
 * algorithm: match the command name to a handler, validate usage, and return its status.
 * params: ws and scratch own command state; cmd, bang, args, and argc describe the parsed input.
 * returns: the selected handler status or a recoverable invalid-command status.
 */
static ExecStatus dispatch_command(
    Workspace* ws,
    Arena* scratch,
    ByteSlice cmd,
    bool bang,
    const ByteSlice* args,
    uint32_t argc
) {
    if (slice_eq(cmd, slice_from_cstr("e")) || slice_eq(cmd, slice_from_cstr("edit"))) {
        if (argc > 1U) {
            ws_set_error(ws, "usage: :e[!] [path]");
            return STATUS_ERR_INVALID;
        }
        if (argc == 0) {
            BufferId cur_id = ws_focused_view_const(ws)->buffer;
            ExecStatus st = ws_reload_buffer(ws, cur_id, scratch, bang);
            if (st == STATUS_ERR_INVALID) {
                ws_set_error(ws, "no file name");
            } else if (st == STATUS_ERR_BUSY) {
                ws_set_error(ws, "unsaved changes: use :e! to reload");
            } else if (st == STATUS_ERR_NOT_FOUND) {
                ws_set_error(ws, "file not found");
            } else if (st != STATUS_OK) {
                ws_set_error(ws, "reload failed");
            } else {
                feedback_file(ws, cur_id, "reloaded");
            }
            return st;
        }
        if (args[0].len == 0) {
            ws_set_error(ws, "invalid file name");
            return STATUS_ERR_INVALID;
        }
        BufferId id = BUFFER_NULL;
        ExecStatus st = ws_open_file(ws, scratch, args[0], &id);
        if (st != STATUS_OK) {
            ws_set_error(ws, st == STATUS_ERR_INVALID ? "not a regular file" : "open failed");
            return st;
        }
        st = ws_show_opened_buffer(ws, ws->focus, id);
        if (st == STATUS_OK && ws->message_len == 0) {
            report_opened(ws, id);
        }
        return st;
    }

    if (slice_eq(cmd, slice_from_cstr("messages"))) {
        if (bang || argc != 0) {
            ws_set_error(ws, "usage: :messages");
            return STATUS_ERR_INVALID;
        }
        return exec_messages(ws);
    }

    if (slice_eq(cmd, slice_from_cstr("?"))) {
        if (bang || argc != 0) {
            ws_set_error(ws, "usage: :?");
            return STATUS_ERR_INVALID;
        }
        return keyhelp_open(ws);
    }

    if (slice_eq(cmd, slice_from_cstr("language"))) {
        return gcmd_language(ws, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("languages"))) {
        if (bang || argc != 0U) {
            ws_set_error(ws, "usage: :languages");
            return STATUS_ERR_INVALID;
        }
        return gcmd_languages(ws);
    }

    if (slice_eq(cmd, slice_from_cstr("grammar"))) {
        return gcmd_grammar(ws, scratch, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("grammar-install"))) {
        if (bang) {
            ws_set_error(ws, "usage: :grammar-install [lang]");
            return STATUS_ERR_INVALID;
        }
        return ginst_command(ws, scratch, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("highlights"))) {
        return gcmd_highlights(ws, scratch, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("lsp"))) {
        return lcmd_lsp(ws, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("lsp_root"))) {
        return lcmd_lsp_root(ws, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("lsp-restart"))) {
        return lcmd_restart(ws, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("lsp-stop"))) {
        return lcmd_stop(ws, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("toggle-comment"))) {
        if (bang || argc != 0U) {
            ws_set_error(ws, "usage: :toggle-comment");
            return STATUS_ERR_INVALID;
        }
        return toggle_comment(ws);
    }

    if (slice_eq(cmd, slice_from_cstr("format")) || slice_eq(cmd, slice_from_cstr("fmt"))) {
        return config_format(ws);
    }

    if (slice_eq(cmd, slice_from_cstr("config-reload"))) {
        if (bang || argc != 0) {
            ws_set_error(ws, "usage: :config-reload");
            return STATUS_ERR_INVALID;
        }
        return config_reload(ws, scratch);
    }

    if (slice_eq(cmd, slice_from_cstr("config-errors"))) {
        if (bang || argc != 0) {
            ws_set_error(ws, "usage: :config-errors");
            return STATUS_ERR_INVALID;
        }
        return config_show_errors(ws, scratch);
    }
    if (slice_eq(cmd, slice_from_cstr("lsp-info"))) {
        return lcmd_info(ws, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("enew"))) {
        if (bang || argc != 0) {
            ws_set_error(ws, "usage: :enew");
            return STATUS_ERR_INVALID;
        }
        BufferId id = BUFFER_NULL;
        ExecStatus st = ws_new_scratch(ws, &id);
        if (st != STATUS_OK) {
            return st;
        }
        return ws_set_view_buffer(ws, ws->focus, id);
    }

    if (slice_eq(cmd, slice_from_cstr("w")) || slice_eq(cmd, slice_from_cstr("write"))) {
        if (argc > 1U) {
            ws_set_error(ws, "usage: :w[!] [path]");
            return STATUS_ERR_INVALID;
        }
        bool deferred = false;
        return exec_write(
            ws, scratch, argc == 1U ? args[0] : slice_empty(), argc == 1U, bang, false, &deferred
        );
    }

    if (slice_eq(cmd, slice_from_cstr("wa")) || slice_eq(cmd, slice_from_cstr("wall"))) {
        if (argc != 0) {
            ws_set_error(ws, "usage: :wa[!]");
            return STATUS_ERR_INVALID;
        }
        return exec_write_all(ws, scratch, bang);
    }

    if (slice_eq(cmd, slice_from_cstr("q")) || slice_eq(cmd, slice_from_cstr("quit"))) {
        if (argc != 0) {
            ws_set_error(ws, "usage: :q[!]");
            return STATUS_ERR_INVALID;
        }
        return exec_quit(ws, bang);
    }

    if (slice_eq(cmd, slice_from_cstr("qa")) || slice_eq(cmd, slice_from_cstr("qall"))) {
        if (argc != 0) {
            ws_set_error(ws, "usage: :qa[!]");
            return STATUS_ERR_INVALID;
        }
        if (!ws_try_quit(ws, bang)) {
            ws_set_error(ws, "unsaved changes: use :qa! to quit");
            return STATUS_ERR_BUSY;
        }
        return STATUS_OK;
    }

    if (slice_eq(cmd, slice_from_cstr("wq")) || slice_eq(cmd, slice_from_cstr("x"))) {
        if (argc > 1U) {
            ws_set_error(ws, "usage: :wq[!] [path]");
            return STATUS_ERR_INVALID;
        }
        bool deferred = false;
        ExecStatus st = exec_write(
            ws, scratch, argc == 1U ? args[0] : slice_empty(), argc == 1U, bang, true, &deferred
        );
        if (st != STATUS_OK || deferred) {
            return st;
        }
        return exec_quit(ws, bang);
    }

    if (slice_eq(cmd, slice_from_cstr("wqa")) || slice_eq(cmd, slice_from_cstr("xa"))) {
        if (argc != 0) {
            ws_set_error(ws, "usage: :wqa[!]");
            return STATUS_ERR_INVALID;
        }
        ExecStatus st = exec_write_all(ws, scratch, bang);
        if (st != STATUS_OK) {
            return st;
        }
        if (!ws_try_quit(ws, bang)) {
            ws_set_error(ws, "unsaved changes: use :wqa! to quit");
            return STATUS_ERR_BUSY;
        }
        return STATUS_OK;
    }

    if (slice_eq(cmd, slice_from_cstr("b")) || slice_eq(cmd, slice_from_cstr("buffer"))) {
        if (bang || argc > 1U) {
            ws_set_error(ws, "usage: :b [target]");
            return STATUS_ERR_INVALID;
        }
        if (argc == 0) {
            return STATUS_OK;
        }
        BufferId target = BUFFER_NULL;
        ExecStatus st = resolve_buffer_target(ws, scratch, args[0], &target);
        if (st != STATUS_OK) {
            return st;
        }
        return ws_set_view_buffer(ws, ws->focus, target);
    }

    if (slice_eq(cmd, slice_from_cstr("bn")) || slice_eq(cmd, slice_from_cstr("bnext"))) {
        if (bang || argc != 0) {
            ws_set_error(ws, "usage: :bn");
            return STATUS_ERR_INVALID;
        }
        BufferId cur = ws_focused_view_const(ws)->buffer;
        return ws_set_view_buffer(ws, ws->focus, ws_buffer_cycle(ws, cur, true));
    }

    if (slice_eq(cmd, slice_from_cstr("bp")) || slice_eq(cmd, slice_from_cstr("bprev"))) {
        if (bang || argc != 0) {
            ws_set_error(ws, "usage: :bp");
            return STATUS_ERR_INVALID;
        }
        BufferId cur = ws_focused_view_const(ws)->buffer;
        return ws_set_view_buffer(ws, ws->focus, ws_buffer_cycle(ws, cur, false));
    }

    if (slice_eq(cmd, slice_from_cstr("bd")) || slice_eq(cmd, slice_from_cstr("bdelete"))) {
        if (argc > 1U) {
            ws_set_error(ws, "usage: :bd[!] [target]");
            return STATUS_ERR_INVALID;
        }
        BufferId target = ws_focused_view_const(ws)->buffer;
        if (argc == 1U) {
            ExecStatus rst = resolve_buffer_target(ws, scratch, args[0], &target);
            if (rst != STATUS_OK) {
                return rst;
            }
        }
        ExecStatus st = ws_close_buffer(ws, target, bang);
        if (st == STATUS_ERR_BUSY) {
            ws_set_error(ws, "unsaved changes: use :bd! to force");
        }
        return st;
    }

    if (slice_eq(cmd, slice_from_cstr("vs")) || slice_eq(cmd, slice_from_cstr("vsplit"))
        || slice_eq(cmd, slice_from_cstr("sp")) || slice_eq(cmd, slice_from_cstr("split"))) {
        if (bang || argc > 1U) {
            ws_set_error(ws, "usage: :vs [path] / :sp [path]");
            return STATUS_ERR_INVALID;
        }
        bool vsplit =
            slice_eq(cmd, slice_from_cstr("vs")) || slice_eq(cmd, slice_from_cstr("vsplit"));
        BufferId target = BUFFER_NULL;
        if (argc == 1U) {
            if (args[0].len == 0) {
                ws_set_error(ws, "invalid file name");
                return STATUS_ERR_INVALID;
            }
            ExecStatus st = ws_open_file(ws, scratch, args[0], &target);
            if (st != STATUS_OK) {
                ws_set_error(ws, st == STATUS_ERR_INVALID ? "not a regular file" : "open failed");
                return st;
            }
        }
        return ws_split(ws, ws->focus, vsplit ? SPLIT_VERTICAL : SPLIT_HORIZONTAL, target, nullptr);
    }

    if (slice_eq(cmd, slice_from_cstr("only"))) {
        if (bang || argc != 0) {
            ws_set_error(ws, "usage: :only");
            return STATUS_ERR_INVALID;
        }
        return ws_only(ws, ws->focus);
    }

    if (slice_eq(cmd, slice_from_cstr("set"))) {
        if (bang) {
            ws_set_error(ws, "usage: :set <option> [value]");
            return STATUS_ERR_INVALID;
        }
        return exec_set(ws, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("map"))) {
        if (bang) {
            ws_set_error(ws, "usage: :map <mode> <lhs> <rhs>");
            return STATUS_ERR_INVALID;
        }
        return exec_map(ws, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("unmap"))) {
        if (bang) {
            ws_set_error(ws, "usage: :unmap <mode> <lhs>");
            return STATUS_ERR_INVALID;
        }
        return exec_unmap(ws, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("palette"))) {
        if (bang) {
            ws_set_error(ws, "usage: :palette <slot> <color> or :palette <preset>");
            return STATUS_ERR_INVALID;
        }
        return exec_palette(ws, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("theme"))) {
        if (bang) {
            ws_set_error(ws, "usage: :theme <preset>");
            return STATUS_ERR_INVALID;
        }
        return exec_theme(ws, args, argc);
    }

    if (tree_is_command(cmd)) {
        if (bang) {
            ws_set_error(ws, "usage: :tree [dir], :tree-toggle, :tree-focus, :tree-refresh");
            return STATUS_ERR_INVALID;
        }
        return tree_command(ws, scratch, cmd, args, argc);
    }

    if (slice_eq(cmd, slice_from_cstr("files"))) {
        if (bang || argc > 1U) {
            ws_set_error(ws, "usage: :files [dir]");
            return STATUS_ERR_INVALID;
        }
        if (argc == 1U && args[0].len == 0) {
            ws_set_error(ws, "invalid directory");
            return STATUS_ERR_INVALID;
        }
        ExecStatus st = picker_open_files(ws, scratch, argc == 1U ? args[0] : slice_empty());
        if (st != STATUS_OK && st != STATUS_ERR_OOM) {
            ws_set_error(
                ws, st == STATUS_ERR_NOT_FOUND ? "directory not found" : "cannot open directory"
            );
        }
        return st;
    }

    if (slice_eq(cmd, slice_from_cstr("buffers")) || slice_eq(cmd, slice_from_cstr("ls"))) {
        if (bang || argc != 0) {
            ws_set_error(ws, "usage: :buffers");
            return STATUS_ERR_INVALID;
        }
        return picker_open_buffers(ws);
    }

    ws_set_error(ws, "unknown command");
    return STATUS_ERR_INVALID;
}

static bool is_substitute_delim(uint8_t ch) {
    bool alnum = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    return !alnum && !is_space_byte(ch) && ch != '\\' && ch < 0x80U;
}

static bool match_substitute_name(ByteSlice line, uint64_t pos, uint64_t* delim_pos) {
    ByteSlice rest = slice_sub(line, pos, line.len);
    uint64_t name_len = 0;
    if (rest.len >= 10U && slice_eq(slice_take(rest, 10U), slice_from_cstr("substitute"))) {
        name_len = 10U;
    } else if (rest.len >= 1U && rest.ptr[0] == 's') {
        name_len = 1U;
    } else {
        return false;
    }
    uint64_t at = pos + name_len;
    while (at < line.len && is_space_byte(line.ptr[at])) {
        at += 1U;
    }
    if (at >= line.len || !is_substitute_delim(line.ptr[at])) {
        return false;
    }
    *delim_pos = at;
    return true;
}

typedef enum : uint8_t {
    SUBST_PART_PATTERN = 0,
    SUBST_PART_REPLACEMENT,
} SubstPart;

static uint64_t read_substitute_part(
    ByteSlice line,
    uint64_t pos,
    uint8_t delim,
    SubstPart part,
    uint8_t* out,
    uint64_t* out_len
) {
    uint64_t len = 0;
    while (pos < line.len && line.ptr[pos] != delim) {
        uint8_t ch = line.ptr[pos];
        if (ch == '\\' && pos + 1U < line.len) {
            uint8_t next = line.ptr[pos + 1U];
            pos += 2U;
            if (next == delim) {
                out[len] = delim;
                len += 1U;
            } else if (part == SUBST_PART_REPLACEMENT && next == 'n') {
                out[len] = '\n';
                len += 1U;
            } else if (part == SUBST_PART_REPLACEMENT && next == 't') {
                out[len] = '\t';
                len += 1U;
            } else if (part == SUBST_PART_REPLACEMENT && next == '\\') {
                out[len] = '\\';
                len += 1U;
            } else {
                out[len] = ch;
                out[len + 1U] = next;
                len += 2U;
            }
            continue;
        }
        out[len] = ch;
        len += 1U;
        pos += 1U;
    }
    *out_len = len;
    return pos < line.len ? pos + 1U : pos;
}

static ExecStatus exec_substitute(
    Workspace* ws,
    Arena* scratch,
    ByteSlice line,
    uint64_t delim_pos
) {
    uint8_t delim = line.ptr[delim_pos];
    void* raw = nullptr;
    ExecStatus st = arena_alloc(scratch, 2U * line.len + 1U, 1, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* pat_buf = raw;
    uint8_t* rep_buf = pat_buf + line.len;
    uint64_t pat_len = 0;
    uint64_t rep_len = 0;
    uint64_t pos =
        read_substitute_part(line, delim_pos + 1U, delim, SUBST_PART_PATTERN, pat_buf, &pat_len);
    pos = read_substitute_part(line, pos, delim, SUBST_PART_REPLACEMENT, rep_buf, &rep_len);
    bool global = false;
    for (; pos < line.len; pos += 1U) {
        if (line.ptr[pos] == 'g') {
            global = true;
        } else if (!is_space_byte(line.ptr[pos])) {
            ws_set_error(ws, "unknown substitute flag");
            return STATUS_ERR_INVALID;
        }
    }
    return structural_substitute(
        ws, slice_from_parts(pat_buf, pat_len), slice_from_parts(rep_buf, rep_len), global
    );
}

static bool filter_kind_from_name(ByteSlice name, FilterKind* out) {
    if (slice_eq(name, slice_from_cstr("pipe"))) {
        *out = FILTER_PIPE;
        return true;
    }
    if (slice_eq(name, slice_from_cstr("insert-output"))) {
        *out = FILTER_INSERT_OUTPUT;
        return true;
    }
    if (slice_eq(name, slice_from_cstr("append-output"))) {
        *out = FILTER_APPEND_OUTPUT;
        return true;
    }
    return false;
}

static ExecStatus parse_and_exec(Workspace* ws, Arena* scratch, ByteSlice line) {
    uint64_t end = line.len;
    if (end > 0 && line.ptr[end - 1U] == '\r') {
        end -= 1U;
    }
    uint64_t pos = 0;
    while (pos < end && is_space_byte(line.ptr[pos])) {
        pos += 1U;
    }
    if (pos >= end || line.ptr[pos] == '#') {
        return STATUS_OK;
    }
    if (line.ptr[pos] == ':') {
        pos += 1U;
        while (pos < end && is_space_byte(line.ptr[pos])) {
            pos += 1U;
        }
        if (pos >= end || line.ptr[pos] == '#') {
            return STATUS_OK;
        }
    }

    uint64_t delim_pos = 0;
    if (match_substitute_name(slice_take(line, end), pos, &delim_pos)) {
        return exec_substitute(ws, scratch, slice_take(line, end), delim_pos);
    }

    uint64_t cmd_start = pos;
    while (pos < end && !is_space_byte(line.ptr[pos]) && line.ptr[pos] != '!') {
        pos += 1U;
    }
    if (pos == cmd_start) {
        ws_set_error(ws, "invalid command");
        return STATUS_ERR_INVALID;
    }
    ByteSlice cmd = slice_sub(line, cmd_start, pos);
    bool bang = false;
    if (pos < end && line.ptr[pos] == '!') {
        bang = true;
        pos += 1U;
    }
    if (pos < end && !is_space_byte(line.ptr[pos])) {
        ws_set_error(ws, "invalid command");
        return STATUS_ERR_INVALID;
    }

    FilterKind filter_kind = FILTER_PIPE;
    if (filter_kind_from_name(cmd, &filter_kind)) {
        while (pos < end && is_space_byte(line.ptr[pos])) {
            pos += 1U;
        }
        return filter_start(ws, filter_kind, slice_sub(line, pos, end));
    }

    void* raw_buf = nullptr;
    ExecStatus st = arena_alloc(scratch, end + 1U, 1, &raw_buf);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* tok_buf = raw_buf;
    uint64_t tok_used = 0;
    ByteSlice args[EX_MAX_ARGS] = { 0 };
    uint32_t argc = 0;
    bool is_map = slice_eq(cmd, slice_from_cstr("map"));

    while (pos < end) {
        while (pos < end && is_space_byte(line.ptr[pos])) {
            pos += 1U;
        }
        if (pos >= end) {
            break;
        }
        if (argc >= EX_MAX_ARGS) {
            ws_set_error(ws, "too many arguments");
            return STATUS_ERR_INVALID;
        }
        if (is_map && argc == 2U && line.ptr[pos] == ':') {
            uint64_t rem_end = end;
            while (rem_end > pos && is_space_byte(line.ptr[rem_end - 1U])) {
                rem_end -= 1U;
            }
            args[argc] = slice_sub(line, pos, rem_end);
            argc += 1U;
            break;
        }
        uint64_t arg_start = tok_used;
        bool in_single = false;
        bool in_double = false;
        while (pos < end) {
            uint8_t ch = line.ptr[pos];
            if (!in_single && !in_double) {
                if (is_space_byte(ch)) {
                    break;
                }
                if (ch == '\'') {
                    in_single = true;
                    pos += 1U;
                    continue;
                }
                if (ch == '"') {
                    in_double = true;
                    pos += 1U;
                    continue;
                }
                if (ch == '\\') {
                    if (pos + 1U >= end) {
                        ws_set_error(ws, "trailing backslash");
                        return STATUS_ERR_INVALID;
                    }
                    tok_buf[tok_used] = line.ptr[pos + 1U];
                    tok_used += 1U;
                    pos += 2U;
                    continue;
                }
                tok_buf[tok_used] = ch;
                tok_used += 1U;
                pos += 1U;
            } else if (in_single) {
                if (ch == '\'') {
                    in_single = false;
                    pos += 1U;
                    continue;
                }
                tok_buf[tok_used] = ch;
                tok_used += 1U;
                pos += 1U;
            } else {
                if (ch == '"') {
                    in_double = false;
                    pos += 1U;
                    continue;
                }
                if (ch == '\\') {
                    if (pos + 1U >= end) {
                        ws_set_error(ws, "unclosed quote");
                        return STATUS_ERR_INVALID;
                    }
                    uint8_t esc = line.ptr[pos + 1U];
                    if (esc == 'n') {
                        esc = '\n';
                    } else if (esc == 't') {
                        esc = '\t';
                    } else if (esc == 'r') {
                        esc = '\r';
                    }
                    tok_buf[tok_used] = esc;
                    tok_used += 1U;
                    pos += 2U;
                    continue;
                }
                tok_buf[tok_used] = ch;
                tok_used += 1U;
                pos += 1U;
            }
        }
        if (in_single || in_double) {
            ws_set_error(ws, "unclosed quote");
            return STATUS_ERR_INVALID;
        }
        args[argc] = slice_from_parts(tok_buf + arg_start, tok_used - arg_start);
        argc += 1U;
    }

    ws->message_len = 0;
    st = dispatch_command(ws, scratch, cmd, bang, args, argc);
    if (ws->message_len == 0) {
        if (st == STATUS_OK) {
            feedback_command_ok(ws, cmd, args, argc);
        } else if (st != STATUS_ERR_OOM) {
            ws_set_error(ws, "command failed");
        }
    }
    return st;
}

[[nodiscard]] ExecStatus ex_exec_line(Workspace* ws, Arena* scratch, ByteSlice line) {
    assert(ws != nullptr);
    assert(scratch != nullptr);
    ArenaMark mark = arena_mark(scratch);
    ExecStatus st = parse_and_exec(ws, scratch, line);
    arena_rewind(scratch, mark);
    return st;
}

[[nodiscard]] ExecStatus ex_source_file_text(
    Workspace* ws,
    Arena* scratch,
    ByteSlice file,
    ByteSlice text
) {
    assert(ws != nullptr);
    assert(scratch != nullptr);
    uint64_t pos = 0;
    uint32_t line_num = 1;
    uint32_t local_errors = 0;
    uint64_t first_err_off = ws->langconf.errors_body_len;
    while (pos < text.len) {
        uint64_t nl = pos;
        while (nl < text.len && text.ptr[nl] != '\n') {
            nl += 1U;
        }
        ByteSlice line = slice_sub(text, pos, nl);
        ws->message_len = 0;
        ws->message_is_error = false;
        ExecStatus line_st = ex_exec_line(ws, scratch, line);
        if (line_st == STATUS_ERR_OOM) {
            return STATUS_ERR_OOM;
        }
        if (line_st != STATUS_OK) {
            ByteSlice msg = ws->message_len > 0 ? slice_from_parts(ws->message, ws->message_len)
                                                : slice_from_cstr("command failed");
            ExecStatus err_st =
                langconf_add_error(&ws->langconf, file, line_num, slice_empty(), msg);
            if (err_st == STATUS_ERR_OOM) {
                return STATUS_ERR_OOM;
            }
            local_errors += 1U;
        }
        pos = nl < text.len ? nl + 1U : nl;
        if (line_num < UINT32_MAX) {
            line_num += 1U;
        }
    }
    if (local_errors > 0) {
        ByteSlice added = slice_drop(langconf_errors(&ws->langconf), first_err_off);
        MsgBuf msg = { 0 };
        msgbuf_append(&msg, slice_from_cstr("config: "));
        msgbuf_append_u64(&msg, local_errors);
        msgbuf_append(&msg, slice_from_cstr(local_errors == 1U ? " error, " : " errors, "));
        msgbuf_append(&msg, slice_from_cstr(":config-errors"));
        if (added.len > 0) {
            uint64_t eol = added.len;
            (void)slice_find_byte(added, '\n', &eol);
            msgbuf_append(&msg, slice_from_cstr("; first: "));
            msgbuf_append(&msg, slice_take(added, eol));
        }
        ws_set_error_bytes(ws, slice_from_parts(msg.data, msg.len));
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus ex_source_text(Workspace* ws, Arena* scratch, ByteSlice text) {
    return ex_source_file_text(ws, scratch, slice_from_cstr("<rc>"), text);
}

[[nodiscard]] ExecStatus ex_load_rc(
    Workspace* ws,
    Arena* scratch,
    ByteSlice custom_path,
    bool skip_rc
) {
    assert(ws != nullptr);
    assert(scratch != nullptr);
    if (skip_rc) {
        return STATUS_OK;
    }
    HeapBuf path = { 0 };
    HeapBuf data = { 0 };
    heap_buf_init(&path);
    heap_buf_init(&data);
    ExecStatus st = STATUS_OK;
    bool is_custom = custom_path.len > 0;
    ByteSlice target = custom_path;
    if (!is_custom) {
        st = fs_default_rc_path(&path);
        if (st == STATUS_ERR_NOT_FOUND) {
            st = STATUS_OK;
            goto cleanup;
        }
        if (st != STATUS_OK) {
            goto cleanup;
        }
        target = slice_from_parts(path.data, path.len);
    }
    st = fs_read_file(scratch, target, &data);
    if (st == STATUS_ERR_NOT_FOUND && !is_custom) {
        st = STATUS_OK;
        goto cleanup;
    }
    if (st != STATUS_OK) {
        if (is_custom) {
            ws_set_error(ws, "failed to load rc file");
        }
        goto cleanup;
    }
    st = ex_source_file_text(ws, scratch, target, slice_from_parts(data.data, data.len));

cleanup:
    heap_buf_destroy(&data);
    heap_buf_destroy(&path);
    return st;
}

static void reset_completion(Workspace* ws) {
    ws->prompt.completing = false;
    ws->prompt.filled = false;
    ws->prompt.seed.len = 0;
    ws->prompt.match_idx = 0;
}

[[nodiscard]] ExecStatus ex_prompt_open(Workspace* ws, PromptKind kind) {
    assert(ws != nullptr);
    ws_reset_command_state(ws);
    ws->prompt.text.len = 0;
    ws->prompt.cursor = 0;
    ws->prompt.draft.len = 0;
    ws->prompt.hist_cursor = -1;
    ws->prompt.edit_gen = 0;
    ws->prompt.kind = kind;
    ws->prompt.return_mode =
        kind == PROMPT_COMMAND || ws->mode == MODE_INSERT ? MODE_NORMAL : ws->mode;
    reset_completion(ws);
    ws->prompt.cands.len = 0;
    ws->prompt.cand_count = 0;
    ws->prompt.popup_hidden = false;
    ws->mode = MODE_COMMAND;
    ws_set_reserved_rows(ws, 1);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus ex_prompt_prefill(Workspace* ws, ByteSlice text) {
    assert(ws != nullptr);
    ExecStatus st = ex_prompt_open(ws, PROMPT_COMMAND);
    if (st == STATUS_OK && text.len > 0) {
        st = heap_buf_append(&ws->prompt.text, text.ptr, text.len);
        ws->prompt.cursor = u32_from_u64(ws->prompt.text.len);
    }
    return st;
}

void ex_prompt_close(Workspace* ws) {
    assert(ws != nullptr);
    ws->prompt.text.len = 0;
    ws->prompt.cursor = 0;
    ws->prompt.draft.len = 0;
    ws->prompt.hist_cursor = -1;
    reset_completion(ws);
    ws->prompt.cands.len = 0;
    ws->prompt.cand_count = 0;
    ws->mode = ws->prompt.return_mode;
    ws->prompt.kind = PROMPT_COMMAND;
    ws->prompt.return_mode = MODE_NORMAL;
    ws_set_reserved_rows(ws, 0);
}

[[nodiscard]] ExecStatus ex_prompt_cancel(Workspace* ws) {
    assert(ws != nullptr);
    if (ws->prompt.kind != PROMPT_COMMAND && !prompt_kind_is_text(ws->prompt.kind)) {
        return search_prompt_cancel(ws);
    }
    ex_prompt_close(ws);
    return STATUS_OK;
}

typedef struct {
    ByteSlice* items;
    uint32_t count;
    uint32_t cap;
} CandList;

static ExecStatus cand_push_copy(CandList* list, Arena* arena, ByteSlice text) {
    if (list->count >= list->cap) {
        return STATUS_OK;
    }
    ByteSlice copy = slice_empty();
    ExecStatus st = arena_copy_slice(arena, text, &copy);
    if (st != STATUS_OK) {
        return st;
    }
    list->items[list->count] = copy;
    list->count += 1U;
    return STATUS_OK;
}

static ExecStatus cand_push_joined(
    CandList* list,
    Arena* arena,
    ByteSlice a,
    ByteSlice b,
    ByteSlice c
) {
    if (list->count >= list->cap) {
        return STATUS_OK;
    }
    uint64_t total = a.len + b.len + c.len;
    void* raw = nullptr;
    ExecStatus st = arena_alloc(arena, total > 0 ? total : 1U, 1, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* dst = raw;
    if (a.len > 0) {
        core_memcpy(dst, a.ptr, a.len);
    }
    if (b.len > 0) {
        core_memcpy(dst + a.len, b.ptr, b.len);
    }
    if (c.len > 0) {
        core_memcpy(dst + a.len + b.len, c.ptr, c.len);
    }
    list->items[list->count] = slice_from_parts(dst, total);
    list->count += 1U;
    return STATUS_OK;
}

static int32_t cmp_slice(ByteSlice a, ByteSlice b) {
    uint64_t min_len = min_u64(a.len, b.len);
    for (uint64_t i = 0; i < min_len; i += 1U) {
        if (a.ptr[i] != b.ptr[i]) {
            return a.ptr[i] < b.ptr[i] ? -1 : 1;
        }
    }
    if (a.len == b.len) {
        return 0;
    }
    return a.len < b.len ? -1 : 1;
}

static void sift_down_slice(ByteSlice* items, uint32_t start, uint32_t end) {
    uint32_t root = start;
    while (root * 2U + 1U < end) {
        uint32_t child = root * 2U + 1U;
        if (child + 1U < end && cmp_slice(items[child], items[child + 1U]) < 0) {
            child += 1U;
        }
        if (cmp_slice(items[root], items[child]) >= 0) {
            return;
        }
        ByteSlice tmp = items[root];
        items[root] = items[child];
        items[child] = tmp;
        root = child;
    }
}

static void sort_slices(ByteSlice* items, uint32_t count) {
    if (count < 2U) {
        return;
    }
    for (uint32_t start = count / 2U; start > 0; start -= 1U) {
        sift_down_slice(items, start - 1U, count);
    }
    for (uint32_t end = count; end > 1U; end -= 1U) {
        ByteSlice tmp = items[0];
        items[0] = items[end - 1U];
        items[end - 1U] = tmp;
        sift_down_slice(items, 0, end - 1U);
    }
}

static ExecStatus complete_paths(CandList* list, Arena* frame, ByteSlice prefix) {
    uint64_t last_slash = UINT64_MAX;
    for (uint64_t i = prefix.len; i > 0; i -= 1U) {
        if (prefix.ptr[i - 1U] == '/') {
            last_slash = i - 1U;
            break;
        }
    }
    ByteSlice dir_part = slice_empty();
    ByteSlice dir_to_open = slice_from_cstr(".");
    ByteSlice name_prefix = prefix;
    if (last_slash != UINT64_MAX) {
        dir_part = slice_sub(prefix, 0, last_slash + 1U);
        dir_to_open = last_slash == 0 ? slice_from_cstr("/") : slice_sub(prefix, 0, last_slash);
        name_prefix = slice_drop(prefix, last_slash + 1U);
    }
    HeapBuf names = { 0 };
    HeapBuf entries = { 0 };
    heap_buf_init(&names);
    heap_buf_init(&entries);
    ExecStatus st = fs_list_dir(frame, dir_to_open, &names, &entries);
    if (st == STATUS_OK) {
        uint64_t count = entries.len / (uint64_t)sizeof(FsDirEntry);
        const FsDirEntry* recs = (const FsDirEntry*)entries.data;
        for (uint64_t i = 0; i < count; i += 1U) {
            ByteSlice name = slice_from_parts(names.data + recs[i].name_off, recs[i].name_len);
            if (slice_starts_with(name, name_prefix)) {
                ByteSlice suffix = recs[i].is_dir ? slice_from_cstr("/") : slice_empty();
                st = cand_push_joined(list, frame, dir_part, name, suffix);
                if (st != STATUS_OK) {
                    break;
                }
            }
        }
    } else if (st != STATUS_ERR_OOM) {
        st = STATUS_OK;
    }
    heap_buf_destroy(&entries);
    heap_buf_destroy(&names);
    return st;
}

static bool is_builtin_lexer_name(ByteSlice name) {
    for (uint32_t i = 0; i < lexer_selectable_count(); i += 1U) {
        if (slice_eq(name, lexer_name(lexer_selectable(i)))) {
            return true;
        }
    }
    return false;
}

static ExecStatus complete_language_names(
    const Workspace* ws,
    CandList* list,
    Arena* frame,
    ByteSlice prefix,
    bool syntax_names
) {
    for (GrammarId id = grammar_next_id(&ws->grammars, GRAMMAR_NULL); !grammar_id_is_null(id);
         id = grammar_next_id(&ws->grammars, id)) {
        ByteSlice name = grammar_name(&ws->grammars, id);
        if (syntax_names
            && (!grammar_lang(&ws->grammars, id)->loaded || is_builtin_lexer_name(name))) {
            continue;
        }
        if (slice_starts_with(name, prefix)) {
            ExecStatus st = cand_push_copy(list, frame, name);
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    return STATUS_OK;
}

static ExecStatus complete_syntax_names(
    const Workspace* ws,
    CandList* list,
    Arena* frame,
    ByteSlice prefix
) {
    ByteSlice extras[] = { slice_from_cstr("auto"), slice_from_cstr("off") };
    for (uint32_t i = 0; i < 2U; i += 1U) {
        if (slice_starts_with(extras[i], prefix)) {
            ExecStatus st = cand_push_copy(list, frame, extras[i]);
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    for (uint32_t i = 0; i < lexer_selectable_count(); i += 1U) {
        ByteSlice name = lexer_name(lexer_selectable(i));
        if (slice_starts_with(name, prefix)) {
            ExecStatus st = cand_push_copy(list, frame, name);
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    return complete_language_names(ws, list, frame, prefix, true);
}

static ExecStatus complete_buffers(
    const Workspace* ws,
    CandList* list,
    Arena* frame,
    ByteSlice prefix
) {
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const BufferSlot* slot = ws_buffer_const(ws, id);
        ByteSlice fp = slice_from_parts(slot->buf.file_path.data, slot->buf.file_path.len);
        if (fp.len > 0) {
            if (slice_starts_with(fp, prefix) || slice_starts_with(path_basename(fp), prefix)) {
                ExecStatus st = cand_push_copy(list, frame, fp);
                if (st != STATUS_OK) {
                    return st;
                }
            }
        } else {
            uint8_t digits[16];
            uint32_t dlen = 0;
            uint32_t v = id.raw;
            do {
                digits[dlen] = u8_from_u32('0' + v % 10U);
                dlen += 1U;
                v /= 10U;
            } while (v > 0);
            uint8_t rev[16];
            for (uint32_t i = 0; i < dlen; i += 1U) {
                rev[i] = digits[dlen - 1U - i];
            }
            ByteSlice num_s = slice_from_parts(rev, dlen);
            if (slice_starts_with(num_s, prefix)) {
                ExecStatus st = cand_push_copy(list, frame, num_s);
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
    }
    return STATUS_OK;
}

typedef struct {
    uint64_t token_start;
    uint8_t quote_char;
} CandContext;

static ExecStatus gather_candidates(
    const Workspace* ws,
    Arena* frame,
    ByteSlice seed,
    CandContext* out_ctx,
    CandList* list
) {
    uint64_t pos = 0;
    while (pos < seed.len && is_space_byte(seed.ptr[pos])) {
        pos += 1U;
    }
    if (pos < seed.len && seed.ptr[pos] == ':') {
        pos += 1U;
        while (pos < seed.len && is_space_byte(seed.ptr[pos])) {
            pos += 1U;
        }
    }

    void* raw_tok = nullptr;
    ExecStatus tok_st = arena_alloc(frame, seed.len + 1U, 1, &raw_tok);
    if (tok_st != STATUS_OK) {
        return tok_st;
    }
    uint8_t* tok_buf = raw_tok;
    uint64_t tok_used = 0;

    ByteSlice tokens[4] = { 0 };
    uint32_t tok_count = 0;
    uint32_t total_tokens = 0;
    uint64_t last_start = pos;
    uint8_t last_quote = 0;
    bool trailing_space = pos >= seed.len;

    while (pos < seed.len) {
        while (pos < seed.len && is_space_byte(seed.ptr[pos])) {
            pos += 1U;
        }
        if (pos >= seed.len) {
            trailing_space = true;
            break;
        }
        trailing_space = false;
        uint64_t t_start = pos;
        uint8_t open_quote = 0;
        uint64_t arg_start = tok_used;

        if (total_tokens == 0U) {
            while (pos < seed.len && !is_space_byte(seed.ptr[pos])) {
                tok_buf[tok_used] = seed.ptr[pos];
                tok_used += 1U;
                pos += 1U;
            }
        } else if (tok_count >= 1U && slice_eq(tokens[0], slice_from_cstr("map"))
                   && total_tokens == 3U && seed.ptr[pos] == ':') {
            uint64_t rem_start = pos;
            pos = seed.len;
            uint64_t rem_len = pos - rem_start;
            core_memcpy(tok_buf + tok_used, seed.ptr + rem_start, rem_len);
            tok_used += rem_len;
        } else {
            if (seed.ptr[pos] == '\'' || seed.ptr[pos] == '"') {
                open_quote = seed.ptr[pos];
            }
            bool in_single = false;
            bool in_double = false;
            while (pos < seed.len) {
                uint8_t ch = seed.ptr[pos];
                if (!in_single && !in_double) {
                    if (is_space_byte(ch)) {
                        break;
                    }
                    if (ch == '\'') {
                        in_single = true;
                        pos += 1U;
                        continue;
                    }
                    if (ch == '"') {
                        in_double = true;
                        pos += 1U;
                        continue;
                    }
                    if (ch == '\\') {
                        if (pos + 1U >= seed.len) {
                            pos += 1U;
                            break;
                        }
                        tok_buf[tok_used] = seed.ptr[pos + 1U];
                        tok_used += 1U;
                        pos += 2U;
                        continue;
                    }
                    tok_buf[tok_used] = ch;
                    tok_used += 1U;
                    pos += 1U;
                } else if (in_single) {
                    if (ch == '\'') {
                        in_single = false;
                        pos += 1U;
                        continue;
                    }
                    tok_buf[tok_used] = ch;
                    tok_used += 1U;
                    pos += 1U;
                } else {
                    if (ch == '"') {
                        in_double = false;
                        pos += 1U;
                        continue;
                    }
                    if (ch == '\\') {
                        if (pos + 1U >= seed.len) {
                            pos += 1U;
                            break;
                        }
                        uint8_t esc = seed.ptr[pos + 1U];
                        if (esc == 'n') {
                            esc = '\n';
                        } else if (esc == 't') {
                            esc = '\t';
                        } else if (esc == 'r') {
                            esc = '\r';
                        }
                        tok_buf[tok_used] = esc;
                        tok_used += 1U;
                        pos += 2U;
                        continue;
                    }
                    tok_buf[tok_used] = ch;
                    tok_used += 1U;
                    pos += 1U;
                }
            }
        }

        last_start = t_start;
        last_quote = open_quote;
        if (tok_count < 4U) {
            tokens[tok_count] = slice_from_parts(tok_buf + arg_start, tok_used - arg_start);
            tok_count += 1U;
        }
        total_tokens += 1U;
    }

    uint32_t token_idx = 0;
    ByteSlice prefix = slice_empty();
    if (trailing_space) {
        token_idx = total_tokens;
        out_ctx->token_start = seed.len;
        out_ctx->quote_char = 0;
    } else {
        token_idx = total_tokens > 0 ? total_tokens - 1U : 0;
        prefix = (token_idx < 4U && token_idx < tok_count) ? tokens[token_idx] : slice_empty();
        out_ctx->token_start = last_start;
        out_ctx->quote_char = last_quote;
    }

    if (token_idx == 0) {
        for (uint32_t i = 0; i < COMMAND_NAME_COUNT; i += 1U) {
            ByteSlice name = slice_from_cstr(COMMAND_NAMES[i]);
            if (slice_starts_with(name, prefix)) {
                ExecStatus st = cand_push_copy(list, frame, name);
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
        return STATUS_OK;
    }

    ByteSlice cmd = tokens[0];
    if (cmd.len > 0 && cmd.ptr[cmd.len - 1U] == '!') {
        cmd = slice_take(cmd, cmd.len - 1U);
    }

    if (token_idx == 1U
        && (slice_eq(cmd, slice_from_cstr("e")) || slice_eq(cmd, slice_from_cstr("edit"))
            || slice_eq(cmd, slice_from_cstr("w")) || slice_eq(cmd, slice_from_cstr("write"))
            || slice_eq(cmd, slice_from_cstr("vs")) || slice_eq(cmd, slice_from_cstr("vsplit"))
            || slice_eq(cmd, slice_from_cstr("sp")) || slice_eq(cmd, slice_from_cstr("split"))
            || slice_eq(cmd, slice_from_cstr("files")) || slice_eq(cmd, slice_from_cstr("tree")))) {
        return complete_paths(list, frame, prefix);
    }

    if (token_idx == 1U
        && (slice_eq(cmd, slice_from_cstr("grammar"))
            || slice_eq(cmd, slice_from_cstr("highlights")))) {
        return complete_language_names(ws, list, frame, prefix, false);
    }

    if (token_idx == 1U && slice_eq(cmd, slice_from_cstr("grammar-install"))) {
        uint32_t count = grammar_catalog_count();
        for (uint32_t i = 0; i < count; i += 1U) {
            ByteSlice name = slice_from_cstr(grammar_catalog_at(i)->name);
            if (slice_starts_with(name, prefix)) {
                ExecStatus st = cand_push_copy(list, frame, name);
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
        return STATUS_OK;
    }

    if (token_idx == 2U
        && (slice_eq(cmd, slice_from_cstr("grammar"))
            || slice_eq(cmd, slice_from_cstr("highlights")))) {
        return complete_paths(list, frame, prefix);
    }

    if (token_idx == 2U && slice_eq(cmd, slice_from_cstr("language"))) {
        static const char* const KEYWORDS[] = { "ext", "name", "shebang" };
        for (uint32_t i = 0; i < 3U; i += 1U) {
            ByteSlice word = slice_from_cstr(KEYWORDS[i]);
            if (slice_starts_with(word, prefix)) {
                ExecStatus st = cand_push_copy(list, frame, word);
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
        return STATUS_OK;
    }

    if (token_idx == 1U
        && (slice_eq(cmd, slice_from_cstr("lsp")) || slice_eq(cmd, slice_from_cstr("lsp_root"))
            || slice_eq(cmd, slice_from_cstr("lsp-restart"))
            || slice_eq(cmd, slice_from_cstr("lsp-stop")))) {
        return complete_language_names(ws, list, frame, prefix, false);
    }

    if (token_idx == 1U
        && (slice_eq(cmd, slice_from_cstr("b")) || slice_eq(cmd, slice_from_cstr("buffer"))
            || slice_eq(cmd, slice_from_cstr("bd")) || slice_eq(cmd, slice_from_cstr("bdelete")))) {
        return complete_buffers(ws, list, frame, prefix);
    }

    if (slice_eq(cmd, slice_from_cstr("set"))) {
        if (token_idx == 1U) {
            for (uint32_t i = 0; i < SET_OPTION_COUNT; i += 1U) {
                ByteSlice name = slice_from_cstr(SET_OPTIONS[i]);
                if (slice_starts_with(name, prefix)) {
                    ExecStatus st = cand_push_copy(list, frame, name);
                    if (st != STATUS_OK) {
                        return st;
                    }
                }
            }
            return STATUS_OK;
        }
        if (token_idx == 2U && tok_count >= 2U) {
            ByteSlice opt = tokens[1];
            bool ui_bool = false;
            for (uint32_t b = 0; b < sizeof(UI_BOOL_OPTIONS) / sizeof(UI_BOOL_OPTIONS[0]);
                 b += 1U) {
                ui_bool = ui_bool || slice_eq(opt, slice_from_cstr(UI_BOOL_OPTIONS[b].name));
            }
            if (slice_eq(opt, slice_from_cstr("tabline"))) {
                for (uint32_t m = 0; m < tabline_mode_count(); m += 1U) {
                    ByteSlice v = tabline_mode_name((TablineMode)m);
                    if (slice_starts_with(v, prefix)) {
                        ExecStatus st = cand_push_copy(list, frame, v);
                        if (st != STATUS_OK) {
                            return st;
                        }
                    }
                }
            } else if (slice_eq(opt, slice_from_cstr("fileformat"))) {
                static const char* const FORMATS[] = { "dos", "unix" };
                for (uint32_t i = 0; i < 2U; i += 1U) {
                    ByteSlice v = slice_from_cstr(FORMATS[i]);
                    if (slice_starts_with(v, prefix)) {
                        ExecStatus st = cand_push_copy(list, frame, v);
                        if (st != STATUS_OK) {
                            return st;
                        }
                    }
                }
            } else if (slice_eq(opt, slice_from_cstr("statusline"))) {
                static const char* const STYLES[] = { "plain", "powerline" };
                for (uint32_t i = 0; i < 2U; i += 1U) {
                    ByteSlice v = slice_from_cstr(STYLES[i]);
                    if (slice_starts_with(v, prefix)) {
                        ExecStatus st = cand_push_copy(list, frame, v);
                        if (st != STATUS_OK) {
                            return st;
                        }
                    }
                }
            } else if (ui_bool || slice_eq(opt, slice_from_cstr("expandtab"))
                       || slice_eq(opt, slice_from_cstr("wrap"))
                       || slice_eq(opt, slice_from_cstr("wordwrap"))
                       || slice_eq(opt, slice_from_cstr("number"))
                       || slice_eq(opt, slice_from_cstr("relativenumber"))) {
                static const char* const BOOLS[] = { "false", "true" };
                for (uint32_t i = 0; i < 2U; i += 1U) {
                    ByteSlice v = slice_from_cstr(BOOLS[i]);
                    if (slice_starts_with(v, prefix)) {
                        ExecStatus st = cand_push_copy(list, frame, v);
                        if (st != STATUS_OK) {
                            return st;
                        }
                    }
                }
            } else if (slice_eq(opt, slice_from_cstr("width_mode"))) {
                static const char* const MODES[] = { "legacy", "unicode" };
                for (uint32_t i = 0; i < 2U; i += 1U) {
                    ByteSlice v = slice_from_cstr(MODES[i]);
                    if (slice_starts_with(v, prefix)) {
                        ExecStatus st = cand_push_copy(list, frame, v);
                        if (st != STATUS_OK) {
                            return st;
                        }
                    }
                }
            } else if (slice_eq(opt, slice_from_cstr("syntax"))) {
                ExecStatus st = complete_syntax_names(ws, list, frame, prefix);
                if (st != STATUS_OK) {
                    return st;
                }
            } else if (slice_eq(opt, slice_from_cstr("undolimit"))) {
                ByteSlice v = slice_from_cstr("unlimited");
                if (slice_starts_with(v, prefix)) {
                    return cand_push_copy(list, frame, v);
                }
            }
        }
        return STATUS_OK;
    }

    if (token_idx == 1U
        && (slice_eq(cmd, slice_from_cstr("map")) || slice_eq(cmd, slice_from_cstr("unmap")))) {
        uint32_t count = keymap_id_count();
        for (uint32_t i = 0; i < count; i += 1U) {
            ByteSlice name = keymap_id_name(i);
            if (slice_starts_with(name, prefix)) {
                ExecStatus st = cand_push_copy(list, frame, name);
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
        return STATUS_OK;
    }

    if (token_idx == 3U && slice_eq(cmd, slice_from_cstr("map"))) {
        uint32_t count = keymap_action_count();
        for (uint32_t i = 0; i < count; i += 1U) {
            ByteSlice name = keymap_action_name_at(i);
            if (slice_starts_with(name, prefix)) {
                ExecStatus st = cand_push_copy(list, frame, name);
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
        return STATUS_OK;
    }

    if (slice_eq(cmd, slice_from_cstr("palette"))) {
        if (token_idx == 1U) {
            uint32_t scount = theme_slot_count();
            for (uint32_t i = 0; i < scount; i += 1U) {
                ByteSlice name = theme_slot_name(i);
                if (slice_starts_with(name, prefix)) {
                    ExecStatus st = cand_push_copy(list, frame, name);
                    if (st != STATUS_OK) {
                        return st;
                    }
                }
            }
            uint32_t pcount = theme_preset_count();
            for (uint32_t i = 0; i < pcount; i += 1U) {
                ByteSlice name = theme_preset_name(i);
                if (slice_starts_with(name, prefix)) {
                    ExecStatus st = cand_push_copy(list, frame, name);
                    if (st != STATUS_OK) {
                        return st;
                    }
                }
            }
            sort_slices(list->items, list->count);
            return STATUS_OK;
        }
        if (token_idx == 2U) {
            ByteSlice def = slice_from_cstr("default");
            if (slice_starts_with(def, prefix)) {
                return cand_push_copy(list, frame, def);
            }
        }
        return STATUS_OK;
    }

    if (token_idx == 1U && slice_eq(cmd, slice_from_cstr("theme"))) {
        uint32_t pcount = theme_preset_count();
        for (uint32_t i = 0; i < pcount; i += 1U) {
            ByteSlice name = theme_preset_name(i);
            if (slice_starts_with(name, prefix)) {
                ExecStatus st = cand_push_copy(list, frame, name);
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
        return STATUS_OK;
    }

    return STATUS_OK;
}

static ExecStatus capture_seed(Workspace* ws) {
    ws->prompt.seed.len = 0;
    if (ws->prompt.cursor == 0) {
        return STATUS_OK;
    }
    return heap_buf_append(&ws->prompt.seed, ws->prompt.text.data, ws->prompt.cursor);
}

constexpr uint32_t CAND_CAP = 512;

static ExecStatus gather_for_seed(
    const Workspace* ws,
    Arena* frame,
    CandList* list,
    CandContext* out_ctx
) {
    void* raw_cands = nullptr;
    ExecStatus st = arena_alloc(frame, CAND_CAP * (uint64_t)sizeof(ByteSlice), 8, &raw_cands);
    if (st != STATUS_OK) {
        return st;
    }
    *list = (CandList){ .items = raw_cands, .count = 0, .cap = CAND_CAP };
    ByteSlice seed = slice_from_parts(ws->prompt.seed.data, ws->prompt.seed.len);
    return gather_candidates(ws, frame, seed, out_ctx, list);
}

static ExecStatus cache_store(Workspace* ws, const CandList* list, uint64_t token_start) {
    ws->prompt.cands.len = 0;
    ws->prompt.cand_count = 0;
    ws->prompt.cand_token = u32_from_u64(token_start);
    for (uint32_t i = 0; i < list->count; i += 1U) {
        uint32_t len = u32_from_u64(list->items[i].len);
        ExecStatus st = heap_buf_append(&ws->prompt.cands, &len, (uint64_t)sizeof(len));
        if (st == STATUS_OK && len > 0) {
            st = heap_buf_append(&ws->prompt.cands, list->items[i].ptr, len);
        }
        if (st != STATUS_OK) {
            ws->prompt.cands.len = 0;
            ws->prompt.cand_count = 0;
            return st;
        }
        ws->prompt.cand_count += 1U;
    }
    return STATUS_OK;
}

static ExecStatus cache_refresh(Workspace* ws, Arena* frame) {
    ExecStatus st = capture_seed(ws);
    if (st != STATUS_OK) {
        return st;
    }
    ArenaMark mark = arena_mark(frame);
    CandList list = { 0 };
    CandContext ctx = { 0 };
    st = gather_for_seed(ws, frame, &list, &ctx);
    if (st == STATUS_OK) {
        st = cache_store(ws, &list, ctx.token_start);
    }
    arena_rewind(frame, mark);
    return st;
}

static bool cand_needs_quotes(ByteSlice text) {
    for (uint64_t i = 0; i < text.len; i += 1U) {
        uint8_t ch = text.ptr[i];
        if (is_space_byte(ch) || ch == '"' || ch == '\'' || ch == '\\') {
            return true;
        }
    }
    return false;
}

static bool cand_has_byte(ByteSlice text, uint8_t target) {
    for (uint64_t i = 0; i < text.len; i += 1U) {
        if (text.ptr[i] == target) {
            return true;
        }
    }
    return false;
}

static ExecStatus append_candidate_bytes(HeapBuf* dst, ByteSlice chosen, uint8_t open_quote) {
    uint8_t q = open_quote;
    if (q == 0 && cand_needs_quotes(chosen)) {
        q = '"';
    }
    if (q == '\'' && cand_has_byte(chosen, '\'')) {
        q = '"';
    }
    if (q == 0) {
        return chosen.len > 0 ? heap_buf_append(dst, chosen.ptr, chosen.len) : STATUS_OK;
    }
    ExecStatus st = heap_buf_append(dst, &q, 1U);
    if (st != STATUS_OK) {
        return st;
    }
    if (q == '\'') {
        if (chosen.len > 0) {
            st = heap_buf_append(dst, chosen.ptr, chosen.len);
        }
    } else {
        for (uint64_t i = 0; st == STATUS_OK && i < chosen.len; i += 1U) {
            uint8_t ch = chosen.ptr[i];
            if (ch == '"' || ch == '\\') {
                uint8_t esc[2] = { '\\', ch };
                st = heap_buf_append(dst, esc, 2U);
            } else if (ch == '\n') {
                st = heap_buf_append(dst, "\\n", 2U);
            } else if (ch == '\t') {
                st = heap_buf_append(dst, "\\t", 2U);
            } else if (ch == '\r') {
                st = heap_buf_append(dst, "\\r", 2U);
            } else {
                st = heap_buf_append(dst, &ch, 1U);
            }
        }
    }
    bool is_dir = chosen.len > 0 && chosen.ptr[chosen.len - 1U] == '/';
    if (st == STATUS_OK && !is_dir) {
        st = heap_buf_append(dst, &q, 1U);
    }
    return st;
}

static ExecStatus fill_candidate(
    Workspace* ws,
    Arena* frame,
    const CandList* list,
    CandContext ctx,
    uint32_t index
) {
    ByteSlice chosen = list->items[index];
    uint64_t tail_len = ws->prompt.text.len - ws->prompt.cursor;
    ByteSlice tail = slice_empty();
    if (tail_len > 0) {
        ExecStatus st = arena_copy_slice(
            frame, slice_from_parts(ws->prompt.text.data + ws->prompt.cursor, tail_len), &tail
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
    ws->prompt.text.len = ctx.token_start;
    ExecStatus st = append_candidate_bytes(&ws->prompt.text, chosen, ctx.quote_char);
    if (st != STATUS_OK) {
        return st;
    }
    uint32_t new_cursor = u32_from_u64(ws->prompt.text.len);
    if (tail.len > 0) {
        st = heap_buf_append(&ws->prompt.text, tail.ptr, tail.len);
        if (st != STATUS_OK) {
            return st;
        }
    }
    ws->prompt.cursor = new_cursor;
    return STATUS_OK;
}

static ExecStatus prompt_complete(Workspace* ws, Arena* frame, bool backward) {
    bool was_completing = ws->prompt.completing;
    if (!was_completing) {
        ExecStatus seed_st = capture_seed(ws);
        if (seed_st != STATUS_OK) {
            return seed_st;
        }
        ws->prompt.match_idx = 0;
    }
    ArenaMark mark = arena_mark(frame);
    CandList list = { 0 };
    CandContext ctx = { 0 };
    ExecStatus st = gather_for_seed(ws, frame, &list, &ctx);
    if (st != STATUS_OK || list.count == 0) {
        if (!was_completing) {
            reset_completion(ws);
        }
        arena_rewind(frame, mark);
        return st;
    }
    uint32_t next_idx = 0;
    if (!was_completing) {
        next_idx = backward ? list.count - 1U : 0;
    } else if (backward) {
        next_idx = (ws->prompt.match_idx % list.count + list.count - 1U) % list.count;
    } else {
        next_idx = (ws->prompt.match_idx + 1U) % list.count;
    }
    ws->prompt.match_idx = next_idx;
    ws->prompt.completing = true;
    ws->prompt.filled = true;
    ws->prompt.popup_hidden = false;
    if (!was_completing) {
        st = cache_store(ws, &list, ctx.token_start);
    }
    if (st == STATUS_OK) {
        st = fill_candidate(ws, frame, &list, ctx, next_idx);
    }
    arena_rewind(frame, mark);
    return st;
}

static bool popup_enabled(const Workspace* ws) {
    return ws->mode == MODE_COMMAND && ws->prompt.kind == PROMPT_COMMAND
           && ws->options.auto_completion;
}

bool ex_prompt_popup_visible(const Workspace* ws) {
    assert(ws != nullptr);
    return popup_enabled(ws) && ws->prompt.cand_count > 0 && !ws->prompt.popup_hidden
           && (ws->prompt.text.len > 0 || ws->prompt.completing);
}

static ExecStatus prompt_highlight(Workspace* ws, bool backward) {
    uint32_t count = ws->prompt.cand_count;
    if (count == 0) {
        return STATUS_OK;
    }
    if (!ws->prompt.completing) {
        ExecStatus st = capture_seed(ws);
        if (st != STATUS_OK) {
            return st;
        }
        ws->prompt.completing = true;
        ws->prompt.filled = false;
        ws->prompt.match_idx = backward ? count - 1U : 0;
    } else if (backward) {
        ws->prompt.match_idx = (ws->prompt.match_idx % count + count - 1U) % count;
    } else {
        ws->prompt.match_idx = (ws->prompt.match_idx + 1U) % count;
    }
    ws->prompt.popup_hidden = false;
    return STATUS_OK;
}

static ExecStatus prompt_accept_highlight(Workspace* ws, Arena* frame) {
    ArenaMark mark = arena_mark(frame);
    CandList list = { 0 };
    CandContext ctx = { 0 };
    ExecStatus st = gather_for_seed(ws, frame, &list, &ctx);
    if (st == STATUS_OK && ws->prompt.match_idx < list.count) {
        st = fill_candidate(ws, frame, &list, ctx, ws->prompt.match_idx);
    }
    arena_rewind(frame, mark);
    reset_completion(ws);
    ws->prompt.popup_hidden = true;
    return st;
}

[[nodiscard]] ExecStatus ex_prompt_click_candidate(
    Workspace* ws,
    Arena* frame,
    uint32_t index,
    bool accept
) {
    assert(ws != nullptr);
    if (!ex_prompt_popup_visible(ws) || index >= ws->prompt.cand_count) {
        return STATUS_OK;
    }
    if (!ws->prompt.completing) {
        ExecStatus st = capture_seed(ws);
        if (st != STATUS_OK) {
            return st;
        }
        ws->prompt.completing = true;
        ws->prompt.filled = false;
    }
    ws->prompt.match_idx = index;
    ws->prompt.popup_hidden = false;
    return accept ? prompt_accept_highlight(ws, frame) : STATUS_OK;
}

static bool is_prompt_text_key(const KeyChord* chord) {
    constexpr uint8_t BLOCKING_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    if (chord->code != KEY_CODEPOINT || (chord->mods & BLOCKING_MODS) != 0) {
        return false;
    }
    uint32_t cp = chord->codepoint;
    return cp >= 0x20U && !(cp >= 0x7FU && cp <= 0x9FU) && !(cp >= 0xD800U && cp <= 0xDFFFU)
           && cp <= MAX_SCALAR;
}

static ExecStatus prompt_insert(Workspace* ws, ByteSlice bytes) {
    uint64_t old_len = ws->prompt.text.len;
    uint32_t cur = ws->prompt.cursor;
    ExecStatus st = heap_buf_resize(&ws->prompt.text, old_len + bytes.len);
    if (st != STATUS_OK) {
        return st;
    }
    if (cur < old_len) {
        core_memmove(
            ws->prompt.text.data + cur + bytes.len, ws->prompt.text.data + cur, old_len - cur
        );
    }
    core_memcpy(ws->prompt.text.data + cur, bytes.ptr, bytes.len);
    ws->prompt.cursor = u32_from_u64((uint64_t)cur + bytes.len);
    ws->prompt.edit_gen += 1U;
    return STATUS_OK;
}

static void prompt_erase_span(Workspace* ws, uint32_t start, uint32_t end) {
    assert(start <= end && end <= ws->prompt.text.len);
    uint64_t len = ws->prompt.text.len;
    if (end < len) {
        core_memmove(ws->prompt.text.data + start, ws->prompt.text.data + end, len - end);
    }
    ws->prompt.text.len -= (uint64_t)(end - start);
    ws->prompt.cursor = start;
    ws->prompt.edit_gen += 1U;
}

static bool is_scalar_printable(uint32_t cp) {
    return cp >= 0x20U && !(cp >= 0x7FU && cp <= 0x9FU) && !(cp >= 0xD800U && cp <= 0xDFFFU)
           && cp <= MAX_SCALAR;
}

static ExecStatus prompt_paste_chunk(Workspace* ws, Arena* frame, ByteSlice data) {
    ArenaMark mark = arena_mark(frame);
    void* raw = nullptr;
    ExecStatus st = arena_alloc(frame, data.len > 0 ? data.len : 1U, 1, &raw);
    if (st != STATUS_OK) {
        arena_rewind(frame, mark);
        return st;
    }
    uint8_t* dst = raw;
    uint64_t out_len = 0;
    uint64_t pos = 0;
    while (pos < data.len) {
        TextToken tok = { 0 };
        if (!utf8_decode_next(data, pos, &tok)) {
            break;
        }
        pos += tok.byte_len;
        if (!tok.is_raw_byte && is_scalar_printable(tok.codepoint)) {
            core_memcpy(dst + out_len, data.ptr + pos - tok.byte_len, tok.byte_len);
            out_len += tok.byte_len;
        }
    }
    if (out_len > 0) {
        st = prompt_insert(ws, slice_from_parts(dst, out_len));
    }
    arena_rewind(frame, mark);
    return st;
}

static ExecStatus rename_prompt_confirm(Workspace* ws) {
    HeapBuf name = { 0 };
    heap_buf_init(&name);
    ExecStatus st = heap_buf_append(&name, ws->prompt.text.data, ws->prompt.text.len);
    ex_prompt_close(ws);
    if (st == STATUS_OK && name.len > 0) {
        st = lfeat_rename(ws, slice_from_parts(name.data, name.len));
    }
    heap_buf_destroy(&name);
    return st;
}

static ExecStatus pattern_prompt_confirm(Workspace* ws, Arena* frame) {
    switch (ws->prompt.kind) {
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
        return search_prompt_confirm(ws);
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
        return structural_prompt_confirm(ws);
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
        return filter_prompt_confirm(ws);
    case PROMPT_RENAME:
        return rename_prompt_confirm(ws);
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
        return tree_prompt_confirm(ws, frame);
    case PROMPT_COMMAND:
        return STATUS_OK;
    }
    return STATUS_OK;
}

static ExecStatus pattern_prompt_changed(Workspace* ws) {
    switch (ws->prompt.kind) {
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
        return search_prompt_changed(ws);
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
        return structural_prompt_changed(ws);
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
    case PROMPT_RENAME:
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
    case PROMPT_COMMAND:
        return STATUS_OK;
    }
    return STATUS_OK;
}

static bool prompt_hist_category(PromptKind kind, PromptHistKind* out) {
    switch (kind) {
    case PROMPT_COMMAND:
        *out = PROMPT_HIST_COMMAND;
        return true;
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
        *out = PROMPT_HIST_SEARCH;
        return true;
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
        *out = PROMPT_HIST_FILTER;
        return true;
    case PROMPT_RENAME:
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
        return false;
    }
    return false;
}

static ExecStatus prompt_history_push(Workspace* ws, PromptKind kind, ByteSlice text) {
    if (text.len == 0) {
        return STATUS_OK;
    }
    PromptHistKind cat = PROMPT_HIST_COMMAND;
    if (!prompt_hist_category(kind, &cat)) {
        return STATUS_OK;
    }
    PromptHistory* h = &ws->prompt_hist[cat];
    if (h->count > 0U) {
        uint32_t newest = (h->head + h->count - 1U) % PROMPT_HIST_CAP;
        const HeapBuf* last = &h->entries[newest];
        if (slice_eq(slice_from_parts(last->data, last->len), text)) {
            return STATUS_OK;
        }
    }
    uint32_t slot_idx = 0U;
    if (h->count < PROMPT_HIST_CAP) {
        slot_idx = (h->head + h->count) % PROMPT_HIST_CAP;
        h->count += 1U;
    } else {
        slot_idx = h->head;
        h->head = (h->head + 1U) % PROMPT_HIST_CAP;
    }
    HeapBuf* dst = &h->entries[slot_idx];
    dst->len = 0;
    return heap_buf_append(dst, text.ptr, text.len);
}

static ExecStatus set_prompt_text(Workspace* ws, ByteSlice text) {
    ws->prompt.text.len = 0;
    ExecStatus st =
        text.len > 0 ? heap_buf_append(&ws->prompt.text, text.ptr, text.len) : STATUS_OK;
    if (st != STATUS_OK) {
        return st;
    }
    ws->prompt.cursor = u32_from_u64(ws->prompt.text.len);
    ws->prompt.edit_gen += 1U;
    reset_completion(ws);
    ws->prompt.cands.len = 0;
    ws->prompt.cand_count = 0;
    ws->prompt.popup_hidden = true;
    return STATUS_OK;
}

static ExecStatus prompt_history_step(Workspace* ws, bool up) {
    PromptHistKind cat = PROMPT_HIST_COMMAND;
    if (!prompt_hist_category(ws->prompt.kind, &cat)) {
        return STATUS_OK;
    }
    const PromptHistory* h = &ws->prompt_hist[cat];
    if (up) {
        if (h->count == 0U) {
            return STATUS_OK;
        }
        if (ws->prompt.hist_cursor < 0) {
            ws->prompt.draft.len = 0;
            if (ws->prompt.text.len > 0) {
                ExecStatus st =
                    heap_buf_append(&ws->prompt.draft, ws->prompt.text.data, ws->prompt.text.len);
                if (st != STATUS_OK) {
                    return st;
                }
            }
            ws->prompt.hist_cursor = i32_from_u64((uint64_t)h->count - 1U);
        } else if (ws->prompt.hist_cursor > 0) {
            ws->prompt.hist_cursor -= 1;
        } else {
            return STATUS_OK;
        }
        uint32_t phys = (h->head + (uint32_t)ws->prompt.hist_cursor) % PROMPT_HIST_CAP;
        const HeapBuf* entry = &h->entries[phys];
        return set_prompt_text(ws, slice_from_parts(entry->data, entry->len));
    }
    if (ws->prompt.hist_cursor < 0) {
        return STATUS_OK;
    }
    if ((uint32_t)ws->prompt.hist_cursor + 1U < h->count) {
        ws->prompt.hist_cursor += 1;
        uint32_t phys = (h->head + (uint32_t)ws->prompt.hist_cursor) % PROMPT_HIST_CAP;
        const HeapBuf* entry = &h->entries[phys];
        return set_prompt_text(ws, slice_from_parts(entry->data, entry->len));
    }
    ws->prompt.hist_cursor = -1;
    return set_prompt_text(ws, slice_from_parts(ws->prompt.draft.data, ws->prompt.draft.len));
}

static ExecStatus prompt_handle_input(
    Workspace* ws,
    Arena* frame,
    const InputEvent* ev,
    bool* out_hist_nav
) {
    *out_hist_nav = false;
    if (ev->kind == INPUT_EVENT_PASTE_CHUNK) {
        reset_completion(ws);
        return prompt_paste_chunk(ws, frame, ev->data);
    }
    if (ev->kind != INPUT_EVENT_KEY) {
        return STATUS_OK;
    }
    if (ws->prompt.kind == PROMPT_TREE_DELETE) {
        return tree_delete_key(ws, frame, ev);
    }

    KeyChord chord = keymap_chord_from_event(ev);
    bool completes = ws->prompt.kind == PROMPT_COMMAND;
    if (completes && chord.code == KEY_TAB && (chord.mods == 0 || chord.mods == KEY_MOD_SHIFT)) {
        return prompt_complete(ws, frame, (chord.mods & KEY_MOD_SHIFT) != 0);
    }
    bool shown = ex_prompt_popup_visible(ws);
    bool ctrl = chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL;
    bool ctrl_n = ctrl && chord.codepoint == 'n';
    bool ctrl_p = ctrl && chord.codepoint == 'p';
    if (popup_enabled(ws) && (ctrl_n || ctrl_p)) {
        return prompt_highlight(ws, ctrl_p);
    }
    if (shown && chord.code == KEY_ENTER && ws->prompt.completing && !ws->prompt.filled) {
        return prompt_accept_highlight(ws, frame);
    }
    if (shown && chord.code == KEY_ESC) {
        reset_completion(ws);
        ws->prompt.popup_hidden = true;
        return STATUS_OK;
    }
    reset_completion(ws);

    if (chord.code == KEY_ESC
        || (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'c')) {
        return ex_prompt_cancel(ws);
    }

    if ((chord.code == KEY_UP || chord.code == KEY_DOWN) && chord.mods == 0) {
        *out_hist_nav = true;
        return prompt_history_step(ws, chord.code == KEY_UP);
    }

    if (chord.code == KEY_ENTER && ws->prompt.kind != PROMPT_COMMAND) {
        if (ws->prompt.text.len > 0) {
            ExecStatus hist_st = prompt_history_push(
                ws, ws->prompt.kind, slice_from_parts(ws->prompt.text.data, ws->prompt.text.len)
            );
            if (hist_st != STATUS_OK) {
                return hist_st;
            }
        }
        return pattern_prompt_confirm(ws, frame);
    }

    if (chord.code == KEY_ENTER) {
        ByteSlice cmd = slice_empty();
        if (ws->prompt.text.len > 0) {
            ExecStatus st = arena_copy_slice(
                frame, slice_from_parts(ws->prompt.text.data, ws->prompt.text.len), &cmd
            );
            if (st != STATUS_OK) {
                return st;
            }
            st = prompt_history_push(ws, PROMPT_COMMAND, cmd);
            if (st != STATUS_OK) {
                return st;
            }
        }
        ex_prompt_close(ws);
        if (cmd.len == 0) {
            return STATUS_OK;
        }
        ExecStatus st = ex_exec_line(ws, frame, cmd);
        return st == STATUS_ERR_OOM ? st : STATUS_OK;
    }

    ByteSlice text = slice_from_parts(ws->prompt.text.data, ws->prompt.text.len);
    uint32_t cur = ws->prompt.cursor;

    if (chord.code == KEY_BACKSPACE
        || (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'h')) {
        if (cur > 0) {
            uint32_t prev = u32_from_u64(grapheme_prev_break(text, cur));
            prompt_erase_span(ws, prev, cur);
        }
        return STATUS_OK;
    }

    if (chord.code == KEY_DELETE) {
        if (cur < text.len) {
            uint32_t next = u32_from_u64(grapheme_next_break(text, cur));
            prompt_erase_span(ws, cur, next);
        }
        return STATUS_OK;
    }

    if (chord.code == KEY_LEFT) {
        if (cur > 0) {
            ws->prompt.cursor = u32_from_u64(grapheme_prev_break(text, cur));
        }
        return STATUS_OK;
    }

    if (chord.code == KEY_RIGHT) {
        if (cur < text.len) {
            ws->prompt.cursor = u32_from_u64(grapheme_next_break(text, cur));
        }
        return STATUS_OK;
    }

    if (chord.code == KEY_HOME
        || (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'a')) {
        ws->prompt.cursor = 0;
        return STATUS_OK;
    }

    if (chord.code == KEY_END
        || (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'e')) {
        ws->prompt.cursor = u32_from_u64(text.len);
        return STATUS_OK;
    }

    if (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'u') {
        if (cur > 0) {
            prompt_erase_span(ws, 0, cur);
        }
        return STATUS_OK;
    }

    if (chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == 'w') {
        uint32_t start = cur;
        while (start > 0 && is_space_byte(text.ptr[start - 1U])) {
            start -= 1U;
        }
        while (start > 0 && !is_space_byte(text.ptr[start - 1U])) {
            start -= 1U;
        }
        if (start < cur) {
            prompt_erase_span(ws, start, cur);
        }
        return STATUS_OK;
    }

    if (is_prompt_text_key(&chord)) {
        uint8_t bytes[4];
        uint8_t n = utf8_encode(chord.codepoint, bytes);
        return prompt_insert(ws, slice_from_parts(bytes, n));
    }

    return STATUS_OK;
}

[[nodiscard]] ExecStatus ex_prompt_handle_key(Workspace* ws, Arena* frame, const InputEvent* ev) {
    assert(ws != nullptr);
    assert(frame != nullptr);
    assert(ev != nullptr);
    uint32_t gen = ws->prompt.edit_gen;
    bool hist_nav = false;
    ExecStatus st = prompt_handle_input(ws, frame, ev, &hist_nav);
    if (st == STATUS_OK && popup_enabled(ws) && !ws->prompt.completing && !hist_nav) {
        ws->prompt.popup_hidden = ws->prompt.popup_hidden && ws->prompt.edit_gen == gen;
        st = cache_refresh(ws, frame);
    }
    bool searching = ws->mode == MODE_COMMAND && ws->prompt.kind != PROMPT_COMMAND;
    if (st == STATUS_OK && searching && ws->prompt.edit_gen != gen) {
        return pattern_prompt_changed(ws);
    }
    return st;
}
