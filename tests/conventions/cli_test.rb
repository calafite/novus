# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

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
end
