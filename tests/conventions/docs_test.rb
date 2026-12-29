# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative 'support'

# tests doc block placement and lowercase prose enforcement.
class DocsTest < Conventions::TestCase
  REQUIRED_DOCS_BODY = <<~C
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

  UPPERCASE_PROSE_BODY = <<~C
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

  # requires doc blocks on definitions and rejects blank or code gaps.
  def test_required_blocks
    write_source('src/core/docs.c', REQUIRED_DOCS_BODY)
    result = run_check('--paths', 'src/core/docs.c')
    assert_issues(
      result,
      [
        ['src/core/docs.c', 7, 'doc-block'],
        ['src/core/docs.c', 10, 'doc-block'],
        ['src/core/docs.c', 17, 'doc-block'],
        ['src/core/docs.c', 24, 'doc-block']
      ]
    )
    refute_includes result.messages, 'declared_only'
  end

  # rejects uppercase prose in summaries, paragraphs, param, and return tags.
  def test_lowercase_rejections
    write_source('src/core/doc_bad.c', UPPERCASE_PROSE_BODY)
    result = run_check('--paths', 'src/core/doc_bad.c')
    assert_issues(
      result,
      [
        ['src/core/doc_bad.c', 6, 'doc-block'],
        ['src/core/doc_bad.c', 12, 'doc-block'],
        ['src/core/doc_bad.c', 20, 'doc-block'],
        ['src/core/doc_bad.c', 28, 'doc-block']
      ]
    )
  end

  # allows uppercase acronyms, signals, big-O notation, and project names.
  def test_allowed_capitals
    write_source('src/core/doc_ok.c', <<~C)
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
    assert_clean('--paths', 'src/core/doc_ok.c')
  end
end
