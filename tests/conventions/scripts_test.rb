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

  RUBY_HEADER = "# author: Walter Linhares\n# created: 2026-12-27\n# modified: 2026-12-29\n"

  # enforces 100-column line length and rejects trailing whitespace in Ruby files.
  def test_ruby_line_limits
    line_100 = "##{' ' + ('a' * 98)}"
    line_101 = "##{' ' + ('b' * 99)}"
    assert_equal 100, line_100.length
    assert_equal 101, line_101.length

    write_text('tools/ruby_line_ok.rb', "#{RUBY_HEADER}#{line_100}\n")
    assert_clean('--script-paths', 'tools/ruby_line_ok.rb')

    write_text('tools/ruby_line_bad.rb', "#{RUBY_HEADER}#{line_101}\nvalue = 1 \n")
    bad = run_check('--script-paths', 'tools/ruby_line_bad.rb')
    assert_issues(
      bad,
      [
        ['tools/ruby_line_bad.rb', 4, 'line-length'],
        ['tools/ruby_line_bad.rb', 5, 'trailing-space']
      ]
    )
  end

  # enforces lowercase Ruby doc comments directly above every def without blank gaps.
  def test_ruby_doc_block
    write_text('tools/ruby_doc_ok.rb', RUBY_HEADER + <<~RB)
      # computes sum of values.
      def sum_pair(left, right)
        left + right
      end
    RB
    assert_clean('--script-paths', 'tools/ruby_doc_ok.rb')

    write_text('tools/ruby_doc_bad.rb', RUBY_HEADER + <<~RB)
      def missing_doc
        1
      end

      # gap below comment.

      def gap_doc
        2
      end

      # Starts uppercase.
      def upper_doc
        3
      end
    RB
    bad = run_check('--script-paths', 'tools/ruby_doc_bad.rb')
    assert_issues(
      bad,
      [
        ['tools/ruby_doc_bad.rb', 4, 'doc-block'],
        ['tools/ruby_doc_bad.rb', 10, 'doc-block'],
        ['tools/ruby_doc_bad.rb', 14, 'doc-block']
      ]
    )
  end

  # enforces Ruby method word and char limits while stripping self and suffixes.
  def test_ruby_func_name
    write_text('tools/ruby_name_ok.rb', RUBY_HEADER + <<~RB)
      # defines allowed names.
      module Sample
        # checks self prefix and predicate suffix.
        def self.one_two_three_four?
          true
        end

        # checks bang suffix.
        def mutate!
          true
        end

        # checks writer suffix.
        def aaaa_bbbbbb_ccccccc_dddddddd=(value)
          value
        end
      end
    RB
    assert_clean('--script-paths', 'tools/ruby_name_ok.rb')

    write_text('tools/ruby_name_bad.rb', RUBY_HEADER + <<~RB)
      # exceeds word limit.
      def one_two_three_four_five
        1
      end

      # exceeds char limit.
      def xxxx_yyyyyy_zzzzzzz_wwwwwwwww
        2
      end
    RB
    bad = run_check('--script-paths', 'tools/ruby_name_bad.rb')
    assert_issues(
      bad,
      [
        ['tools/ruby_name_bad.rb', 5, 'func-name'],
        ['tools/ruby_name_bad.rb', 10, 'func-name']
      ]
    )
  end

  # enforces the 40-line method body limit for Ruby definitions.
  def test_ruby_func_length
    body_40 = "  total += 1\n" * 39
    body_41 = "  total += 1\n" * 40
    prefix = "#{RUBY_HEADER}# adds entries.\ndef tally_items(total)\n"
    suffix = "  total\nend\n"
    write_text('tools/ruby_len_ok.rb', "#{prefix}#{body_40}#{suffix}")
    write_text('tools/ruby_len_bad.rb', "#{prefix}#{body_41}#{suffix}")

    assert_clean('--script-paths', 'tools/ruby_len_ok.rb')
    bad = run_check('--script-paths', 'tools/ruby_len_bad.rb')
    assert_issues(bad, [['tools/ruby_len_bad.rb', 5, 'func-length']])
    assert_includes bad.issues.first.message, '41 body lines'
  end

  # treats a condition after a string literal as a modifier, not a new block.
  def test_ruby_literal_modifier
    guards = "raise ArgumentError, 'empty' unless total\n'none' if total.zero?\n"
    method = "# adds entries.\ndef tally_items(total)\n#{guards}end\n"
    filler = "# keeps the module long.\n" * 45
    source = "module Outer\nmodule Inner\n#{method}#{filler}end\nend\n"
    write_text('tools/ruby_modifier.rb', "#{RUBY_HEADER}#{source}")
    assert_clean('--script-paths', 'tools/ruby_modifier.rb')
  end

  # rejects banned and single-letter Ruby params while handling splat and keyword forms.
  def test_ruby_param_names
    write_text('tools/ruby_params_ok.rb', RUBY_HEADER + <<~RB)
      # accepts descriptive splat, keyword, and block parameters.
      def run_task(*args, **options, name: nil, &block)
        [args, options, name, block]
      end
    RB
    assert_clean('--script-paths', 'tools/ruby_params_ok.rb')

    write_text('tools/ruby_params_bad.rb', RUBY_HEADER + <<~RB)
      # rejects abbreviated and single-letter parameters.
      def bad_task(buf, *x, **ctx, cb: nil, &f)
        [buf, x, ctx, cb, f]
      end
    RB
    bad = run_check('--script-paths', 'tools/ruby_params_bad.rb')
    assert_rule_lines(bad, 'tools/ruby_params_bad.rb', 'param-name', [5, 5, 5, 5, 5])
  end

  # accepts valid Ruby literals and rejects plain double-quoted strings.
  def test_ruby_quotes
    write_text('tools/ruby_quotes_ok.rb', RUBY_HEADER + <<~'RB')
      name = 'world'
      greeting = "hi #{name}"
      escaped = "a\nb"
      apostrophe = "don't"
      unicode_escape = "\u2014"
      block = <<~TEXT
        "plain inside heredoc"
      TEXT
      # "plain inside comment"
      pattern = /"plain inside regex"/
      words = %w[foo bar]
      [greeting, escaped, apostrophe, unicode_escape, block, pattern, words]
    RB
    assert_clean('--script-paths', 'tools/ruby_quotes_ok.rb')

    write_text('tools/ruby_quotes_bad.rb', "#{RUBY_HEADER}text = \"hello\"\nputs text\n")
    bad = run_check('--script-paths', 'tools/ruby_quotes_bad.rb')
    assert_issues(bad, [['tools/ruby_quotes_bad.rb', 4, 'ruby-quotes']])
  end
end
