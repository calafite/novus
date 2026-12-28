/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"
#include "editor/editor.h"

/**
 * inserts a typed scalar across all active cursors while applying automatic
 * pair balancing. opening delimiters insert matching closers, closers skip over
 * an identical following delimiter, quotes pair only at word boundaries before
 * whitespace, closers, or line endings, and openers typed over active selections
 * from select mode wrap each selection. falls back to plain insertion when
 * automatic pairing is disabled or the scalar is not a pair delimiter.
 *
 * @param edit active edit context, must not be null.
 * @param scalar unicode scalar value typed by the user.
 * @return success on completion, or an insertion or selection update error.
 */
[[nodiscard]] ExecStatus autopair_type(EditCtx* edit, u32 scalar);

/**
 * inserts a newline across all active cursors. when automatic pairing is
 * enabled and a cursor sits between a matching bracket pair, opens an indented
 * inner line and places the closing bracket on the following line at the outer
 * indentation level.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or an insertion or selection update error.
 */
[[nodiscard]] ExecStatus autopair_newline(EditCtx* edit);

/**
 * reports whether automatic pairing is enabled and the given cursor offset
 * sits directly between a configured opening delimiter and its matching closer.
 *
 * @param edit active edit context, must not be null.
 * @param head byte offset of the cursor to inspect.
 * @return true when the offset is immediately enclosed by a matching pair.
 */
bool autopair_enclosed(const EditCtx* edit, u64 head);
