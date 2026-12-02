#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/lsp.h"

#include <stdint.h>

constexpr uint32_t LSP_HOVER_MAX_BYTES = 16384;
constexpr uint32_t LSP_SIGNATURE_MAX_BYTES = 512;
constexpr uint32_t LSP_COMPLETION_MAX_ITEMS = 2000;
constexpr uint32_t LSP_COMPLETION_MAX_STRING_BYTES = 4U * 1024U * 1024U;
constexpr uint32_t LSP_COMPLETION_EXTRA_MAX = 32;
constexpr uint32_t LSP_COMPLETION_ROWS = 10;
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
    uint32_t scroll;
    bool open;
} LspHover;

/*
 * One completion candidate. Strings live in LspCompletion.strings. back and fwd are the bytes
 * before and after the cursor the item's edit replaces, measured on the line the request was
 * made on; text is what replaces them. extra_off and extra_count select entries of
 * LspCompletion.extras.
 */
typedef struct {
    uint32_t label_off;
    uint32_t label_len;
    uint32_t detail_off;
    uint32_t detail_len;
    uint32_t filter_off;
    uint32_t filter_len;
    uint32_t text_off;
    uint32_t text_len;
    uint32_t back;
    uint32_t fwd;
    uint32_t extra_off;
    uint32_t extra_count;
    uint8_t kind;
} LspCompItem;

typedef struct {
    LspPos start;
    LspPos end;
    uint32_t text_off;
    uint32_t text_len;
} LspCompExtra;

typedef struct {
    uint32_t item;
    int32_t score;
} LspCompMatch;

/*
 * line_start is where the request's line began, kept current through every change, and req_col
 * the cursor's byte offset on it at request time, so the bytes typed since are the cursor's
 * column now minus req_col. word_back is how much identifier text lay before the cursor then.
 */
typedef struct {
    HeapBuf strings;
    HeapBuf items;
    HeapBuf extras;
    HeapBuf matches;
    uint64_t line_start;
    uint32_t buffer;
    uint32_t req_col;
    uint32_t word_back;
    uint32_t selected;
    uint32_t scroll;
    bool incomplete;
    bool open;
} LspCompletion;

typedef struct {
    HeapBuf text;
    uint32_t hl_start;
    uint32_t hl_end;
    bool open;
} LspSignature;

/* The code actions of the last request, each kept as serialized JSON. */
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
    LspCompletion comp;
    LspSignature sig;
    LspActions actions;
    LspRenameTarget rename;
    LspInflight hover_req;
    LspInflight nav_req;
    LspInflight comp_req;
    LspInflight sig_req;
    LspInflight hint_req;
    LspInflight sym_req;
    uint64_t virt_epoch;
    bool comp_manual;
} LspUi;

void lsp_ui_init(LspUi* ui);
void lsp_ui_destroy(LspUi* ui);

void lsp_ui_close_hover(LspUi* ui);
void lsp_ui_close_completion(LspUi* ui);
void lsp_ui_close_signature(LspUi* ui);
void lsp_ui_close_all(LspUi* ui);
bool lsp_ui_any_open(const LspUi* ui);

uint64_t lsp_comp_item_count(const LspCompletion* comp);
const LspCompItem* lsp_comp_items(const LspCompletion* comp);
uint64_t lsp_comp_match_count(const LspCompletion* comp);
const LspCompMatch* lsp_comp_matches(const LspCompletion* comp);
ByteSlice lsp_comp_string(const LspCompletion* comp, uint32_t off, uint32_t len);
