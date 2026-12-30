/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-30
 */
#pragma once

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "msgbuf.h"
#include "tree.h"
#include "workspace_internal.h"

#include <assert.h>

/**
 * lazily allocate a ByteBuffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static inline ExecStatus tree_ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * returns whether dotfiles are configured to appear in the file tree.
 *
 * @param workspace active workspace, must not be null.
 * @return true when hidden entries should be listed.
 */
[[nodiscard]] static inline bool tree_show_all(const Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->options.ui.tree_hidden;
}

/**
 * appends text to a message buffer, replacing invalid or control sequences
 * with question marks.
 *
 * @param message destination message buffer, must not be null.
 * @param text source bytes to sanitize and append.
 */
void tree_append_clean(MsgBuf* message, ByteSlice text);

/**
 * formats and publishes a status or error message containing a sanitized
 * filename or path fragment.
 *
 * @param workspace active workspace, must not be null.
 * @param head literal prefix text, must not be null.
 * @param name untrusted path or name bytes to sanitize.
 * @param tail literal suffix text, must not be null.
 * @param is_error true to publish as an error message.
 */
void tree_say(
    Workspace* workspace,
    const char* head,
    ByteSlice name,
    const char* tail,
    bool is_error
);

/**
 * reports non-OOM failures as workspace error messages while propagating OOM.
 *
 * @param workspace active workspace, must not be null.
 * @param status failing status to evaluate.
 * @param text human-readable error message for non-OOM failures.
 * @return out-of-memory status unchanged, or success for handled errors.
 */
[[nodiscard]] ExecStatus tree_soft_error(Workspace* workspace, ExecStatus status, const char* text);

/**
 * opens the add-entry prompt prefilled with the selected directory prefix.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path construction, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus tree_add_prompt(Workspace* workspace, Arena* scratch);

/**
 * validates the selected entry and opens the rename prompt prefilled with its
 * relative path.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_rename_prompt(Workspace* workspace, Arena* scratch);

/**
 * validates the selected entry, builds its confirmation label, and opens the
 * delete prompt.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_delete_prompt(Workspace* workspace, Arena* scratch);

/**
 * confirm a tree prompt while injecting a publication race for unit coverage.
 *
 * @param workspace active workspace with an open tree prompt
 * @param scratch scratch arena for filesystem work
 * @param hook callback invoked immediately before no-replace publication
 * @param context opaque callback state
 * @return success or the prompt action status
 */
[[nodiscard]] ExecStatus tree_prompt_confirm_hook(
    Workspace* workspace,
    Arena* scratch,
    FsPublishHook hook,
    void* context
);
