/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/pages.h"
#include "core/proc.h"
#include "core/types.h"
#include "diag_internal.h"
#include "grammar/grammar.h"
#include "lsp/encoding.h"
#include "lsp/host_port.h"
#include "lsp/lsp.h"
#include "mirror_internal.h"
#include "overlay_internal.h"
#include "ui_internal.h"

typedef struct {
    u64 id;
    LspPendingData data;
    u32 buffer;
    u32 doc_version;
    LspReqKind kind;
    bool cancelled;
} LspPending;

struct LspDoc {
    Allocator allocator;
    LspMirror mirror;
    LspDiagSet diags;
    LspHints hints;
    LspSymbols symbols;
    LspSemanticTokens sem_tokens;
    ByteBuffer* uri;
    u32 version;
    u8 server;
    LspDocState state;
    bool crashed;
};

struct LspServer {
    Allocator allocator;
    LspServerState state;
    u32 config;
    ByteBuffer* root;
    ByteBuffer* command;
    ByteBuffer* name;
    ByteBuffer* settings;
    ChildProcess* proc;
    PageList* in;
    u64 in_off;
    PageList* out;
    u64 out_off;
    ByteBuffer* log;
    ByteBuffer* pending;
    ByteBuffer* completion_triggers;
    ByteBuffer* signature_triggers;
    u64 next_id;
    u64 started_ns;
    u64 deadline_ns;
    u32 caps;
    u32 sem_legend_len;
    u8 sem_legend[LSP_SEM_LEGEND_MAX];
    LspEncoding enc;
    LspSyncKind sync;
    bool save_notify;
    bool save_text;
    bool shutdown_sent;
    bool exit_sent;
    bool io_dead;
    bool initialized;
};

struct LspConfig {
    bool used;
    u8 lang_len;
    u8 crashes;
    u8 lang[GRAMMAR_NAME_MAX];
    ByteBuffer* command;
    ByteBuffer* markers;
    ByteBuffer* settings;
    u64 last_start_ns;
};

struct Lsp {
    Allocator allocator;
    LspConfig configs[LSP_CONFIGS_MAX];
    LspServer servers[LSP_SERVERS_MAX];
    LspHostPort host;
    bool defer_sync;
};
