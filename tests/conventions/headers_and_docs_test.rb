# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative "helper"

class HeadersAndDocsTest < ConventionsTestCase
  def test_compliant_header_and_source_pass_all_checks
    add_file("src/buffer/sample.h", HEADER + <<~C)
      #pragma once
      #include "core/types.h"

      /**
       * computes a UTF-8 byte offset.
       *
       * @param base starting offset.
       * @param delta bytes to advance.
       * @return combined offset.
       */
      static inline u64 advance_offset(u64 base, u64 delta) {
          return base + delta;
      }
    C
    add_file("src/buffer/sample.c", HEADER + <<~C)
      #include "buffer/sample.h"
      #include "text/utf8.h"

      /**
       * updates buffer content using POSIX semantics.
       *
       * @param buffer target buffer.
       * @param workspace active workspace.
       * @param index line index.
       * @param offset byte offset.
       * @return zero on success.
       */
      [[nodiscard]] int update_buffer(
          Buffer* buffer,
          Workspace* workspace,
          u64 index,
          u64 offset
      ) {
          return 0;
      }
    C
    assert_clean("--all", "--check-dag")
  end

  def test_rejects_missing_malformed_empty_author_and_non_byte_zero_headers
    add_file("src/core/missing.c", "int value;\n")
    add_file("src/core/malformed.c", "/* author: Walter Linhares */\nint value;\n")
    add_file("src/core/empty_author.c", <<~C)
      /*
       * author:   
       * created: 2026-12-27
       * modified: 2026-12-27
       */
      int value;
    C
    add_file("src/core/leading_blank.c", "\n" + HEADER + "int value;\n")

    paths = %w[
      src/core/missing.c
      src/core/malformed.c
      src/core/empty_author.c
      src/core/leading_blank.c
    ]
    result = run_check("--paths", *paths)
    assert_equal 1, result.status
    assert_empty result.unparsed_lines
    paths.each do |path|
      assert_rule_lines(result, path, "header", [1])
    end
  end

  def test_rejects_inverted_chronology_impossible_dates_and_crlf_headers
    add_file("src/core/chronology.c", <<~C)
      /*
       * author: Walter Linhares
       * created: 2026-12-28
       * modified: 2026-12-27
       */
      int value;
    C
    add_file("src/core/feb29.c", <<~C)
      /*
       * author: Walter Linhares
       * created: 2026-02-29
       * modified: 2026-02-29
       */
      int value;
    C
    add_file("src/core/month13.c", <<~C)
      /*
       * author: Walter Linhares
       * created: 2026-12-01
       * modified: 2026-13-01
       */
      int value;
    C
    crlf_header = HEADER.gsub("\n", "\r\n")
    add_bytes("src/core/crlf.c", crlf_header + "int value;\r\n")

    paths = %w[
      src/core/chronology.c
      src/core/feb29.c
      src/core/month13.c
      src/core/crlf.c
    ]
    result = run_check("--paths", *paths)
    assert_exact_violations(
      result,
      [
        ["src/core/chronology.c", 1, "header"],
        ["src/core/feb29.c", 1, "header"],
        ["src/core/month13.c", 1, "header"],
        ["src/core/crlf.c", 1, "header"],
      ]
    )
  end

  def test_rejects_em_dash_in_code_and_doc_comments_without_inline_comment
    add_file("src/core/dash.c", HEADER + <<~C)
      /** note \u2014 forbidden */
      const char* text = "bad \u2014 dash";
    C
    result = run_check("--paths", "src/core/dash.c")
    assert_exact_violations(
      result,
      [
        ["src/core/dash.c", 6, "em-dash"],
        ["src/core/dash.c", 7, "em-dash"],
      ]
    )
  end

  def test_doc_blocks_required_on_definitions_and_gaps_flagged
    add_file("src/core/docs.c", HEADER + <<~C)
      int declared_only(int count);
      static int undocumented_static(void) {
          return 1;
      }
      int undocumented_public(void) {
          return undocumented_static();
      }
      /**
       * separated by blank line.
       */

      int blank_gap(void) {
          return 0;
      }
      /**
       * separated by declaration.
       */
      extern int separator_decl;
      int code_gap(void) {
          return separator_decl;
      }
    C
    result = run_check("--paths", "src/core/docs.c")
    assert_exact_violations(
      result,
      [
        ["src/core/docs.c", 7, "doc-block"],
        ["src/core/docs.c", 10, "doc-block"],
        ["src/core/docs.c", 17, "doc-block"],
        ["src/core/docs.c", 24, "doc-block"],
      ]
    )
    messages = result.diagnostics.map(&:message).join("\n")
    refute_includes messages, "declared_only"
  end

  def test_doc_prose_lowercase_and_allowed_capitals
    add_file("src/core/doc_bad.c", HEADER + <<~C)
      /**
       * Starts uppercase.
       */
      int bad_first(void) {
          return 0;
      }
      /**
       * starts lowercase.
       *
       * Second paragraph uppercase.
       */
      int bad_second(void) {
          return 0;
      }
      /**
       * describes param.
       *
       * @param count Uppercase param.
       */
      int bad_param(int count) {
          return count;
      }
      /**
       * describes return.
       *
       * @return Uppercase return.
       */
      int bad_return(void) {
          return 0;
      }
    C
    add_file("src/core/doc_ok.c", HEADER + <<~C)
      /**
       * UTF-8 text parsed cleanly.
       *
       * POSIX signals like SIGKILL stay uppercase.
       *
       * @param mode LSP mode flag.
       * @return O(n log n) Novus status code.
       */
      int allowed_caps(int mode) {
          return mode;
      }
    C
    assert_clean("--paths", "src/core/doc_ok.c")
    result = run_check("--paths", "src/core/doc_bad.c")
    assert_exact_violations(
      result,
      [
        ["src/core/doc_bad.c", 6, "doc-block"],
        ["src/core/doc_bad.c", 12, "doc-block"],
        ["src/core/doc_bad.c", 20, "doc-block"],
        ["src/core/doc_bad.c", 28, "doc-block"],
      ]
    )
  end

  def test_inline_comment_rejects_disallowed_forms_and_allows_valid_ones
    add_file("src/core/comments_ok.c", HEADER + <<~C)
      /* NOLINTBEGIN(readability-function-size) */
      /* NOLINTNEXTLINE(bugprone-easily-swappable-parameters) */
      /**
       * doc comment allowed.
       */
      int valid_comments(void) {
          const char* first = "http://example.com";
          const char* second = "/* not a comment */";
          const char* third = "\\"// safe\\"";
          return first != second && third != nullptr;
      }
      /* NOLINTEND(readability-function-size) */
    C
    add_file("src/core/comments_bad.c", HEADER + <<~C)
      /**
       * tests forbidden comments.
       */
      int bad_comments(void) {
          // forbidden line comment
          /* forbidden block comment */
          /* NOLINT(foo): explanation */
          return 0;
      }
    C
    assert_clean("--paths", "src/core/comments_ok.c")
    result = run_check("--paths", "src/core/comments_bad.c")
    assert_exact_violations(
      result,
      [
        ["src/core/comments_bad.c", 10, "inline-comment"],
        ["src/core/comments_bad.c", 11, "inline-comment"],
        ["src/core/comments_bad.c", 12, "inline-comment"],
      ]
    )
  end
end
