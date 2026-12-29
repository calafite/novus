/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "mruby_internal.h"
#include "mruby_prelude.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "script/script.h"
#include "script/script_port.h"

#include <mruby.h>
#include <mruby/array.h>
#include <mruby/class.h>
#include <mruby/compile.h>
#include <mruby/string.h>
#include <mruby/variable.h>

#include <string.h>

/**
 * read the non-negative @id integer instance variable from a wrapper object.
 *
 * @param mrb active mruby interpreter state.
 * @param self wrapper object owning @id.
 * @return extracted u32 identifier, or zero when negative or missing.
 */
static u32 receiver_id(mrb_state* mrb, mrb_value self) {
    mrb_value id_val = mrb_iv_get(mrb, self, mrb_intern_lit(mrb, "@id"));
    if (!mrb_integer_p(id_val)) {
        return 0U;
    }
    mrb_int raw = mrb_integer(id_val);
    if (raw < 0 || raw > static_cast(mrb_int, UINT32_MAX)) {
        return 0U;
    }
    return static_cast(u32, raw);
}

/**
 * construct a Ruby wrapper instance for klass passing a single u32 identifier.
 *
 * @param mrb active mruby interpreter state.
 * @param klass target Ruby class under Novus.
 * @param id buffer or view identifier forwarded to initialize.
 * @return newly allocated Ruby wrapper object.
 */
static mrb_value wrap_id(mrb_state* mrb, struct RClass* klass, u32 id) {
    mrb_value id_val = mrb_int_value(mrb, static_cast(mrb_int, id));
    return mrb_obj_new(mrb, klass, 1, &id_val);
}

/**
 * extract a byte slice from a Ruby Symbol or String event name.
 *
 * @param mrb active mruby interpreter state.
 * @param event_value symbol or string object.
 * @param out_name non-null output receiving the borrowed name slice.
 * @return true when event_value is a Symbol or String.
 */
static bool event_name_slice(mrb_state* mrb, mrb_value event_value, ByteSlice* out_name) {
    if (mrb_symbol_p(event_value)) {
        mrb_int length = 0;
        const char* raw = mrb_sym_name_len(mrb, mrb_symbol(event_value), &length);
        *out_name = slice_from_mrb(raw, length);
        return true;
    }
    if (mrb_string_p(event_value)) {
        *out_name = slice_from_mrb(RSTRING_PTR(event_value), RSTRING_LEN(event_value));
        return true;
    }
    return false;
}

/**
 * convert a temporary ByteBuffer to an mruby String and release the buffer.
 *
 * @param mrb active mruby interpreter state.
 * @param temp temporary byte buffer to consume and destroy.
 * @param status port callback status to verify.
 * @param err_msg error message raised when status fails.
 * @return string copied from temp on success.
 */
static mrb_value finish_str_buf(
    mrb_state* mrb,
    ByteBuffer* temp,
    ExecStatus status,
    const char* err_msg
) {
    if (status != STATUS_OK) {
        byte_buffer_destroy(temp);
        return raise_host_error(mrb, err_msg);
    }
    mrb_value result = str_from_slice(mrb, byte_buffer_slice(temp));
    byte_buffer_destroy(temp);
    return result;
}

/**
 * query metadata for buffer_id or raise a Ruby error on failure.
 *
 * @param mrb active mruby interpreter state.
 * @param vm active scripting runtime.
 * @param buffer_id target buffer id, or zero for focused.
 * @param out_info non-null output receiving buffer metadata.
 * @return true on success, false after raising a Ruby exception.
 */
static bool fetch_buf_info(
    mrb_state* mrb,
    ScriptVm* vm,
    u32 buffer_id,
    ScriptBufferInfo* out_info
) {
    if (vm->port.buffer.info(vm->port.context, buffer_id, out_info) != STATUS_OK) {
        static_cast(void, raise_host_error(mrb, "failed to read buffer info"));
        return false;
    }
    return true;
}

/**
 * implement Novus.message(text) forwarding to the host message callback.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_message(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_get_args(mrb, "s", &raw, &length);
    ScriptVm* vm = vm_from_mrb(mrb);
    vm->port.ui.post_message(vm->port.context, slice_from_mrb(raw, length));
    return mrb_nil_value();
}

/**
 * implement Novus.error(text) forwarding to the host error callback.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_error(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_get_args(mrb, "s", &raw, &length);
    ScriptVm* vm = vm_from_mrb(mrb);
    vm->port.ui.post_error(vm->port.context, slice_from_mrb(raw, length));
    return mrb_nil_value();
}

/**
 * implement Novus.exec(command) executing an ex command via the host port.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return true when the command succeeds.
 */
static mrb_value rb_exec(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_get_args(mrb, "s", &raw, &length);
    ScriptVm* vm = vm_from_mrb(mrb);
    if (vm->port.host.run_ex(vm->port.context, slice_from_mrb(raw, length)) != STATUS_OK) {
        return raise_host_error(mrb, "command execution failed");
    }
    return mrb_true_value();
}

/**
 * implement Novus.buffer returning the focused Novus::Buffer.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return Novus::Buffer wrapping the focused buffer id.
 */
static mrb_value rb_novus_buffer(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    ScriptVm* vm = vm_from_mrb(mrb);
    ScriptBufferInfo info = { 0 };
    if (!fetch_buf_info(mrb, vm, 0U, &info)) {
        return mrb_nil_value();
    }
    return wrap_id(mrb, vm->buffer_cls, info.id);
}

/**
 * implement Novus.buffers returning an Array of all live Novus::Buffer objects.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return array of Novus::Buffer wrappers.
 */
static mrb_value rb_novus_buffers(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    ScriptVm* vm = vm_from_mrb(mrb);
    ByteBuffer* raw_ids = nullptr;
    if (byte_buffer_create(vm->allocator, 0U, &raw_ids) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    if (vm->port.buffer.list_ids(vm->port.context, raw_ids) != STATUS_OK) {
        byte_buffer_destroy(raw_ids);
        return raise_host_error(mrb, "failed to list buffers");
    }
    ByteSlice bytes = byte_buffer_slice(raw_ids);
    u64 count = bytes.len / sizeof(u32);
    mrb_value list = mrb_ary_new_capa(mrb, static_cast(mrb_int, count));
    for (u64 index = 0U; index < count; index += 1U) {
        u32 id = 0U;
        memcpy(&id, bytes.ptr + index * sizeof(u32), sizeof(u32));
        mrb_ary_push(mrb, list, wrap_id(mrb, vm->buffer_cls, id));
    }
    byte_buffer_destroy(raw_ids);
    return list;
}

/**
 * implement Novus.view returning the focused Novus::View.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return Novus::View wrapping the focused view id.
 */
static mrb_value rb_novus_view(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 view_id = vm->port.view.focused_view_id(vm->port.context);
    return wrap_id(mrb, vm->view_cls, view_id);
}

/**
 * implement Novus.open(path) opening or focusing a file and returning its Buffer.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return Novus::Buffer for the opened or reused file.
 */
static mrb_value rb_novus_open(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_get_args(mrb, "s", &raw, &length);
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 buffer_id = 0U;
    ExecStatus status =
        vm->port.buffer.open_file(vm->port.context, slice_from_mrb(raw, length), &buffer_id);
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "failed to open file");
    }
    return wrap_id(mrb, vm->buffer_cls, buffer_id);
}

/**
 * implement Novus.scratch(title, text = "") creating a scratch buffer wrapper.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return Novus::Buffer for the created scratch buffer.
 */
static mrb_value rb_novus_scratch(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* title_raw = nullptr;
    mrb_int title_len = 0;
    const char* text_raw = "";
    mrb_int text_len = 0;
    mrb_get_args(mrb, "s|s", &title_raw, &title_len, &text_raw, &text_len);
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 buffer_id = 0U;
    ExecStatus status = vm->port.ui.open_scratch(
        vm->port.context, slice_from_mrb(title_raw, title_len), slice_from_mrb(text_raw, text_len),
        &buffer_id
    );
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "failed to open scratch buffer");
    }
    return wrap_id(mrb, vm->buffer_cls, buffer_id);
}

/**
 * read text from buffer_id into a new mruby String.
 *
 * @param mrb active mruby interpreter state.
 * @param vm active scripting runtime.
 * @param buffer_id target buffer id, or zero for focused.
 * @return string containing the full buffer contents.
 */
static mrb_value read_buf_text(mrb_state* mrb, ScriptVm* vm, u32 buffer_id) {
    ByteBuffer* temp = nullptr;
    if (byte_buffer_create(vm->allocator, 0U, &temp) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    ExecStatus status = vm->port.buffer.text(vm->port.context, buffer_id, vm->allocator, temp);
    return finish_str_buf(mrb, temp, status, "failed to read buffer text");
}

/**
 * read the path of buffer_id into a new mruby String.
 *
 * @param mrb active mruby interpreter state.
 * @param vm active scripting runtime.
 * @param buffer_id target buffer id, or zero for focused.
 * @return string containing the buffer path.
 */
static mrb_value read_buf_path(mrb_state* mrb, ScriptVm* vm, u32 buffer_id) {
    ByteBuffer* temp = nullptr;
    if (byte_buffer_create(vm->allocator, 0U, &temp) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    ExecStatus status = vm->port.buffer.path(vm->port.context, buffer_id, temp);
    return finish_str_buf(mrb, temp, status, "failed to read buffer path");
}

/**
 * implement Novus.buffer_text returning the focused buffer contents as a String.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return string value containing the buffer text.
 */
static mrb_value rb_buffer_text(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    return read_buf_text(mrb, vm_from_mrb(mrb), 0U);
}

/**
 * implement Novus.buffer_path returning the focused buffer path as a String.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return string value containing the buffer path.
 */
static mrb_value rb_buffer_path(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    return read_buf_path(mrb, vm_from_mrb(mrb), 0U);
}

/**
 * implement Novus.buffer_line_count returning the focused buffer line count.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return integer line count.
 */
static mrb_value rb_line_count(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    ScriptVm* vm = vm_from_mrb(mrb);
    ScriptBufferInfo info = { 0 };
    if (!fetch_buf_info(mrb, vm, 0U, &info)) {
        return mrb_nil_value();
    }
    return mrb_int_value(mrb, static_cast(mrb_int, info.lines));
}

/**
 * implement Novus.buffer_insert(offset, text) inserting UTF-8 bytes into the buffer.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_buffer_insert(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    mrb_int offset = 0;
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_get_args(mrb, "is", &offset, &raw, &length);
    if (offset < 0) {
        return raise_host_error(mrb, "offset must be non-negative");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    ScriptTextEdit edit = {
        .start = static_cast(u64, offset),
        .end = static_cast(u64, offset),
        .text = slice_from_mrb(raw, length),
    };
    if (vm->port.buffer.apply_edits(vm->port.context, 0U, &edit, 1U) != STATUS_OK) {
        return raise_host_error(mrb, "buffer insert failed");
    }
    return mrb_nil_value();
}

/**
 * implement Novus.buffer_delete(start, length) removing bytes from the focused buffer.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_buffer_delete(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    mrb_int start = 0;
    mrb_int length = 0;
    mrb_get_args(mrb, "ii", &start, &length);
    if (start < 0 || length < 0) {
        return raise_host_error(mrb, "range must be non-negative");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    u64 start_u = static_cast(u64, start);
    u64 len_u = static_cast(u64, length);
    if (start_u > UINT64_MAX - len_u) {
        return raise_host_error(mrb, "range overflow");
    }
    ScriptTextEdit edit = {
        .start = start_u,
        .end = start_u + len_u,
        .text = slice_empty(),
    };
    if (vm->port.buffer.apply_edits(vm->port.context, 0U, &edit, 1U) != STATUS_OK) {
        return raise_host_error(mrb, "buffer delete failed");
    }
    return mrb_nil_value();
}

/**
 * implement Novus.cursor_offset returning the primary cursor byte offset.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return integer byte offset.
 */
static mrb_value rb_cursor_offset(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    ScriptVm* vm = vm_from_mrb(mrb);
    u64 offset = vm->port.view.cursor_offset(vm->port.context, 0U);
    return mrb_int_value(mrb, static_cast(mrb_int, offset));
}

/**
 * implement Novus.command(name, &block) registering a custom ex command.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_command(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* raw = nullptr;
    mrb_int length = 0;
    mrb_value block = mrb_nil_value();
    mrb_get_args(mrb, "s&", &raw, &length, &block);
    if (mrb_nil_p(block)) {
        return raise_host_error(mrb, "Novus.command requires a block");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 callback_id = 0U;
    if (script_store_cb(vm, block, &callback_id) != STATUS_OK) {
        return raise_host_error(mrb, "failed to store command callback");
    }
    ExecStatus status =
        vm->port.host.register_command(vm->port.context, slice_from_mrb(raw, length), callback_id);
    if (status != STATUS_OK) {
        script_vm_release_callback(vm, callback_id);
        return raise_host_error(mrb, "failed to register command");
    }
    return mrb_nil_value();
}

/**
 * implement Novus.on(event_sym, &block) subscribing to a workspace lifecycle event.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_on(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    mrb_value event_value = mrb_nil_value();
    mrb_value block = mrb_nil_value();
    mrb_get_args(mrb, "o&", &event_value, &block);
    ByteSlice event_name = slice_empty();
    if (!event_name_slice(mrb, event_value, &event_name)) {
        return raise_host_error(mrb, "Novus.on expects a symbol or string event name");
    }
    if (mrb_nil_p(block)) {
        return raise_host_error(mrb, "Novus.on requires a block");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 callback_id = 0U;
    if (script_store_cb(vm, block, &callback_id) != STATUS_OK) {
        return raise_host_error(mrb, "failed to store event callback");
    }
    ExecStatus status = vm->port.host.subscribe_event(vm->port.context, event_name, callback_id);
    if (status != STATUS_OK) {
        script_vm_release_callback(vm, callback_id);
        return raise_host_error(mrb, "failed to subscribe to event");
    }
    return mrb_nil_value();
}

/**
 * implement Novus.open_scratch(title, text) presenting text in a scratch buffer.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver module object.
 * @return nil.
 */
static mrb_value rb_open_scratch(mrb_state* mrb, mrb_value self) {
    static_cast(void, self);
    const char* title_raw = nullptr;
    mrb_int title_len = 0;
    const char* text_raw = nullptr;
    mrb_int text_len = 0;
    mrb_get_args(mrb, "ss", &title_raw, &title_len, &text_raw, &text_len);
    ScriptVm* vm = vm_from_mrb(mrb);
    ExecStatus status = vm->port.ui.open_scratch(
        vm->port.context, slice_from_mrb(title_raw, title_len), slice_from_mrb(text_raw, text_len),
        nullptr
    );
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "failed to open scratch buffer");
    }
    return mrb_nil_value();
}

/**
 * implement Novus::Buffer#path.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Buffer object.
 * @return buffer path string.
 */
static mrb_value rb_buf_path(mrb_state* mrb, mrb_value self) {
    return read_buf_path(mrb, vm_from_mrb(mrb), receiver_id(mrb, self));
}

/**
 * implement Novus::Buffer#text.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Buffer object.
 * @return full buffer text string.
 */
static mrb_value rb_buf_text(mrb_state* mrb, mrb_value self) {
    return read_buf_text(mrb, vm_from_mrb(mrb), receiver_id(mrb, self));
}

/**
 * implement Novus::Buffer#dirty?.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Buffer object.
 * @return true when the buffer has unsaved edits.
 */
static mrb_value rb_buf_dirty(mrb_state* mrb, mrb_value self) {
    ScriptVm* vm = vm_from_mrb(mrb);
    ScriptBufferInfo info = { 0 };
    if (!fetch_buf_info(mrb, vm, receiver_id(mrb, self), &info)) {
        return mrb_nil_value();
    }
    return mrb_bool_value(info.dirty);
}

/**
 * implement Novus::Buffer#bytesize.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Buffer object.
 * @return buffer byte length.
 */
static mrb_value rb_buf_bytesize(mrb_state* mrb, mrb_value self) {
    ScriptVm* vm = vm_from_mrb(mrb);
    ScriptBufferInfo info = { 0 };
    if (!fetch_buf_info(mrb, vm, receiver_id(mrb, self), &info)) {
        return mrb_nil_value();
    }
    return mrb_int_value(mrb, static_cast(mrb_int, info.bytes));
}

/**
 * implement Novus::Buffer#line_count.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Buffer object.
 * @return buffer line count.
 */
static mrb_value rb_buf_lines(mrb_state* mrb, mrb_value self) {
    ScriptVm* vm = vm_from_mrb(mrb);
    ScriptBufferInfo info = { 0 };
    if (!fetch_buf_info(mrb, vm, receiver_id(mrb, self), &info)) {
        return mrb_nil_value();
    }
    return mrb_int_value(mrb, static_cast(mrb_int, info.lines));
}

/**
 * implement Novus::Buffer#line(idx).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Buffer object.
 * @return line text excluding trailing LF.
 */
static mrb_value rb_buf_line(mrb_state* mrb, mrb_value self) {
    mrb_int line_idx = 0;
    mrb_get_args(mrb, "i", &line_idx);
    if (line_idx < 0) {
        return raise_host_error(mrb, "line index must be non-negative");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    ByteBuffer* temp = nullptr;
    if (byte_buffer_create(vm->allocator, 0U, &temp) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    ExecStatus status = vm->port.buffer.line_text(
        vm->port.context, receiver_id(mrb, self), static_cast(u64, line_idx), temp
    );
    return finish_str_buf(mrb, temp, status, "failed to read buffer line");
}

/**
 * implement Novus::Buffer#slice(start, len).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Buffer object.
 * @return requested byte slice as a Ruby String.
 */
static mrb_value rb_buf_slice(mrb_state* mrb, mrb_value self) {
    mrb_int start = 0;
    mrb_int length = 0;
    mrb_get_args(mrb, "ii", &start, &length);
    if (start < 0 || length < 0) {
        return raise_host_error(mrb, "slice range must be non-negative");
    }
    u64 start_u = static_cast(u64, start);
    u64 len_u = static_cast(u64, length);
    if (start_u > UINT64_MAX - len_u) {
        return raise_host_error(mrb, "slice range overflow");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    ByteBuffer* temp = nullptr;
    if (byte_buffer_create(vm->allocator, 0U, &temp) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    ByteRange range = range_new(byte_offset(start_u), byte_offset(start_u + len_u));
    ExecStatus status =
        vm->port.buffer.slice(vm->port.context, receiver_id(mrb, self), range, temp);
    return finish_str_buf(mrb, temp, status, "failed to slice buffer");
}

/**
 * unpack a Ruby [start, end, text] edit tuple into ScriptTextEdit.
 *
 * @param item array element to validate and decode.
 * @param out_edit non-null output receiving decoded edit fields.
 * @return true when item is a valid three-element edit tuple.
 */
static bool unpack_edit_tuple(mrb_value item, ScriptTextEdit* out_edit) {
    if (!mrb_array_p(item) || RARRAY_LEN(item) != 3) {
        return false;
    }
    const mrb_value* elems = RARRAY_PTR(item);
    if (!mrb_integer_p(elems[0]) || !mrb_integer_p(elems[1])) {
        return false;
    }
    if (!mrb_string_p(elems[2])) {
        return false;
    }
    mrb_int start = mrb_integer(elems[0]);
    mrb_int end = mrb_integer(elems[1]);
    if (start < 0 || end < start) {
        return false;
    }
    out_edit->start = static_cast(u64, start);
    out_edit->end = static_cast(u64, end);
    out_edit->text = slice_from_mrb(RSTRING_PTR(elems[2]), RSTRING_LEN(elems[2]));
    return true;
}

/**
 * implement Novus::Buffer#apply_edits(edits) applying a batch as one undo group.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Buffer object.
 * @return nil.
 */
static mrb_value rb_buf_apply(mrb_state* mrb, mrb_value self) {
    mrb_value arr = mrb_nil_value();
    mrb_get_args(mrb, "A", &arr);
    mrb_int count_i = RARRAY_LEN(arr);
    if (count_i == 0) {
        return mrb_nil_value();
    }
    if (count_i > static_cast(mrb_int, UINT32_MAX)) {
        return raise_host_error(mrb, "too many edits");
    }
    u32 count = static_cast(u32, count_i);
    ScriptVm* vm = vm_from_mrb(mrb);
    u64 bytes = static_cast(u64, count) * static_cast(u64, sizeof(ScriptTextEdit));
    void* raw = nullptr;
    if (allocator_alloc(vm->allocator, bytes, alignof(ScriptTextEdit), &raw) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    ScriptTextEdit* edits = reinterpret_cast(ScriptTextEdit*, raw);
    for (u32 index = 0U; index < count; index += 1U) {
        if (!unpack_edit_tuple(RARRAY_PTR(arr)[index], &edits[index])) {
            allocator_free(vm->allocator, raw, bytes);
            return raise_host_error(mrb, "invalid edit tuple");
        }
    }
    ExecStatus status =
        vm->port.buffer.apply_edits(vm->port.context, receiver_id(mrb, self), edits, count);
    allocator_free(vm->allocator, raw, bytes);
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "buffer edit failed");
    }
    return mrb_nil_value();
}

/**
 * implement Novus::Buffer#save(force = false).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver Buffer object.
 * @return true on success.
 */
static mrb_value rb_buf_save(mrb_state* mrb, mrb_value self) {
    mrb_bool force = false;
    mrb_get_args(mrb, "|b", &force);
    ScriptVm* vm = vm_from_mrb(mrb);
    ExecStatus status = vm->port.buffer.save(vm->port.context, receiver_id(mrb, self), force);
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "failed to save buffer");
    }
    return mrb_true_value();
}

/**
 * implement Novus::View#buffer returning the buffer shown in the view.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver View object.
 * @return Novus::Buffer displayed by this view.
 */
static mrb_value rb_view_buffer(mrb_state* mrb, mrb_value self) {
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 buf_id = vm->port.view.view_buffer_id(vm->port.context, receiver_id(mrb, self));
    if (buf_id == 0U) {
        return raise_host_error(mrb, "invalid view");
    }
    return wrap_id(mrb, vm->buffer_cls, buf_id);
}

/**
 * implement Novus::View#cursor returning the primary selection head offset.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver View object.
 * @return integer byte offset.
 */
static mrb_value rb_view_cursor(mrb_state* mrb, mrb_value self) {
    ScriptVm* vm = vm_from_mrb(mrb);
    u64 offset = vm->port.view.cursor_offset(vm->port.context, receiver_id(mrb, self));
    return mrb_int_value(mrb, static_cast(mrb_int, offset));
}

/**
 * implement Novus::View#cursor=(offset) moving the primary cursor.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver View object.
 * @return assigned offset integer.
 */
static mrb_value rb_view_set_cursor(mrb_state* mrb, mrb_value self) {
    mrb_int offset = 0;
    mrb_get_args(mrb, "i", &offset);
    if (offset < 0) {
        return raise_host_error(mrb, "cursor offset must be non-negative");
    }
    ScriptVm* vm = vm_from_mrb(mrb);
    ExecStatus status = vm->port.view.set_cursor(
        vm->port.context, receiver_id(mrb, self), static_cast(u64, offset)
    );
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "failed to set cursor");
    }
    return mrb_int_value(mrb, offset);
}

/**
 * implement Novus::View#selections returning Array<Novus::Selection>.
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver View object.
 * @return array of Novus::Selection instances.
 */
static mrb_value rb_view_sels(mrb_state* mrb, mrb_value self) {
    ScriptVm* vm = vm_from_mrb(mrb);
    u32 view_id = receiver_id(mrb, self);
    u32 buf_id = vm->port.view.view_buffer_id(vm->port.context, view_id);
    if (buf_id == 0U) {
        return raise_host_error(mrb, "invalid view");
    }
    ByteBuffer* temp = nullptr;
    if (byte_buffer_create(vm->allocator, 0U, &temp) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    if (vm->port.view.selections(vm->port.context, view_id, temp) != STATUS_OK) {
        byte_buffer_destroy(temp);
        return raise_host_error(mrb, "failed to read selections");
    }
    ByteSlice bytes = byte_buffer_slice(temp);
    u64 count = bytes.len / sizeof(ScriptSelection);
    mrb_value list = mrb_ary_new_capa(mrb, static_cast(mrb_int, count));
    for (u64 index = 0U; index < count; index += 1U) {
        ScriptSelection sel = { 0 };
        memcpy(&sel, bytes.ptr + index * sizeof(ScriptSelection), sizeof(ScriptSelection));
        mrb_value args[3] = {
            mrb_int_value(mrb, static_cast(mrb_int, buf_id)),
            mrb_int_value(mrb, static_cast(mrb_int, sel.anchor)),
            mrb_int_value(mrb, static_cast(mrb_int, sel.head)),
        };
        mrb_ary_push(mrb, list, mrb_obj_new(mrb, vm->sel_cls, 3, args));
    }
    byte_buffer_destroy(temp);
    return list;
}

/**
 * unpack a Novus::Selection or [anchor, head] pair into ScriptSelection.
 *
 * @param mrb active mruby interpreter state.
 * @param vm active scripting runtime.
 * @param item selection or two-element Array.
 * @param out_sel non-null output receiving anchor and head offsets.
 * @return true when item decodes to a non-negative selection pair.
 */
static bool unpack_selection(
    mrb_state* mrb,
    const ScriptVm* vm,
    mrb_value item,
    ScriptSelection* out_sel
) {
    mrb_value anchor_val = mrb_nil_value();
    mrb_value head_val = mrb_nil_value();
    if (mrb_obj_is_kind_of(mrb, item, vm->sel_cls)) {
        anchor_val = mrb_iv_get(mrb, item, mrb_intern_lit(mrb, "@anchor"));
        head_val = mrb_iv_get(mrb, item, mrb_intern_lit(mrb, "@head"));
    } else if (mrb_array_p(item) && RARRAY_LEN(item) == 2) {
        anchor_val = RARRAY_PTR(item)[0];
        head_val = RARRAY_PTR(item)[1];
    } else {
        return false;
    }
    if (!mrb_integer_p(anchor_val) || !mrb_integer_p(head_val)) {
        return false;
    }
    mrb_int anchor = mrb_integer(anchor_val);
    mrb_int head = mrb_integer(head_val);
    if (anchor < 0 || head < 0) {
        return false;
    }
    out_sel->anchor = static_cast(u64, anchor);
    out_sel->head = static_cast(u64, head);
    return true;
}

/**
 * implement Novus::View#set_selections(array).
 *
 * @param mrb active mruby interpreter state.
 * @param self receiver View object.
 * @return self.
 */
static mrb_value rb_view_set_sels(mrb_state* mrb, mrb_value self) {
    mrb_value arr = mrb_nil_value();
    mrb_get_args(mrb, "A", &arr);
    mrb_int count_i = RARRAY_LEN(arr);
    if (count_i <= 0 || count_i > static_cast(mrb_int, UINT32_MAX)) {
        return raise_host_error(mrb, "selections must be non-empty");
    }
    u32 count = static_cast(u32, count_i);
    ScriptVm* vm = vm_from_mrb(mrb);
    u64 bytes = static_cast(u64, count) * static_cast(u64, sizeof(ScriptSelection));
    void* raw = nullptr;
    if (allocator_alloc(vm->allocator, bytes, alignof(ScriptSelection), &raw) != STATUS_OK) {
        return raise_host_error(mrb, "out of memory");
    }
    ScriptSelection* sels = reinterpret_cast(ScriptSelection*, raw);
    for (u32 index = 0U; index < count; index += 1U) {
        if (!unpack_selection(mrb, vm, RARRAY_PTR(arr)[index], &sels[index])) {
            allocator_free(vm->allocator, raw, bytes);
            return raise_host_error(mrb, "invalid selection item");
        }
    }
    ExecStatus status =
        vm->port.view.set_selections(vm->port.context, receiver_id(mrb, self), sels, count);
    allocator_free(vm->allocator, raw, bytes);
    if (status != STATUS_OK) {
        return raise_host_error(mrb, "failed to set selections");
    }
    return self;
}

/**
 * bind all C methods on the top-level Novus module.
 *
 * @param mrb active mruby interpreter state.
 * @param mod Novus module pointer.
 */
static void define_mod_fns(mrb_state* mrb, struct RClass* mod) {
    mrb_define_module_function(mrb, mod, "message", rb_message, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "error", rb_error, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "exec", rb_exec, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "buffer", rb_novus_buffer, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "buffers", rb_novus_buffers, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "view", rb_novus_view, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "open", rb_novus_open, MRB_ARGS_REQ(1));
    mrb_define_module_function(mrb, mod, "scratch", rb_novus_scratch, MRB_ARGS_ARG(1, 1));
    mrb_define_module_function(mrb, mod, "buffer_text", rb_buffer_text, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "buffer_path", rb_buffer_path, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "buffer_line_count", rb_line_count, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "buffer_insert", rb_buffer_insert, MRB_ARGS_REQ(2));
    mrb_define_module_function(mrb, mod, "buffer_delete", rb_buffer_delete, MRB_ARGS_REQ(2));
    mrb_define_module_function(mrb, mod, "cursor_offset", rb_cursor_offset, MRB_ARGS_NONE());
    mrb_define_module_function(mrb, mod, "command", rb_command, MRB_ARGS_REQ(1) | MRB_ARGS_BLOCK());
    mrb_define_module_function(mrb, mod, "on", rb_on, MRB_ARGS_REQ(1) | MRB_ARGS_BLOCK());
    mrb_define_module_function(mrb, mod, "open_scratch", rb_open_scratch, MRB_ARGS_REQ(2));
}

/**
 * register the Novus module, object model classes, and Ruby prelude on vm.
 *
 * @param vm active scripting runtime under initialization.
 */
void script_init_api(ScriptVm* vm) {
    mrb_state* mrb = vm->mrb;
    struct RClass* mod = mrb_define_module(mrb, "Novus");
    struct RClass* buf_cls = mrb_define_class_under(mrb, mod, "Buffer", mrb->object_class);
    struct RClass* sel_cls = mrb_define_class_under(mrb, mod, "Selection", mrb->object_class);
    struct RClass* view_cls = mrb_define_class_under(mrb, mod, "View", mrb->object_class);
    struct RClass* event_cls = mrb_define_class_under(mrb, mod, "Event", mrb->object_class);

    vm->novus_mod = mod;
    vm->buffer_cls = buf_cls;
    vm->sel_cls = sel_cls;
    vm->view_cls = view_cls;
    vm->event_cls = event_cls;

    define_mod_fns(mrb, mod);

    mrb_define_method(mrb, buf_cls, "path", rb_buf_path, MRB_ARGS_NONE());
    mrb_define_method(mrb, buf_cls, "text", rb_buf_text, MRB_ARGS_NONE());
    mrb_define_method(mrb, buf_cls, "dirty?", rb_buf_dirty, MRB_ARGS_NONE());
    mrb_define_method(mrb, buf_cls, "bytesize", rb_buf_bytesize, MRB_ARGS_NONE());
    mrb_define_method(mrb, buf_cls, "line_count", rb_buf_lines, MRB_ARGS_NONE());
    mrb_define_method(mrb, buf_cls, "line", rb_buf_line, MRB_ARGS_REQ(1));
    mrb_define_method(mrb, buf_cls, "slice", rb_buf_slice, MRB_ARGS_REQ(2));
    mrb_define_method(mrb, buf_cls, "apply_edits", rb_buf_apply, MRB_ARGS_REQ(1));
    mrb_define_method(mrb, buf_cls, "save", rb_buf_save, MRB_ARGS_OPT(1));

    mrb_define_method(mrb, view_cls, "buffer", rb_view_buffer, MRB_ARGS_NONE());
    mrb_define_method(mrb, view_cls, "cursor", rb_view_cursor, MRB_ARGS_NONE());
    mrb_define_method(mrb, view_cls, "cursor=", rb_view_set_cursor, MRB_ARGS_REQ(1));
    mrb_define_method(mrb, view_cls, "selections", rb_view_sels, MRB_ARGS_NONE());
    mrb_define_method(mrb, view_cls, "set_selections", rb_view_set_sels, MRB_ARGS_REQ(1));

    static_cast(void, mrb_load_nstring(mrb, NOVUS_PRELUDE, sizeof(NOVUS_PRELUDE) - 1U));
}
