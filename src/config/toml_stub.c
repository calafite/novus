#include "config/toml_doc.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

bool toml_supported(void) {
    return false;
}

void toml_runtime_init(void) {}

[[nodiscard]] ExecStatus toml_doc_parse(TomlDoc* doc, ByteSlice src, TomlError* err) {
    assert(doc != nullptr);
    (void)src;
    ByteSlice text = slice_from_cstr("toml support not built");
    *err = (TomlError){ .kind = TOML_ERR_UNSUPPORTED, .text_len = u32_from_u64(text.len) };
    core_memcpy(err->text, text.ptr, text.len);
    doc->nodes.len = 0;
    doc->pool.len = 0;
    return STATUS_ERR_INVALID;
}
