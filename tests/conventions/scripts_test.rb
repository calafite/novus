# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative 'support'

# tests script header checks and em-dash scanning across text and binary files.
class ScriptsTest < Conventions::TestCase
  # accepts byte-zero and post-shebang headers across supported script types.
  def test_valid_script_headers
    header = "# author: Walter Linhares\n# created: 2026-12-27\n# modified: 2026-12-27\n"
    write_text('tools/good.py', <<~PY)
      # author: Walter Linhares
      # created: 2026-12-27
      # modified: 2026-12-28
      print("ok")
    PY
    write_text('tools/good.rb', "#{header}# frozen_string_literal: true\n")
    write_text('meson.build', header)
    write_text('tools/good.sh', "#!/bin/sh\n#{header}echo ok\n")
    write_text('tools/git-hooks/pre-commit', "#!/usr/bin/env bash\n#{header}exit 0\n")

    assert_clean(
      '--script-paths',
      'tools/good.py',
      'tools/good.rb',
      'meson.build',
      'tools/good.sh',
      'tools/git-hooks/pre-commit'
    )
  end

  BAD_SCRIPTS = {
    'tools/missing_header.sh' => "#!/bin/sh\necho hi\n",
    'tools/empty_author.py' =>
      "# author:   \n# created: 2026-12-27\n# modified: 2026-12-27\n",
    'tools/bad_date.rb' => <<~RB,
      # author: Walter Linhares
      # created: 2026-02-29
      # modified: 2026-02-29
    RB
    'tools/inverted.rb' => <<~RB,
      # author: Walter Linhares
      # created: 2026-12-28
      # modified: 2026-12-27
    RB
    'tools/dash.py' => <<~PY
      # author: Walter Linhares
      # created: 2026-12-27
      # modified: 2026-12-27
      # bad \u2014 dash
    PY
  }.freeze

  # rejects missing headers, empty authors, bad dates, inverted dates, and em-dashes.
  def test_bad_script_headers
    BAD_SCRIPTS.each do |path, content|
      write_text(path, content)
    end
    bad = run_check('--script-paths', *BAD_SCRIPTS.keys)
    assert_issues(
      bad,
      [
        ['tools/missing_header.sh', 1, 'header'],
        ['tools/empty_author.py', 1, 'header'],
        ['tools/bad_date.rb', 1, 'header'],
        ['tools/inverted.rb', 1, 'header'],
        ['tools/dash.py', 4, 'em-dash']
      ]
    )
  end

  # checks markdown em-dashes, skips binary and invalid UTF-8, and deduplicates.
  def test_check_emdash
    write_text('docs/bad.md', "clean line\nbad \u2014 line\n")
    write_text('docs/good.md', "plain text only\n")
    write_bytes('assets/icon.bin', "\x00\xff\xe2\x80\x94binary".b)
    write_bytes('assets/latin1.txt', "\xff\xfe\xe2\x80\x94raw".b)
    write_source('src/core/dup.c', "/** note \u2014 once */\nint value;\n")
    write_text('tools/dup.py', <<~PY)
      # author: Walter Linhares
      # created: 2026-12-27
      # modified: 2026-12-27
      # \u2014
    PY

    assert_clean('--check-emdash', 'docs/good.md', 'assets/icon.bin', 'assets/latin1.txt')
    bad = run_check(
      '--paths',
      'src/core/dup.c',
      '--script-paths',
      'tools/dup.py',
      '--check-emdash',
      'docs/bad.md',
      'assets/icon.bin',
      'assets/latin1.txt',
      'src/core/dup.c',
      'tools/dup.py'
    )
    assert_issues(
      bad,
      [
        ['docs/bad.md', 2, 'em-dash'],
        ['src/core/dup.c', 6, 'em-dash'],
        ['tools/dup.py', 4, 'em-dash']
      ]
    )
  end
end
