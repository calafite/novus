/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/lsp.h"

typedef struct {
    u32 buffer_id;
    u64 cursor_offset;
    u64 selection_start;
    u64 selection_end;
    bool has_selection;
} LspViewSnapshot;

typedef struct {
    ByteSlice language;
    ByteSlice file_path;
    u32 tab_size;
    bool insert_spaces;
    bool saved;
    bool is_dirty;
} LspDocMeta;

typedef struct {
    ByteSlice file_path;
    u32 line;
    u32 column;
    ByteSlice label;
} LspLocation;

typedef struct {
    ByteSlice label;
    ByteSlice detail;
    ByteSlice insert_text;
} LspCompletionItem;

typedef struct {
    u64 byte_offset;
    u64 delete_len;
    ByteSlice insert_text;
} LspTextEdit;

typedef struct {
    Buffer* (*get_buffer)(void* context, u32 buffer_id);
    LspDoc* (*get_doc)(void* context, u32 buffer_id);
    u32 (*next_buffer)(void* context, u32 after_id);
    bool (*is_live)(void* context, u32 buffer_id);
    bool (*get_meta)(void* context, u32 buffer_id, LspDocMeta* out_meta);
    bool (*focused_view)(void* context, LspViewSnapshot* out_view);
    TextSource (*text_source)(void* context, u32 buffer_id);
} LspDocumentPort;

typedef struct {
    void (*post_message)(void* context, ByteSlice text);
    void (*post_error)(void* context, ByteSlice text);
    void (*show_hover)(void* context, ByteSlice text, ByteSlice styles);
    void (*show_signature)(void* context, ByteSlice text, u32 hl_start, u32 hl_end);
    ExecStatus (*show_locations)(void* context, const LspLocation* items, u32 count);
    ExecStatus (*deliver_completions)(void* context, const LspCompletionItem* items, u32 count);
    ExecStatus (*update_completions)(void* context, const LspCompletionItem* items, u32 count);
    ExecStatus (*prompt_rename)(void* context, ByteSlice current_name);
    void (*request_redraw)(void* context);
} LspUiPort;

typedef struct {
    ExecStatus (*apply_edits)(void* context, u32 buffer_id, const LspTextEdit* edits, u32 count);
    ExecStatus (*apply_workspace_edit)(
        void* context,
        u32 buffer_id,
        const ByteSlice* payload,
        HeapBuf* out_reason
    );
    void (*on_format_done)(void* context, u32 buffer_id, u64 request_id, ExecStatus status);
    ExecStatus (*word_candidates)(
        void* context,
        u32 buffer_id,
        ByteSlice prefix,
        HeapBuf* out_words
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
    if (port.get_meta == nullptr || port.focused_view == nullptr) {
        return false;
    }
    return port.text_source != nullptr;
}

/**
 * return true when every callback in the ui sub-port is populated.
 */
[[nodiscard]] static inline bool lsp_ui_port_is_valid(LspUiPort port) {
    if (port.post_message == nullptr || port.post_error == nullptr) {
        return false;
    }
    if (port.show_hover == nullptr || port.show_signature == nullptr) {
        return false;
    }
    if (port.show_locations == nullptr || port.deliver_completions == nullptr) {
        return false;
    }
    if (port.update_completions == nullptr || port.prompt_rename == nullptr) {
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
