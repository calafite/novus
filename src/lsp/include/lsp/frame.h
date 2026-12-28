/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#pragma once

#include "core/pages.h"
#include "core/types.h"

constexpr u64 LSP_MESSAGE_MAX = 64ULL * 1024ULL * 1024ULL;
constexpr u64 LSP_HEADER_MAX = 1024;

typedef enum : u8 {
    LSP_FRAME_NEED_MORE = 0,
    LSP_FRAME_READY,
    LSP_FRAME_ERR_HEADER,
    LSP_FRAME_ERR_TOO_LARGE,
} LspFrameStatus;

typedef struct {
    u64 body_off;
    u64 body_len;
} LspFrame;

/**
 * parse one Content-Length frame starting at offset inside in.
 *
 * header names are matched case-insensitively and unknown headers are ignored. malformed or
 * oversized headers return an error immediately. LSP_FRAME_NEED_MORE leaves out untouched.
 */
LspFrameStatus lsp_frame_parse(const PageList* in, u64 offset, LspFrame* out);

/**
 * append the Content-Length header prefix for a body of body_len bytes.
 */
[[nodiscard]] ExecStatus lsp_frame_write_header(PageList* out, u64 body_len);
