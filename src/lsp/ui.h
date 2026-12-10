/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-10
 */

#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/lsp.h"

#include <stdint.h>

constexpr uint32_t LSP_HOVER_MAX_BYTES = 16384;
constexpr uint32_t LSP_HOVER_MAX_LINES = 400;
constexpr uint32_t LSP_HOVER_WRAP_COLS = 78;
constexpr uint32_t LSP_SIGNATURE_MAX_BYTES = 512;
constexpr uint32_t LSP_NAV_MAX_TARGETS = 1000;
constexpr uint32_t LSP_EDITS_MAX = 100000;
constexpr uint32_t LSP_ACTIONS_MAX = 200;

/*
 * A request of a feature that is superseded by a newer one of its kind: the pending id, the
 * buffer it was issued for and its kind, which together identify the entry in the server's
 * table. id 0 means none.
 */
typedef struct {
    uint64_t id;
    uint32_t buffer;
    LspReqKind kind;
} LspInflight;

typedef struct {
    HeapBuf text;
    HeapBuf styles;
    uint32_t scroll;
    bool open;
    bool truncated;
} LspHover;

typedef struct {
    HeapBuf text;
    uint32_t hl_start;
    uint32_t hl_end;
    bool open;
} LspSignature;

/* the code actions of the last request, each kept as serialized JSON. */
typedef struct {
    HeapBuf json;
    HeapBuf spans;
    uint32_t buffer;
    uint32_t doc_version;
    bool valid;
} LspActions;

typedef struct {
    uint64_t pos;
    uint32_t buffer;
    uint32_t doc_version;
    bool valid;
} LspRenameTarget;

typedef struct {
    LspHover hover;
    LspSignature sig;
    LspActions actions;
    LspRenameTarget rename;
    LspInflight hover_req;
    LspInflight nav_req;
    LspInflight comp_req;
    LspInflight sig_req;
    LspInflight hint_req;
    LspInflight sym_req;
    LspInflight sem_req;
    uint64_t virt_epoch;
} LspUi;

void lsp_ui_init(LspUi* ui);
void lsp_ui_destroy(LspUi* ui);

void lsp_ui_close_hover(LspUi* ui);
void lsp_ui_close_signature(LspUi* ui);
void lsp_ui_close_all(LspUi* ui);
bool lsp_ui_any_open(const LspUi* ui);
