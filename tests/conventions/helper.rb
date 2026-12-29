# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require "fileutils"
require "minitest/autorun"
require "open3"
require "tmpdir"

Diagnostic = Struct.new(:path, :line, :rule, :message, keyword_init: true)
CheckResult = Struct.new(:status, :stdout, :stderr, :diagnostics, :unparsed_lines, keyword_init: true)

class ConventionsTestCase < Minitest::Test
  TOOL_PATH = File.expand_path("../../tools/check_conventions.py", __dir__)
  DIAGNOSTIC_PATTERN = /\A([^:]+):(\d+): ([a-z-]+): (.+)\z/

  HEADER = <<~C
    /*
     * author: Walter Linhares
     * created: 2026-12-27
     * modified: 2026-12-27
     */
  C

  def setup
    @root = Dir.mktmpdir("novus-conventions-")
    FileUtils.mkdir_p(File.join(@root, "tools"))
    FileUtils.mkdir_p(File.join(@root, "src"))
    FileUtils.cp(TOOL_PATH, File.join(@root, "tools", "check_conventions.py"))
    File.write(
      File.join(@root, ".clang-format-ignore"),
      "src/text/src/ucd_tables.c\nsrc/text/src/ucd_tables.h\n",
      mode: "wb"
    )
  end

  def teardown
    FileUtils.rm_rf(@root) if @root && Dir.exist?(@root)
  end

  def add_file(rel_path, content)
    target = File.join(@root, rel_path)
    FileUtils.mkdir_p(File.dirname(target))
    File.write(target, content, encoding: Encoding::UTF_8)
  end

  def add_bytes(rel_path, bytes)
    target = File.join(@root, rel_path)
    FileUtils.mkdir_p(File.dirname(target))
    File.binwrite(target, bytes)
  end

  def run_check(*args)
    env = { "PYTHONDONTWRITEBYTECODE" => "1" }
    stdout, stderr, status = Open3.capture3(
      env,
      "python3",
      "tools/check_conventions.py",
      *args,
      chdir: @root
    )
    diagnostics = []
    unparsed_lines = []
    stderr.each_line(chomp: true) do |line|
      next if line.empty?

      match = DIAGNOSTIC_PATTERN.match(line)
      if match
        diagnostics << Diagnostic.new(
          path: match[1],
          line: match[2].to_i,
          rule: match[3],
          message: match[4]
        )
      else
        unparsed_lines << line
      end
    end
    CheckResult.new(
      status: status.exitstatus,
      stdout: stdout,
      stderr: stderr,
      diagnostics: diagnostics,
      unparsed_lines: unparsed_lines
    )
  end

  def assert_clean(*args)
    result = run_check(*args)
    assert_equal 0, result.status, "expected exit 0, got #{result.status}:\n#{result.stderr}"
    assert_empty result.diagnostics, "expected no diagnostics:\n#{result.stderr}"
    assert_empty result.unparsed_lines, "expected no unparsed stderr:\n#{result.stderr}"
    result
  end

  def assert_exact_violations(result, expected_triples)
    assert_equal 1, result.status, "expected exit 1, got #{result.status}:\n#{result.stderr}"
    assert_empty result.unparsed_lines, "expected no unparsed stderr:\n#{result.stderr}"
    actual = result.diagnostics.map { |diag| [diag.path, diag.line, diag.rule] }.sort
    assert_equal expected_triples.sort, actual, "unexpected diagnostics:\n#{result.stderr}"
  end

  def assert_rule_lines(result, path, rule, expected_lines)
    actual = result.diagnostics
      .select { |diag| diag.path == path && diag.rule == rule }
      .map(&:line)
      .sort
    assert_equal expected_lines.sort, actual, "unexpected #{rule} lines in #{path}:\n#{result.stderr}"
  end
end
