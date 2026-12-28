/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#pragma once

#include "core/byte_buffer.h"
#include "core/pages.h"
#include "core/proc.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "lsp/diag.h"
#include "lsp/encoding.h"
#include "lsp/host_port.h"
#include "lsp/mirror.h"
#include "lsp/overlay.h"

constexpr u32 LSP_SERVERS_MAX = 8;
constexpr u32 LSP_CONFIGS_MAX = 32;
constexpr u32 LSP_POLL_CAP = 3U * LSP_SERVERS_MAX;
constexpr u32 LSP_PENDING_MAX = 256;
constexpr u32 LSP_STDERR_LOG_CAP = 16384;
constexpr u32 LSP_MARKER_MAX = 64;
constexpr u32 LSP_MARKERS_MAX = 8;
constexpr u32 LSP_CRASH_RETRY_MAX = 3;
constexpr u32 LSP_SEM_LEGEND_MAX = 128;
constexpr u64 LSP_RESTART_BACKOFF_NS = 2ULL * 1000000000ULL;
constexpr u64 LSP_OUT_MAX_BYTES = 256ULL * 1024ULL * 1024ULL;

typedef enum : u8 {
    LSP_DOC_NONE = 0,
    LSP_DOC_PENDING,
    LSP_DOC_OPEN,
} LspDocState;

typedef enum : u8 {
    LSP_DOC_EVT_ATTACH = 0,
    LSP_DOC_EVT_OPENED,
    LSP_DOC_EVT_DETACH,
    LSP_DOC_EVT_RESET,
} LspDocEvent;

typedef struct LspDoc {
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
} LspDoc;

/**
 * initialize all per-document LSP state containers to empty.
 */
void lsp_doc_init(LspDoc* document);

/**
 * release all memory owned by a document's LSP state containers.
 */
void lsp_doc_destroy(LspDoc* document);

/**
 * advance a document lifecycle state, returning STATUS_ERR_CONFLICT without mutation on invalid
 * events.
 */
[[nodiscard]] ExecStatus lsp_doc_transition(LspDocState* state, LspDocEvent event);

typedef enum : u8 {
    LSP_SRV_FREE = 0,
    LSP_SRV_STARTING,
    LSP_SRV_RUNNING,
    LSP_SRV_STOPPING,
} LspServerState;

typedef enum : u8 {
    LSP_SRV_EVT_START = 0,
    LSP_SRV_EVT_READY,
    LSP_SRV_EVT_STOP,
    LSP_SRV_EVT_EXITED,
    LSP_SRV_EVT_RESET,
} LspServerEvent;

/**
 * advance a server lifecycle state, returning STATUS_ERR_CONFLICT without mutation on invalid
 * events.
 */
[[nodiscard]] ExecStatus lsp_server_transition(LspServerState* state, LspServerEvent event);

typedef enum : u8 {
    LSP_SYNC_NONE = 0,
    LSP_SYNC_FULL,
    LSP_SYNC_INCREMENTAL,
} LspSyncKind;

typedef enum : u8 {
    LSP_REQ_INITIALIZE = 0,
    LSP_REQ_SHUTDOWN,
    LSP_REQ_HOVER,
    LSP_REQ_DEFINITION,
    LSP_REQ_DECLARATION,
    LSP_REQ_TYPE_DEFINITION,
    LSP_REQ_REFERENCES,
    LSP_REQ_IMPLEMENTATION,
    LSP_REQ_COMPLETION,
    LSP_REQ_SIGNATURE,
    LSP_REQ_FORMATTING,
    LSP_REQ_RENAME,
    LSP_REQ_CODE_ACTION,
    LSP_REQ_EXECUTE_COMMAND,
    LSP_REQ_INLAY_HINT,
    LSP_REQ_DOCUMENT_SYMBOL,
    LSP_REQ_SEMANTIC_TOKENS,
} LspReqKind;

constexpr u32 LSP_CAP_HOVER = 1U << 0;
constexpr u32 LSP_CAP_DEFINITION = 1U << 1;
constexpr u32 LSP_CAP_REFERENCES = 1U << 2;
constexpr u32 LSP_CAP_COMPLETION = 1U << 3;
constexpr u32 LSP_CAP_SIGNATURE = 1U << 4;
constexpr u32 LSP_CAP_FORMATTING = 1U << 5;
constexpr u32 LSP_CAP_RENAME = 1U << 6;
constexpr u32 LSP_CAP_CODE_ACTION = 1U << 7;
constexpr u32 LSP_CAP_DECLARATION = 1U << 8;
constexpr u32 LSP_CAP_TYPE_DEFINITION = 1U << 9;
constexpr u32 LSP_CAP_IMPLEMENTATION = 1U << 10;
constexpr u32 LSP_CAP_RANGE_FORMATTING = 1U << 11;
constexpr u32 LSP_CAP_INLAY_HINT = 1U << 12;
constexpr u32 LSP_CAP_DOCUMENT_SYMBOL = 1U << 13;
constexpr u32 LSP_CAP_SEMANTIC_TOKENS = 1U << 14;

typedef enum : u8 {
    LSP_PENDING_NONE = 0,
    LSP_PENDING_CURSOR,
    LSP_PENDING_LINE_RANGE,
    LSP_PENDING_FLAGS,
} LspPendingKind;

typedef struct {
    u32 lo_line;
    u32 hi_line;
} LspPendingLines;

typedef union {
    u64 cursor_offset;
    LspPendingLines lines;
    u64 flags;
} LspPendingValue;

typedef struct {
    LspPendingKind kind;
    LspPendingValue value;
} LspPendingData;

typedef struct {
    u64 id;
    LspPendingData data;
    u32 buffer;
    u32 doc_version;
    LspReqKind kind;
    bool cancelled;
} LspPending;

/**
 * build an empty pending request payload.
 */
[[nodiscard]] static inline LspPendingData lsp_pending_none(void) {
    return (LspPendingData){ .kind = LSP_PENDING_NONE };
}

/**
 * build a pending request payload storing the cursor byte offset.
 */
[[nodiscard]] static inline LspPendingData lsp_pending_cursor(u64 offset) {
    return (LspPendingData){
        .kind = LSP_PENDING_CURSOR,
        .value = { .cursor_offset = offset },
    };
}

/**
 * build a pending request payload storing an inclusive-exclusive line range.
 */
[[nodiscard]] static inline LspPendingData lsp_pending_lines(u32 lo_line, u32 hi_line) {
    return (LspPendingData){
        .kind = LSP_PENDING_LINE_RANGE,
        .value = { .lines = { .lo_line = lo_line, .hi_line = hi_line } },
    };
}

/**
 * build a pending request payload storing feature-specific flag bits.
 */
[[nodiscard]] static inline LspPendingData lsp_pending_flags(u64 flags) {
    return (LspPendingData){
        .kind = LSP_PENDING_FLAGS,
        .value = { .flags = flags },
    };
}

typedef struct {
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
} LspServer;

typedef struct {
    bool used;
    u8 lang_len;
    u8 crashes;
    u8 lang[GRAMMAR_NAME_MAX];
    ByteBuffer* command;
    ByteBuffer* markers;
    ByteBuffer* settings;
    u64 last_start_ns;
} LspConfig;

typedef struct {
    LspConfig configs[LSP_CONFIGS_MAX];
    LspServer servers[LSP_SERVERS_MAX];
    LspHostPort host;
    bool defer_sync;
} Lsp;

/**
 * initialize configuration and server slots to empty state.
 */
void lsp_init(Lsp* lsp);

/**
 * bind host document, ui, and edit callbacks to an LSP client instance.
 */
void lsp_set_host_port(Lsp* lsp, LspHostPort port);

/**
 * terminate all running servers and release every owned allocation.
 */
void lsp_destroy(Lsp* lsp);

/**
 * return true when the build includes live LSP protocol support.
 */
bool lsp_supported(void);
