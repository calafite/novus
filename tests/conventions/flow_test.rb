# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative 'support'

# tests ternary bans and complex boolean condition restrictions.
class FlowTest < Conventions::TestCase
  COMPLEX_BODY = <<~C
    /**
     * stacks and wraps boolean conditions.
     */
    u32 bad_conditions(bool alpha, bool beta, bool gamma) {
        if (alpha && beta && gamma) {
            return 1;
        }
        if (alpha || beta && gamma) {
            return 2;
        }
        if (alpha
            && beta) {
            return 3;
        }
        while (alpha && beta && gamma) {
            return 4;
        }
        while (alpha
            || beta) {
            return 5;
        }
        return 0;
    }
  C

  # rejects ternaries in code and macros while masking docs and literals.
  def test_no_ternary
    write_source('src/core/ternary.c', <<~C)
      #define PICK(first, second) ((first) ? (first) : (second))
      /**
       * checks ternary handling with ? ignored in doc.
       */
      u32 check_ternary(bool flag, u32 first, u32 second) {
          const char* text = "a?b";
          char mark = '?';
          static_cast(void, text);
          static_cast(void, mark);
          return flag ? first : second;
      }
    C
    result = run_check('--paths', 'src/core/ternary.c')
    assert_issues(
      result,
      [
        ['src/core/ternary.c', 6, 'no-ternary'],
        ['src/core/ternary.c', 15, 'no-ternary']
      ]
    )
    assert_clean('--paths', 'src/core/ternary.c', '--no-density')
  end

  # allows two-clause conditions, bitwise ops, multi-line calls, and do-while.
  def test_simple_conditions
    write_source('src/core/cond_ok.c', <<~C)
      /**
       * keeps conditions simple.
       */
      u32 simple_conditions(u32 first, u32 second, u32 mask) {
          if (first && second) {
              return 1;
          }
          if ((first & mask) && second) {
              return 2;
          }
          if (some_fn(
              first, second
          )) {
              return 3;
          }
          do {
              break;
          } while (false);
          return 0;
      }
    C
    assert_clean('--paths', 'src/core/cond_ok.c')
  end

  # rejects stacked and multi-line boolean conditions on if and while.
  def test_complex_conditions
    write_source('src/core/cond_bad.c', COMPLEX_BODY)
    bad = run_check('--paths', 'src/core/cond_bad.c')
    assert_issues(
      bad,
      [
        ['src/core/cond_bad.c', 10, 'complex-condition'],
        ['src/core/cond_bad.c', 13, 'complex-condition'],
        ['src/core/cond_bad.c', 16, 'complex-condition'],
        ['src/core/cond_bad.c', 20, 'complex-condition'],
        ['src/core/cond_bad.c', 23, 'complex-condition']
      ]
    )
    assert_clean('--paths', 'src/core/cond_bad.c', '--no-density')
  end
end
