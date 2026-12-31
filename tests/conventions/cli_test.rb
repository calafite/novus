# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-31

# frozen_string_literal: true

require_relative 'support'

# tests CLI usage error exit codes and threshold argument validation.
class CliTest < Conventions::TestCase
  # returns exit code two for missing mode, missing file, and outside paths.
  def test_bad_paths
    assert_exit(run_check, 2)
    assert_exit(run_check('--paths', 'src/core/nope.c'), 2)

    outside = resolve("../outside_#{Process.pid}.c")
    File.write(outside, "#{Conventions::HEADER}int value;\n")
    begin
      assert_exit(run_check('--paths', outside), 2)
    ensure
      FileUtils.rm_f(outside)
    end
  end

  # returns exit code two for every non-positive numeric threshold option.
  def test_invalid_thresholds
    invalid_thresholds = [
      ['--max-func-lines', '0'],
      ['--max-params', '-1'],
      ['--max-func-words', '0'],
      ['--max-func-chars', '0'],
      ['--max-line-len', '0'],
      ['--max-nesting', '0']
    ]
    invalid_thresholds.each do |flag, value|
      result = run_check('--all', flag, value)
      assert_exit(result, 2, "#{flag} #{value} should fail with exit 2")
    end
  end

  # accepts the production C budget and rejects the first line above it.
  def test_source_budget
    write_text('src/core/src/boundary.c', Conventions::HEADER + "\n" * 1195)
    assert_clean('--paths', 'src/core/src/boundary.c')

    write_text('src/core/src/over.c', Conventions::HEADER + "\n" * 1196)
    result = run_check('--paths', 'src/core/src/over.c')
    assert_issues(result, [['src/core/src/over.c', 1201, 'file-lines']])
  end

  # allows a legacy file at its recorded ceiling and rejects any growth.
  def test_legacy_ceiling
    write_text('src/core/src/fs.c', Conventions::HEADER + "\n" * 1966)
    assert_clean('--paths', 'src/core/src/fs.c')

    write_text('src/core/src/fs.c', Conventions::HEADER + "\n" * 1967)
    result = run_check('--paths', 'src/core/src/fs.c')
    assert_issues(result, [['src/core/src/fs.c', 1972, 'file-lines']])
  end

  # scans ordinary test C and headers while excluding the exact generated header.
  def test_all_test_sources
    write_text(
      '.clang-format-ignore',
      "#{Conventions::IGNORE_CONTENT}tests/unit/ucd_grapheme_test_cases.h\n"
    )
    write_source('tests/unit/ordinary_test.c', <<~C)
      /**
       * returns the ambient heap.
       */
      void* ordinary_test(void) {
          return allocator_heap();
      }
    C
    write_source('tests/unit/ordinary_test.h', <<~C)
      /**
       * returns the ambient heap.
       */
      void* ordinary_header(void) {
          return allocator_heap();
      }
    C
    write_text('tests/unit/ucd_grapheme_test_cases.h', <<~C)
      void* generated_cases(void) { return malloc(1); }
    C

    result = run_check('--all')
    assert_issues(
      result,
      [
        ['tests/unit/ordinary_test.c', 10, 'no-ambient-heap'],
        ['tests/unit/ordinary_test.h', 10, 'no-ambient-heap']
      ]
    )
  end
end
