# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require 'fileutils'
require 'minitest/autorun'
require 'open3'
require 'tmpdir'

# shared harness types and assertions for convention checker tests.
module Conventions
  TOOL_PATH = File.expand_path('../../tools/check_conventions.py', __dir__)
  ISSUE_PATTERN = /\A([^:]+):(\d+): ([a-z-]+): (.+)\z/
  IGNORE_CONTENT = "src/text/src/ucd_tables.c\nsrc/text/src/ucd_tables.h\n"

  HEADER = <<~C
    /*
     * author: Walter Linhares
     * created: 2026-12-27
     * modified: 2026-12-27
     */
  C

  # single parsed issue line emitted by the convention checker.
  Diagnostic = Struct.new(:path, :line, :rule, :message, keyword_init: true) do
    # returns the canonical sorting tuple for this diagnostic.
    def triple
      [path, line, rule]
    end

    # checks whether this diagnostic matches the given path and rule.
    def match?(target_path, target_rule)
      path == target_path && rule == target_rule
    end
  end

  # captured outcome of a single convention checker invocation.
  CheckResult = Struct.new(:status, :stdout, :stderr, :issues, :unparsed, keyword_init: true) do
    # returns true when exit status is zero with no issues or unparsed stderr.
    def clean?
      status.zero? && issues.empty? && unparsed.empty?
    end

    # returns sorted diagnostic triples for exact comparison assertions.
    def triples
      issues.map(&:triple).sort
    end

    # returns sorted line numbers matching the given path and rule.
    def lines_for(path, rule)
      issues.select { |issue| issue.match?(path, rule) }.map(&:line).sort
    end

    # joins all diagnostic messages into a single searchable string.
    def messages
      issues.map(&:message).join("\n")
    end
  end

  # manages an isolated temporary repository tree for a single test.
  class Sandbox
    # creates a temp directory with the checker script and format ignore file.
    def initialize
      @root = Dir.mktmpdir('novus-conventions-')
      FileUtils.mkdir_p(File.join(@root, 'tools'))
      FileUtils.mkdir_p(File.join(@root, 'src'))
      FileUtils.cp(TOOL_PATH, File.join(@root, 'tools', 'check_conventions.py'))
      File.write(File.join(@root, '.clang-format-ignore'), IGNORE_CONTENT, mode: 'wb')
    end

    # writes UTF-8 text to a path relative to the sandbox root.
    def write_text(path, content)
      target = resolve(path)
      FileUtils.mkdir_p(File.dirname(target))
      File.write(target, content, encoding: Encoding::UTF_8)
    end

    # writes raw binary bytes to a path relative to the sandbox root.
    def write_bytes(path, bytes)
      target = resolve(path)
      FileUtils.mkdir_p(File.dirname(target))
      File.binwrite(target, bytes)
    end

    # writes a C source file with the standard file header prepended.
    def write_source(path, body)
      write_text(path, HEADER + body)
    end

    # expands a path relative to the sandbox root directory.
    def resolve(path)
      File.expand_path(path, @root)
    end

    # removes the temporary directory and all files inside it.
    def destroy
      FileUtils.rm_rf(@root) if @root && Dir.exist?(@root)
    end
  end

  # invokes the convention checker script inside a sandbox and parses stderr.
  class Runner
    # stores the target sandbox root directory for command execution.
    def initialize(root)
      @root = root
    end

    # executes the checker with args and returns a structured check result.
    def execute(*args)
      environment = { 'PYTHONDONTWRITEBYTECODE' => '1' }
      command = ['python3', 'tools/check_conventions.py', *args]
      stdout, stderr, status = Open3.capture3(environment, *command, chdir: @root)
      issues, unparsed = parse_stderr(stderr)
      CheckResult.new(
        status: status.exitstatus,
        stdout: stdout,
        stderr: stderr,
        issues: issues,
        unparsed: unparsed
      )
    end

    # splits stderr lines into parsed diagnostics and unrecognized lines.
    def parse_stderr(stderr)
      issues = []
      unparsed = []
      stderr.each_line(chomp: true) do |line|
        next if line.empty?

        match = ISSUE_PATTERN.match(line)
        if match
          issues << build_issue(match)
        else
          unparsed << line
        end
      end
      [issues, unparsed]
    end

    # constructs a diagnostic struct from a regex match object.
    def build_issue(match)
      Diagnostic.new(
        path: match[1],
        line: match[2].to_i,
        rule: match[3],
        message: match[4]
      )
    end
  end

  # base test case providing sandbox helpers and convention assertions.
  class TestCase < Minitest::Test
    parallelize_me!

    # creates a fresh sandbox and runner before each test method.
    def setup
      @sandbox = Sandbox.new
      @runner = Runner.new(@sandbox.resolve('.'))
    end

    # removes the test sandbox after each test method completes.
    def teardown
      @sandbox.destroy
    end

    # writes UTF-8 text to a sandbox-relative path.
    def write_text(path, content)
      @sandbox.write_text(path, content)
    end

    # writes raw bytes to a sandbox-relative path.
    def write_bytes(path, bytes)
      @sandbox.write_bytes(path, bytes)
    end

    # writes a C source file with the standard header prepended.
    def write_source(path, body)
      @sandbox.write_source(path, body)
    end

    # resolves a path relative to the current sandbox root.
    def resolve(path)
      @sandbox.resolve(path)
    end

    # runs the convention checker with the given command arguments.
    def run_check(*args)
      @runner.execute(*args)
    end

    # asserts that checking args exits cleanly with zero diagnostics.
    def assert_clean(*args)
      result = run_check(*args)
      assert_exit(result, 0)
      assert_empty result.issues, "expected no diagnostics:\n#{result.stderr}"
      assert_empty result.unparsed, "expected no unparsed stderr:\n#{result.stderr}"
      result
    end

    # asserts exit status one and an exact set of diagnostic triples.
    def assert_issues(result, expected_triples)
      assert_exit(result, 1)
      assert_empty result.unparsed, "expected no unparsed stderr:\n#{result.stderr}"
      detail = "unexpected diagnostics:\n#{result.stderr}"
      assert_equal expected_triples.sort, result.triples, detail
    end

    # asserts the exact sorted line numbers reported for path and rule.
    def assert_rule_lines(result, path, rule, expected_lines)
      actual = result.lines_for(path, rule)
      message = "unexpected #{rule} lines in #{path}:\n#{result.stderr}"
      assert_equal expected_lines.sort, actual, message
    end

    # asserts that a check result exited with the expected status code.
    def assert_exit(result, expected_code, detail = nil)
      message = detail || "expected exit #{expected_code}, got #{result.status}:\n#{result.stderr}"
      assert_equal expected_code, result.status, message
    end
  end
end
