/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-27
 */
#include "config/toml_doc.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

/**
 * return false because this build disables TOML parsing support.
 */
[[nodiscard]] bool toml_supported(void) {
    return false;
}

/**
 * perform no setup when TOML parsing support is disabled.
 */
void toml_runtime_init(void) {
}

/**
 * reject parsing and report that TOML support was not compiled in.
 */
[[nodiscard]] ExecStatus toml_doc_parse(TomlDoc* document, ByteSlice source, TomlError* out_error) {
    assert(document != nullptr);
    assert(out_error != nullptr);
    static_cast(void, source);
    ByteSlice text = SLICE_LIT("toml support not built");
    *out_error = (TomlError){ .kind = TOML_ERR_UNSUPPORTED, .text_len = narrow_u32(text.len) };
    core_memcpy(out_error->text, text.ptr, text.len);
    toml_doc_clear(document);
    return STATUS_ERR_INVALID;
}
