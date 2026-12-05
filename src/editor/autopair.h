#pragma once

#include "core/types.h"
#include "editor/editor.h"

#include <stdint.h>

/*
 * Types one scalar at every cursor of an Insert-mode edit, balancing pairs: an opener inserts
 * its closer too, a closer over the same closer is skipped, quotes pair only before whitespace, a
 * closer or the end of the line and after a non-word character, and an opener typed over
 * selections kept from Select mode surrounds them. Everything is one sweep per keystroke inside
 * the open insert group. With auto_pairs off, or for a scalar that is no pair character, it
 * inserts the scalar as ins_text does. Pasted text never comes through here.
 */
[[nodiscard]] ExecStatus autopair_type(EditCtx* ed, uint32_t scalar);

/*
 * Enter: between an opener of ([{ and its closer it opens an indented blank line with the closer
 * on a line of its own; anywhere else, or with auto_pairs off, it inserts a line break.
 */
[[nodiscard]] ExecStatus autopair_newline(EditCtx* ed);

/* True when auto_pairs is on and the cursor at head sits between an opener and its closer. */
bool autopair_enclosed(const EditCtx* ed, uint64_t head);
