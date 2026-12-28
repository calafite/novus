/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

struct LspDoc;
struct LspUi;

typedef struct {
    u32 buffer_id;
    u64 cursor_offset;
    u64 selection_start;
    u64 selection_end;
    u64 top_line_byte;
    u16 view_height;
    bool has_selection;
    bool in_insert;
    bool in_editor_mode;
    bool comp_open;
    bool comp_incomplete;
    bool comp_path_mode;
    bool show_inlay_hints;
    bool show_powerline;
    bool show_semantic_tokens;
} LspViewSnapshot;

typedef struct {
    ByteSlice language;
    ByteSlice file_path;
    u32 tab_size;
    bool insert_spaces;
    bool saved;
    bool is_dirty;
    bool group_open;
} LspDocMeta;

typedef struct {
    u64 head;
    u64 line_start;
    u64 line_end;
    u32 word_back;
} LspCompletionCursor;

typedef struct {
    ByteSlice file_path;
    u32 buffer_id;
    u64 byte_offset;
    u32 line;
    u32 column;
    ByteSlice label;
} LspLocation;

typedef struct {
    u32 start_line;
    u32 start_char;
    u32 end_line;
    u32 end_char;
    ByteSlice text;
} LspCompletionExtra;

typedef struct {
    ByteSlice label;
    ByteSlice filter;
    ByteSlice detail;
    ByteSlice insert_text;
    u32 back;
    u32 fwd;
    u32 extra_offset;
    u32 extra_count;
    u8 kind;
} LspCompletionItem;

typedef struct {
    const LspCompletionItem* items;
    u32 count;
    const LspCompletionExtra* extras;
    u32 extra_count;
    bool incomplete;
    bool clear_manual;
} LspCompletionBatch;

typedef struct {
    u64 byte_offset;
    u64 delete_len;
    ByteSlice insert_text;
} LspTextEdit;

typedef struct {
    ByteSlice title;
    u32 index;
} LspActionItem;

typedef struct {
    Buffer* (*get_buffer)(void* context, u32 buffer_id);
    struct LspDoc* (*get_doc)(void* context, u32 buffer_id);
    u32 (*next_buffer)(void* context, u32 after_id);
    bool (*is_live)(void* context, u32 buffer_id);
    u32 (*find_buffer)(void* context, Arena* scratch, ByteSlice path);
    ExecStatus (*open_file)(void* context, Arena* scratch, ByteSlice path, u32* out_id);
    bool (*get_meta)(void* context, u32 buffer_id, LspDocMeta* out_meta);
    bool (*focused_view)(void* context, LspViewSnapshot* out_view);
    bool (*completion_cursor)(void* context, LspCompletionCursor* out_cursor);
    TextSource (*text_source)(void* context, u32 buffer_id);
} LspDocumentPort;

typedef struct {
    struct LspUi* (*get_ui)(void* context);
    void (*post_message)(void* context, ByteSlice text);
    void (*post_error)(void* context, ByteSlice text);
    void (*show_hover)(void* context, ByteSlice text, ByteSlice styles);
    void (*show_signature)(void* context, ByteSlice text, u32 hl_start, u32 hl_end);
    ExecStatus (*show_locations)(void* context, const LspLocation* items, u32 count);
    ExecStatus (*show_actions)(void* context, const LspActionItem* items, u32 count);
    ExecStatus (*jump_to)(void* context, u32 buffer_id, u64 offset, bool notify, bool* out_jumped);
    ExecStatus (*deliver_completions)(void* context, const LspCompletionBatch* batch);
    ExecStatus (*update_completions)(void* context, const LspCompletionBatch* batch);
    ExecStatus (*prompt_rename)(void* context, ByteSlice current_name);
    void (*server_gone)(void* context, u32 server_slot);
    void (*request_redraw)(void* context);
} LspUiPort;

typedef struct {
    ExecStatus (*apply_edits)(void* context, u32 buffer_id, const LspTextEdit* edits, u32 count);
    ExecStatus (*apply_workspace_edit)(
        void* context,
        u32 buffer_id,
        const ByteSlice* payload,
        ByteBuffer* out_reason
    );
    void (*on_format_done)(void* context, u32 buffer_id, u64 request_id, ExecStatus status);
    ExecStatus (*word_candidates)(
        void* context,
        u32 buffer_id,
        ByteSlice prefix,
        ByteBuffer* out_words
    );
    ExecStatus (*execute_command)(void* context, ByteSlice name, ByteSlice args_json);
} LspEditPort;

typedef struct {
    void* context;
    LspDocumentPort docs;
    LspUiPort ui;
    LspEditPort edits;
} LspHostPort;

/**
 * return true when every callback in the document sub-port is populated.
 */
[[nodiscard]] static inline bool lsp_document_port_is_valid(LspDocumentPort port) {
    if (port.get_buffer == nullptr || port.get_doc == nullptr) {
        return false;
    }
    if (port.next_buffer == nullptr || port.is_live == nullptr) {
        return false;
    }
    if (port.find_buffer == nullptr || port.open_file == nullptr) {
        return false;
    }
    if (port.get_meta == nullptr || port.focused_view == nullptr) {
        return false;
    }
    if (port.completion_cursor == nullptr) {
        return false;
    }
    return port.text_source != nullptr;
}

/**
 * return true when every callback in the ui sub-port is populated.
 */
[[nodiscard]] static inline bool lsp_ui_port_is_valid(LspUiPort port) {
    if (port.get_ui == nullptr || port.post_message == nullptr) {
        return false;
    }
    if (port.post_error == nullptr || port.show_hover == nullptr) {
        return false;
    }
    if (port.show_signature == nullptr || port.show_locations == nullptr) {
        return false;
    }
    if (port.show_actions == nullptr || port.jump_to == nullptr) {
        return false;
    }
    if (port.deliver_completions == nullptr || port.update_completions == nullptr) {
        return false;
    }
    if (port.prompt_rename == nullptr || port.server_gone == nullptr) {
        return false;
    }
    return port.request_redraw != nullptr;
}

/**
 * return true when every callback in the edit sub-port is populated.
 */
[[nodiscard]] static inline bool lsp_edit_port_is_valid(LspEditPort port) {
    if (port.apply_edits == nullptr || port.apply_workspace_edit == nullptr) {
        return false;
    }
    if (port.on_format_done == nullptr || port.word_candidates == nullptr) {
        return false;
    }
    return port.execute_command != nullptr;
}

/**
 * return true when all three host sub-ports have every required callback bound.
 */
[[nodiscard]] static inline bool lsp_host_port_is_valid(LspHostPort port) {
    if (!lsp_document_port_is_valid(port.docs)) {
        return false;
    }
    if (!lsp_ui_port_is_valid(port.ui)) {
        return false;
    }
    return lsp_edit_port_is_valid(port.edits);
}
