/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-30
 */
#pragma once

#include "config/format.h"
#include "config/langconf.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"
#include "lsp/lsp.h"

typedef struct {
    ByteSlice label;
    ByteSlice path;
    u64 byte_offset;
} ConfigErrorItem;

typedef struct {
    GrammarId grammar_id;
    ByteSlice library_path;
    ByteSlice query_path;
} ConfigGrammarSpec;

typedef struct {
    ByteSlice language;
    u32 buffer_id;
    bool group_open;
} ConfigBufferInfo;

typedef struct {
    ExecStatus (*reset_defaults)(void* context);
    ExecStatus (*load_rc)(void* context, Arena* scratch, ByteSlice rc_path, bool skip_rc);
    LangConf* (*langconf)(void* context);
    const LangConf* (*langconf_const)(void* context);
    GrammarRegistry* (*grammars)(void* context);
    Lsp* (*lsp)(void* context);
    void (*refresh_options)(void* context);
    bool (*icons_enabled)(void* context);
} ConfigStatePort;

typedef struct {
    ExecStatus (*apply_spec_rules)(void* context, GrammarId grammar_id, const GrammarSpec* spec);
    ExecStatus (*load_grammar)(void* context, Arena* scratch, ByteSlice name, ByteSlice path);
    ExecStatus (*load_highlights)(void* context, Arena* scratch, ByteSlice name, ByteSlice path);
    ExecStatus (*load_installed)(void* context, Arena* scratch, const ConfigGrammarSpec* spec);
    ExecStatus (*redetect_syntax)(void* context);
} ConfigGrammarPort;

typedef struct {
    ExecStatus (*show_errors)(void* context, const ConfigErrorItem* items, u32 count);
    void (*post_message)(void* context, ByteSlice text);
    void (*post_error)(void* context, ByteSlice text);
    ByteSlice (*last_message)(void* context);
    void (*clear_message)(void* context);
} ConfigFeedbackPort;

typedef struct {
    ConfigStatePort state;
    ConfigGrammarPort grammar;
    ConfigFeedbackPort feedback;
} ConfigRuntimePort;

typedef struct {
    FormatState* (*state)(void* context);
    const FormatState* (*state_const)(void* context);
    bool (*focused_buffer)(void* context, ConfigBufferInfo* out_info);
    bool (*is_buffer_live)(void* context, u32 buffer_id);
    bool (*can_lsp_format)(void* context);
    ExecStatus (*lsp_format)(void* context);
    ExecStatus (*request_lsp_format)(void* context, u64* out_request_id);
    void (*cancel_lsp_format)(void* context, u32 buffer_id, u64 request_id);
    ExecStatus (*start_formatter)(void* context, ByteSlice command, bool* out_started);
    void (*cancel_formatter)(void* context);
    ExecStatus (*save_buffer)(void* context, Arena* scratch, u32 buffer_id, bool force);
    bool (*durability_unknown)(void* context, u32 buffer_id);
    void (*report_recovery)(void* context, u32 buffer_id);
    ExecStatus (*request_quit)(void* context, bool force);
} ConfigFormatPort;

typedef struct {
    void* context;
    ConfigRuntimePort runtime;
    ConfigFormatPort format;
} ConfigPort;

/**
 * return true when every callback in the state sub-port is populated.
 */
[[nodiscard]] static inline bool config_state_valid(ConfigStatePort port) {
    if (port.reset_defaults == nullptr || port.load_rc == nullptr) {
        return false;
    }
    if (port.langconf == nullptr || port.langconf_const == nullptr) {
        return false;
    }
    if (port.grammars == nullptr || port.lsp == nullptr) {
        return false;
    }
    return port.refresh_options != nullptr && port.icons_enabled != nullptr;
}

/**
 * return true when every callback in the grammar sub-port is populated.
 */
[[nodiscard]] static inline bool config_grammar_valid(ConfigGrammarPort port) {
    if (port.apply_spec_rules == nullptr || port.load_grammar == nullptr) {
        return false;
    }
    if (port.load_highlights == nullptr || port.load_installed == nullptr) {
        return false;
    }
    return port.redetect_syntax != nullptr;
}

/**
 * return true when every callback in the feedback sub-port is populated.
 */
[[nodiscard]] static inline bool config_feedback_valid(ConfigFeedbackPort port) {
    if (port.show_errors == nullptr || port.post_message == nullptr) {
        return false;
    }
    if (port.post_error == nullptr || port.last_message == nullptr) {
        return false;
    }
    return port.clear_message != nullptr;
}

/**
 * return true when every callback in the runtime sub-port is populated.
 */
[[nodiscard]] static inline bool config_runtime_valid(ConfigRuntimePort port) {
    if (!config_state_valid(port.state)) {
        return false;
    }
    if (!config_grammar_valid(port.grammar)) {
        return false;
    }
    return config_feedback_valid(port.feedback);
}

/**
 * return true when every callback in the format sub-port is populated.
 */
[[nodiscard]] static inline bool config_format_valid(ConfigFormatPort port) {
    if (port.state == nullptr || port.state_const == nullptr) {
        return false;
    }
    if (port.focused_buffer == nullptr || port.is_buffer_live == nullptr) {
        return false;
    }
    if (port.can_lsp_format == nullptr || port.lsp_format == nullptr) {
        return false;
    }
    if (port.request_lsp_format == nullptr || port.cancel_lsp_format == nullptr) {
        return false;
    }
    if (port.start_formatter == nullptr || port.cancel_formatter == nullptr) {
        return false;
    }
    return port.save_buffer != nullptr && port.durability_unknown != nullptr
           && port.report_recovery != nullptr && port.request_quit != nullptr;
}

/**
 * return true when both config sub-ports have every required callback bound.
 */
[[nodiscard]] static inline bool config_port_valid(ConfigPort port) {
    if (!config_runtime_valid(port.runtime)) {
        return false;
    }
    return config_format_valid(port.format);
}
