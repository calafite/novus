# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative 'support'

# tests numeric type alias enforcement and raw C cast detection.
class TypesTest < Conventions::TestCase
  NUMERIC_BODY = <<~C
    /**
     * tests numeric aliases.
     */
    u64 check_numeric(u32 count, usize bytes) {
        const char* note = "uint64_t size_t ptrdiff_t";
        int8_t val_i8 = 0;
        int16_t val_i16 = 0;
        int32_t val_i32 = 0;
        int64_t val_i64 = 0;
        uint8_t val_u8 = 0;
        uint16_t val_u16 = 0;
        uint32_t val_u32 = 0;
        uint64_t val_u64 = count;
        size_t val_size = bytes;
        ptrdiff_t val_diff = 0;
        uintptr_t val_uptr = 0;
        intptr_t val_iptr = 0;
        static_cast(void, note);
        return val_i8 + val_i16 + val_i32 + val_i64 + val_u8 + val_u16 +
               val_u32 + val_u64 + val_size + val_diff + val_uptr + val_iptr;
    }
  C

  RAW_CAST_BODY = <<~C
    /**
     * tests raw cast detection.
     */
    u32 check_casts(void* memory, bool flag, u64 value) {
        const char* text = "(u32)value";
        Arena* arena = reinterpret_cast(Arena*, memory);
        u8* mutable = const_cast(u8*, memory);
        u64 width = sizeof(u64);
        ByteSlice empty = (ByteSlice){ 0 };
        u64 combined = (value) + 1;
        static_cast(void, arena);
        static_cast(void, mutable);
        static_cast(void, empty);
        static_cast(void, width);
        static_cast(void, combined);
        (void)text;
        Arena* bad_arena = (Arena*)memory;
        const u8* bad_bytes = (const u8*)"abc";
        u32 bad_num = (u32)value;
        struct Foo* bad_struct = (struct Foo*)memory;
        enum Kind bad_enum = (enum Kind)value;
        if (flag) {
            return (u32)value;
        } else (void)bad_enum;
        switch (bad_num) {
            case 1: (void)bad_struct;
            default: break;
        }
        return bad_arena != nullptr && bad_bytes != nullptr ? bad_num : 0;
    }
  C

  # rejects standard fixed-width and pointer-sized types outside types.h.
  def test_numeric_types
    write_source('src/core/numeric.c', NUMERIC_BODY)
    write_source('src/core/include/core/types.h', <<~C)
      #pragma once
      #define u64 uint64_t
      #define usize size_t
    C
    result = run_check('--paths', 'src/core/numeric.c', 'src/core/include/core/types.h')
    assert_exit(result, 1)
    assert_empty result.unparsed
    assert_rule_lines(result, 'src/core/numeric.c', 'numeric-type', (11..22).to_a)
    types_issues = result.issues.select { |issue| issue.path == 'src/core/include/core/types.h' }
    assert_empty types_issues
  end

  # ignores raw numeric type names inside doc comments and string literals.
  def test_numeric_masking
    write_source('src/core/numeric_doc.c', <<~C)
      /**
       * avoids int32_t and uint64_t and size_t and ptrdiff_t and uintptr_t and intptr_t.
       */
      u64 clean_numeric(u32 count) {
          const char* text = "int8_t uint8_t size_t uintptr_t intptr_t";
          static_cast(void, text);
          return count;
      }
    C
    assert_clean('--paths', 'src/core/numeric_doc.c')
  end

  # rejects raw C casts while allowing cast macros, sizeof, and compound literals.
  def test_raw_casts
    write_source('src/core/casts.c', RAW_CAST_BODY)
    write_source('src/core/include/core/types.h', <<~C)
      #pragma once
      #define static_cast(type, value) ((type)(value))
    C
    result = run_check(
      '--paths',
      'src/core/casts.c',
      'src/core/include/core/types.h',
      '--no-density'
    )
    assert_issues(
      result,
      [
        ['src/core/casts.c', 21, 'raw-cast'],
        ['src/core/casts.c', 22, 'raw-cast'],
        ['src/core/casts.c', 23, 'raw-cast'],
        ['src/core/casts.c', 24, 'raw-cast'],
        ['src/core/casts.c', 25, 'raw-cast'],
        ['src/core/casts.c', 26, 'raw-cast'],
        ['src/core/casts.c', 28, 'raw-cast'],
        ['src/core/casts.c', 29, 'raw-cast'],
        ['src/core/casts.c', 31, 'raw-cast']
      ]
    )
  end
end
