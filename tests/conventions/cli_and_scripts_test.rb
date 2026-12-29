# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative "helper"

class CliAndScriptsTest < ConventionsTestCase
  def test_cli_errors_return_exit_code_two
    assert_equal 2, run_check.status
    assert_equal 2, run_check("--paths", "src/core/nope.c").status

    outside = File.expand_path("../outside_#{Process.pid}.c", @root)
    File.write(outside, HEADER + "int value;\n")
    begin
      assert_equal 2, run_check("--paths", outside).status
    ensure
      FileUtils.rm_f(outside)
    end

    invalid_thresholds = [
      ["--max-func-lines", "0"],
      ["--max-params", "-1"],
      ["--max-func-words", "0"],
      ["--max-func-chars", "0"],
      ["--max-line-len", "0"],
      ["--max-nesting", "0"],
    ]
    invalid_thresholds.each do |flag, value|
      result = run_check("--all", flag, value)
      assert_equal 2, result.status, "#{flag} #{value} should fail with exit 2"
    end
  end

  def test_script_paths_valid_and_invalid_headers_and_emdash
    add_file("tools/good.py", <<~PY)
      # author: Walter Linhares
      # created: 2026-12-27
      # modified: 2026-12-28
      print("ok")
    PY
    add_file("tools/good.rb", <<~RB)
      # author: Walter Linhares
      # created: 2026-12-27
      # modified: 2026-12-27
      # frozen_string_literal: true
    RB
    add_file("meson.build", <<~MESON)
      # author: Walter Linhares
      # created: 2026-12-27
      # modified: 2026-12-27
    MESON
    add_file("tools/good.sh", <<~SH)
      #!/bin/sh
      # author: Walter Linhares
      # created: 2026-12-27
      # modified: 2026-12-27
      echo ok
    SH
    add_file("tools/git-hooks/pre-commit", <<~SH)
      #!/usr/bin/env bash
      # author: Walter Linhares
      # created: 2026-12-27
      # modified: 2026-12-27
      exit 0
    SH
    assert_clean(
      "--script-paths",
      "tools/good.py",
      "tools/good.rb",
      "meson.build",
      "tools/good.sh",
      "tools/git-hooks/pre-commit"
    )

    add_file("tools/missing_header.sh", "#!/bin/sh\necho hi\n")
    add_file("tools/empty_author.py", <<~PY)
      # author:   
      # created: 2026-12-27
      # modified: 2026-12-27
    PY
    add_file("tools/bad_date.rb", <<~RB)
      # author: Walter Linhares
      # created: 2026-02-29
      # modified: 2026-02-29
    RB
    add_file("tools/inverted.rb", <<~RB)
      # author: Walter Linhares
      # created: 2026-12-28
      # modified: 2026-12-27
    RB
    add_file("tools/dash.py", <<~PY)
      # author: Walter Linhares
      # created: 2026-12-27
      # modified: 2026-12-27
      # bad \u2014 dash
    PY
    bad = run_check(
      "--script-paths",
      "tools/missing_header.sh",
      "tools/empty_author.py",
      "tools/bad_date.rb",
      "tools/inverted.rb",
      "tools/dash.py"
    )
    assert_exact_violations(
      bad,
      [
        ["tools/missing_header.sh", 1, "header"],
        ["tools/empty_author.py", 1, "header"],
        ["tools/bad_date.rb", 1, "header"],
        ["tools/inverted.rb", 1, "header"],
        ["tools/dash.py", 4, "em-dash"],
      ]
    )
  end

  def test_check_emdash_markdown_binary_invalid_utf8_and_dedup
    add_file("docs/bad.md", "clean line\nbad \u2014 line\n")
    add_file("docs/good.md", "plain text only\n")
    add_bytes("assets/icon.bin", "\x00\xff\xe2\x80\x94binary".b)
    add_bytes("assets/latin1.txt", "\xff\xfe\xe2\x80\x94raw".b)
    add_file("src/core/dup.c", HEADER + "/** note \u2014 once */\nint value;\n")
    add_file("tools/dup.py", <<~PY)
      # author: Walter Linhares
      # created: 2026-12-27
      # modified: 2026-12-27
      # \u2014
    PY

    assert_clean("--check-emdash", "docs/good.md", "assets/icon.bin", "assets/latin1.txt")
    bad = run_check(
      "--paths",
      "src/core/dup.c",
      "--script-paths",
      "tools/dup.py",
      "--check-emdash",
      "docs/bad.md",
      "assets/icon.bin",
      "assets/latin1.txt",
      "src/core/dup.c",
      "tools/dup.py"
    )
    assert_exact_violations(
      bad,
      [
        ["docs/bad.md", 2, "em-dash"],
        ["src/core/dup.c", 6, "em-dash"],
        ["tools/dup.py", 4, "em-dash"],
      ]
    )
  end
end
