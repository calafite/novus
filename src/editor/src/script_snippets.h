/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-29
 */
#pragma once

#include "core/types.h"
#include "script/script_port.h"

/**
 * fill the port members that snippet scripting relies on: registration, the
 * read-only system primitives, and the buffer language lookup. the port context
 * must be the workspace.
 *
 * @param port port being assembled, must not be null.
 */
void script_snippets_bind(ScriptPort* port);

/**
 * remove a snippet definition and release its block. unknown ids are ignored.
 *
 * @param context workspace handle.
 * @param snippet_id registry definition identifier.
 */
void script_snippets_remove(void* context, u32 snippet_id);
