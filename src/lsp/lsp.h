/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#pragma once

#include "core/mem.h"
#include "core/pages.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "lsp/diag.h"
#include "lsp/encoding.h"
#include "lsp/mirror.h"
#include "lsp/overlay.h"

#include <stdint.h>

constexpr uint32_t LSP_SERVERS_MAX = 8;
constexpr uint32_t LSP_CONFIGS_MAX = 32;
constexpr uint32_t LSP_POLL_CAP = 3U * LSP_SERVERS_MAX;
constexpr uint32_t LSP_PENDING_MAX = 256;
constexpr uint32_t LSP_STDERR_LOG_CAP = 16384;
constexpr uint32_t LSP_MARKER_MAX = 64;
constexpr uint32_t LSP_MARKERS_MAX = 8;
constexpr uint32_t LSP_CRASH_RETRY_MAX = 3;
constexpr uint32_t LSP_SEM_LEGEND_MAX = 128;
constexpr uint64_t LSP_RESTART_BACKOFF_NS = 2ULL * 1000000000ULL;
constexpr uint64_t LSP_OUT_MAX_BYTES = 256ULL * 1024ULL * 1024ULL;

typedef enum : uint8_t {
    LSP_DOC_NONE = 0,
    LSP_DOC_PENDING,
    LSP_DOC_OPEN,
} LspDocState;

/*
 * The language server state of one buffer. server is the slot index plus one (0 when none);
 * state is PENDING while that server has not finished its handshake, and OPEN once the server
 * holds the document and the mirror tracks what it was sent. version is the one of the last
 * didOpen or didChange sent and never decreases for the life of the buffer.
 */
typedef struct {
    LspMirror mirror;
    LspDiagSet diags;
    LspHints hints;
    LspSymbols symbols;
    LspSemanticTokens sem_tokens;
    HeapBuf uri;
    uint32_t version;
    uint8_t server;
    LspDocState state;
    bool crashed;
} LspDoc;

void lsp_doc_init(LspDoc* doc);
void lsp_doc_destroy(LspDoc* doc);

typedef enum : uint8_t {
    LSP_SRV_FREE = 0,
    LSP_SRV_STARTING,
    LSP_SRV_RUNNING,
    LSP_SRV_STOPPING,
} LspServerState;

typedef enum : uint8_t {
    LSP_SYNC_NONE = 0,
    LSP_SYNC_FULL,
    LSP_SYNC_INCREMENTAL,
} LspSyncKind;

/* What a request was issued for; the response is routed by a switch over this. */
typedef enum : uint8_t {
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

constexpr uint32_t LSP_CAP_HOVER = 1U << 0;
constexpr uint32_t LSP_CAP_DEFINITION = 1U << 1;
constexpr uint32_t LSP_CAP_REFERENCES = 1U << 2;
constexpr uint32_t LSP_CAP_COMPLETION = 1U << 3;
constexpr uint32_t LSP_CAP_SIGNATURE = 1U << 4;
constexpr uint32_t LSP_CAP_FORMATTING = 1U << 5;
constexpr uint32_t LSP_CAP_RENAME = 1U << 6;
constexpr uint32_t LSP_CAP_CODE_ACTION = 1U << 7;
constexpr uint32_t LSP_CAP_DECLARATION = 1U << 8;
constexpr uint32_t LSP_CAP_TYPE_DEFINITION = 1U << 9;
constexpr uint32_t LSP_CAP_IMPLEMENTATION = 1U << 10;
constexpr uint32_t LSP_CAP_RANGE_FORMATTING = 1U << 11;
constexpr uint32_t LSP_CAP_INLAY_HINT = 1U << 12;
constexpr uint32_t LSP_CAP_DOCUMENT_SYMBOL = 1U << 13;
constexpr uint32_t LSP_CAP_SEMANTIC_TOKENS = 1U << 14;

/*
 * A request awaiting its response. buffer is a BufferId's raw value and doc_version the
 * document version the request was issued against. aux is whatever the feature that issued the
 * request needs back with the answer, such as the byte offset it was made at. A cancelled entry
 * stays until the server answers so the late answer is dropped.
 */
typedef struct {
    uint64_t id;
    uint64_t aux;
    uint32_t buffer;
    uint32_t doc_version;
    LspReqKind kind;
    bool cancelled;
} LspPending;

typedef struct {
    LspServerState state;
    uint32_t config;
    HeapBuf root;
    HeapBuf command;
    HeapBuf name;
    HeapBuf settings;
    ChildProcess* proc;
    PageList* in;
    uint64_t in_off;
    PageList* out;
    uint64_t out_off;
    HeapBuf log;
    HeapBuf pending;
    HeapBuf completion_triggers;
    HeapBuf signature_triggers;
    uint64_t next_id;
    uint64_t started_ns;
    uint64_t deadline_ns;
    uint32_t caps;
    uint32_t sem_legend_len;
    uint8_t sem_legend[LSP_SEM_LEGEND_MAX];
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
    uint8_t lang_len;
    uint8_t crashes;
    uint8_t lang[GRAMMAR_NAME_MAX];
    HeapBuf command;
    HeapBuf markers;
    HeapBuf settings;
    uint64_t last_start_ns;
} LspConfig;

/*
 * settings is the JSON text of a language's server configuration (empty for none): it is sent
 * as initializationOptions and answers workspace/configuration. A server keeps the copy it was
 * started with. While defer_sync is set, configuration changes do not bind or unbind buffers;
 * the party that set it syncs once when done.
 */
typedef struct {
    LspConfig configs[LSP_CONFIGS_MAX];
    LspServer servers[LSP_SERVERS_MAX];
    bool defer_sync;
} Lsp;

void lsp_init(Lsp* lsp);

/* Kills and reaps every server without ceremony and frees all state. */
void lsp_destroy(Lsp* lsp);

bool lsp_supported(void);
