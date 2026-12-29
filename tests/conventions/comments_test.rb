# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative 'support'

# tests inline comment bans, allowed lint directives, and em-dash checks.
class CommentsTest < Conventions::TestCase
  # allows doc comments, NOLINT range directives, and comment-like strings.
  def test_valid_comments
    write_source('src/core/comments_ok.c', <<~C)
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
    assert_clean('--paths', 'src/core/comments_ok.c')
  end

  # rejects line comments, non-doc block comments, and NOLINT explanations.
  def test_disallowed_comments
    write_source('src/core/comments_bad.c', <<~C)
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
    result = run_check('--paths', 'src/core/comments_bad.c')
    assert_issues(
      result,
      [
        ['src/core/comments_bad.c', 10, 'inline-comment'],
        ['src/core/comments_bad.c', 11, 'inline-comment'],
        ['src/core/comments_bad.c', 12, 'inline-comment']
      ]
    )
  end

  # rejects em-dashes inside doc comments and strings without inline comment noise.
  def test_em_dash_literals
    write_source('src/core/dash.c', <<~C)
      /** note \u2014 forbidden */
      const char* text = "bad \u2014 dash";
    C
    result = run_check('--paths', 'src/core/dash.c')
    assert_issues(
      result,
      [
        ['src/core/dash.c', 6, 'em-dash'],
        ['src/core/dash.c', 7, 'em-dash']
      ]
    )
  end
end
