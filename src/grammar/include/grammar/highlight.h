/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"

constexpr u32 GHL_INTERVAL_MAX = 1U << 18;
constexpr u32 GHL_TEXT_MAX = 1024;

/**
 * resolve a Tree-sitter capture name to a token kind by its longest dotted prefix.
 *
 * names starting with an underscore or lacking a mapping are returned inactive.
 * punctuation maps to plain inactive text, whereas none is active and resets earlier spans.
 *
 * @param name capture name slice without the leading at sign
 * @return mapped token kind and active flag
 */
[[nodiscard]] CaptureMap ghl_capture_map(ByteSlice name);
