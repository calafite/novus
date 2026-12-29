# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative 'support'

# tests C header validation, chronology, calendar dates, and line endings.
class HeadersTest < Conventions::TestCase
  VALID_HEADER_BODY = <<~C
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

  VALID_SOURCE_BODY = <<~C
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

  # verifies a compliant header and source pair pass all checks and DAG rules.
  def test_valid_source
    write_source('src/buffer/sample.h', VALID_HEADER_BODY)
    write_source('src/buffer/sample.c', VALID_SOURCE_BODY)
    assert_clean('--all', '--check-dag')
  end

  # rejects missing, malformed, empty author, and non-byte-zero headers.
  def test_bad_headers
    empty_author = "/*\n * author:   \n * created: 2026-12-27\n" \
                   " * modified: 2026-12-27\n */\nint value;\n"
    write_text('src/core/missing.c', "int value;\n")
    write_text('src/core/malformed.c', "/* author: Walter Linhares */\nint value;\n")
    write_text('src/core/empty_author.c', empty_author)
    write_text('src/core/leading_blank.c', "\n#{Conventions::HEADER}int value;\n")

    paths = %w[
      src/core/missing.c
      src/core/malformed.c
      src/core/empty_author.c
      src/core/leading_blank.c
    ]
    result = run_check('--paths', *paths)
    assert_exit(result, 1)
    assert_empty result.unparsed
    paths.each do |path|
      assert_rule_lines(result, path, 'header', [1])
    end
  end

  BAD_DATE_SOURCES = {
    'src/core/chronology.c' => <<~C,
      /*
       * author: Walter Linhares
       * created: 2026-12-28
       * modified: 2026-12-27
       */
      int value;
    C
    'src/core/feb29.c' => <<~C,
      /*
       * author: Walter Linhares
       * created: 2026-02-29
       * modified: 2026-02-29
       */
      int value;
    C
    'src/core/month13.c' => <<~C
      /*
       * author: Walter Linhares
       * created: 2026-12-01
       * modified: 2026-13-01
       */
      int value;
    C
  }.freeze

  # rejects inverted chronology, impossible calendar dates, and CRLF headers.
  def test_dates_and_crlf
    BAD_DATE_SOURCES.each do |path, content|
      write_text(path, content)
    end
    crlf_header = Conventions::HEADER.gsub("\n", "\r\n")
    write_bytes('src/core/crlf.c', "#{crlf_header}int value;\r\n")

    result = run_check('--paths', *BAD_DATE_SOURCES.keys, 'src/core/crlf.c')
    assert_issues(
      result,
      [
        ['src/core/chronology.c', 1, 'header'],
        ['src/core/feb29.c', 1, 'header'],
        ['src/core/month13.c', 1, 'header'],
        ['src/core/crlf.c', 1, 'header']
      ]
    )
  end
end
