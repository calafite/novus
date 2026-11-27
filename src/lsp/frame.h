#pragma once

#include "core/pages.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint64_t LSP_MESSAGE_MAX = 64ULL * 1024ULL * 1024ULL;
constexpr uint64_t LSP_HEADER_MAX = 1024;

typedef enum : uint8_t {
    LSP_FRAME_NEED_MORE = 0,
    LSP_FRAME_READY,
    LSP_FRAME_ERR_HEADER,
    LSP_FRAME_ERR_TOO_LARGE,
} LspFrameStatus;

/* body_off is absolute in the list; the frame ends at body_off + body_len. */
typedef struct {
    uint64_t body_off;
    uint64_t body_len;
} LspFrame;

/*
 * Parses one Content-Length frame starting at off. Header names are case-insensitive,
 * Content-Type and unknown headers are ignored, and a header block that cannot belong to a
 * frame (no length, a bad or repeated length, a line without a colon, more than
 * LSP_HEADER_MAX bytes) is an error, as is a body above LSP_MESSAGE_MAX, which is rejected as
 * soon as its length is known. NEED_MORE leaves out untouched.
 */
LspFrameStatus lsp_frame_parse(const PageList* in, uint64_t off, LspFrame* out);

/* Prepends the header for a body of the given length to a list that will receive the body. */
[[nodiscard]] ExecStatus lsp_frame_write_header(PageList* out, uint64_t body_len);
