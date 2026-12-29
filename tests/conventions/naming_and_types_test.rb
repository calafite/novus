# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative "helper"

class NamingAndTypesTest < ConventionsTestCase
  def test_param_names_reject_banned_and_single_letter_names
    add_file("src/core/names.c", HEADER + <<~C)
      /**
       * checks banned names.
       */
      int sample(char* buf, int ws, int ctx, u64 idx, u64 pos) {
          return 0;
      }
      /**
       * checks single letter names.
       */
      int counters(int i, int n) {
          return i + n;
      }
      /**
       * checks descriptive names and arrays.
       */
      int clean(char* buffer, int workspace, u64 index, u64 offset, u8 bytes[16]) {
          return 0;
      }
      /**
       * checks banned function pointer param.
       */
      int with_bad_cb(void (*cb)(int count)) {
          return 0;
      }
      /**
       * checks descriptive function pointer param.
       */
      int with_good_cb(void (*callback)(int count)) {
          return 0;
      }
    C
    strict = run_check("--paths", "src/core/names.c")
    assert_exact_violations(
      strict,
      [
        ["src/core/names.c", 9, "param-name"],
        ["src/core/names.c", 9, "param-name"],
        ["src/core/names.c", 9, "param-name"],
        ["src/core/names.c", 9, "param-name"],
        ["src/core/names.c", 9, "param-name"],
        ["src/core/names.c", 15, "param-name"],
        ["src/core/names.c", 15, "param-name"],
        ["src/core/names.c", 27, "param-name"],
      ]
    )
    banned_reported = strict.diagnostics.map(&:message).join("\n")
    %w['buf' 'ws' 'ctx' 'idx' 'pos' 'i' 'n' 'cb'].each do |name|
      assert_includes banned_reported, name
    end
    %w['buffer' 'workspace' 'index' 'offset' 'bytes' 'callback' 'count'].each do |name|
      refute_includes banned_reported, name
    end
    assert_clean("--paths", "src/core/names.c", "--no-strict-names")
  end

  def test_func_names_enforce_word_and_char_limits_on_decls_and_defs
    name_28 = "aaaa_bbbbbb_ccccccc_dddddddd"
    name_29 = "xxxx_yyyyyy_zzzzzzz_wwwwwwwww"
    assert_equal 28, name_28.length
    assert_equal 29, name_29.length

    add_file("src/core/func_names.c", HEADER + <<~C)
      int one_two_three_four_five(void);
      int #{name_29}(void);
      int #{name_28}(void);
      /**
       * five-word definition.
       */
      int alpha_beta_gamma_delta_eps(void) {
          return 0;
      }
      /**
       * 29-char definition.
       */
      int superlongidentifiernametwent9(void) {
          return 0;
      }
      /**
       * compliant four-word definition.
       */
      int four_words_only_here(void) {
          return 0;
      }
    C
    strict = run_check("--paths", "src/core/func_names.c")
    assert_exact_violations(
      strict,
      [
        ["src/core/func_names.c", 6, "func-name"],
        ["src/core/func_names.c", 7, "func-name"],
        ["src/core/func_names.c", 12, "func-name"],
        ["src/core/func_names.c", 18, "func-name"],
      ]
    )
    assert_clean(
      "--paths",
      "src/core/func_names.c",
      "--max-func-words",
      "5",
      "--max-func-chars",
      "30"
    )
    assert_clean("--paths", "src/core/func_names.c", "--no-strict-names")
  end

  def test_numeric_types_rejected_outside_types_header
    add_file("src/core/numeric.c", HEADER + <<~C)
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
    add_file("src/core/include/core/types.h", HEADER + <<~C)
      #pragma once
      #define u64 uint64_t
      #define usize size_t
    C
    result = run_check("--paths", "src/core/numeric.c", "src/core/include/core/types.h")
    assert_equal 1, result.status
    assert_empty result.unparsed_lines
    assert_rule_lines(result, "src/core/numeric.c", "numeric-type", (11..22).to_a)
    assert_empty result.diagnostics.select { |diag| diag.path == "src/core/include/core/types.h" }
  end

  def test_numeric_types_ignored_in_doc_comments_and_strings
    add_file("src/core/numeric_doc.c", HEADER + <<~C)
      /**
       * avoids int32_t and uint64_t and size_t and ptrdiff_t and uintptr_t and intptr_t.
       */
      u64 clean_numeric(u32 count) {
          const char* text = "int8_t uint8_t size_t uintptr_t intptr_t";
          static_cast(void, text);
          return count;
      }
    C
    assert_clean("--paths", "src/core/numeric_doc.c")
  end

  def test_raw_casts_rejected_and_valid_constructs_allowed
    add_file("src/core/casts.c", HEADER + <<~C)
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
    add_file("src/core/include/core/types.h", HEADER + <<~C)
      #pragma once
      #define static_cast(type, value) ((type)(value))
    C
    result = run_check(
      "--paths",
      "src/core/casts.c",
      "src/core/include/core/types.h",
      "--no-density"
    )
    assert_exact_violations(
      result,
      [
        ["src/core/casts.c", 21, "raw-cast"],
        ["src/core/casts.c", 22, "raw-cast"],
        ["src/core/casts.c", 23, "raw-cast"],
        ["src/core/casts.c", 24, "raw-cast"],
        ["src/core/casts.c", 25, "raw-cast"],
        ["src/core/casts.c", 26, "raw-cast"],
        ["src/core/casts.c", 28, "raw-cast"],
        ["src/core/casts.c", 29, "raw-cast"],
        ["src/core/casts.c", 31, "raw-cast"],
      ]
    )
  end
end
