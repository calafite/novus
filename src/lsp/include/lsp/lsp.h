/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"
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

typedef struct LspDoc LspDoc;

/**
 * allocate an opaque empty per-document LSP state backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_doc_create(Allocator allocator, LspDoc** out_doc);

/**
 * release all memory owned by document and free document itself; ignores null.
 */
void lsp_doc_destroy(LspDoc* document);

/**
 * return the current document synchronization lifecycle state.
 */
[[nodiscard]] LspDocState lsp_doc_state(const LspDoc* document);

/**
 * return the monotonically increasing LSP document version counter.
 */
[[nodiscard]] u32 lsp_doc_version(const LspDoc* document);

/**
 * return the zero-based server slot index bound to document, or LSP_SERVERS_MAX when unbound.
 */
[[nodiscard]] u32 lsp_doc_server_slot(const LspDoc* document);

/**
 * return a read-only handle to the document's synchronized text mirror.
 */
[[nodiscard]] const LspMirror* lsp_doc_mirror(const LspDoc* document);

/**
 * return a read-only handle to the document's diagnostic set.
 */
[[nodiscard]] const LspDiagSet* lsp_doc_diags(const LspDoc* document);

/**
 * return a read-only handle to the document's inlay hint store.
 */
[[nodiscard]] const LspHints* lsp_doc_hints(const LspDoc* document);

/**
 * return a read-only handle to the document's symbol outline store.
 */
[[nodiscard]] const LspSymbols* lsp_doc_symbols(const LspDoc* document);

/**
 * return a read-only handle to the document's semantic token store.
 */
[[nodiscard]] const LspSemanticTokens* lsp_doc_sem_tokens(const LspDoc* document);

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

typedef struct LspServer LspServer;
typedef struct LspConfig LspConfig;
typedef struct Lsp Lsp;

typedef struct {
    LspServerState state;
    u32 config;
    ByteSlice lang;
    ByteSlice name;
    ByteSlice root;
    ByteSlice command;
    ByteSlice log;
    u64 pending_count;
    u32 caps;
    LspEncoding enc;
    LspSyncKind sync;
    bool save_notify;
    bool save_text;
    bool io_dead;
} LspServerInfo;

typedef struct {
    bool used;
    ByteSlice lang;
    ByteSlice command;
    u8 crashes;
    bool has_markers;
} LspConfigInfo;

/**
 * allocate an opaque empty LSP client state backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_create(Allocator allocator, Lsp** out_lsp);

/**
 * bind host document, ui, and edit callbacks to an LSP client instance.
 */
void lsp_set_port(Lsp* lsp, LspHostPort port);

/**
 * defer or resume automatic server synchronization while batching config reloads.
 */
void lsp_set_defer_sync(Lsp* lsp, bool defer);

/**
 * terminate all running servers, release owned allocations, and free lsp; ignores null.
 */
void lsp_destroy(Lsp* lsp);

/**
 * return true when the build includes live LSP protocol support.
 */
bool lsp_supported(void);
