# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative "helper"

class DensityAndFlowTest < ConventionsTestCase
  def test_func_length_boundary_and_overrides
    lines_65 = "    total += 1;\n" * 63
    lines_66 = "    total += 1;\n" * 64
    add_file("src/core/len_ok.c", HEADER + <<~C + lines_65 + "    return total;\n}\n")
      /**
       * fits within 65 body lines.
       */
      u64 fits_limit(void) {
          u64 total = 0;
    C
    add_file("src/core/len_bad.c", HEADER + <<~C + lines_66 + "    return total;\n}\n")
      /**
       * exceeds 65 body lines.
       */
      u64 over_limit(void) {
          u64 total = 0;
    C
    assert_clean("--paths", "src/core/len_ok.c")
    bad = run_check("--paths", "src/core/len_bad.c")
    assert_exact_violations(bad, [["src/core/len_bad.c", 9, "func-length"]])
    assert_includes bad.diagnostics.first.message, "66 body lines"
    assert_clean("--paths", "src/core/len_bad.c", "--max-func-lines", "66")
    assert_clean("--paths", "src/core/len_bad.c", "--no-density")
  end

  def test_param_count_boundary_void_ellipsis_and_overrides
    add_file("src/core/params_density.c", HEADER + <<~C)
      u64 decl_six(u64 one, u64 two, u64 three, u64 four, u64 five, u64 six);
      /**
       * ignores void in parameter count.
       */
      u64 zero_ok(void) {
          return 0;
      }
      /**
       * accepts five parameters plus ellipsis.
       */
      u64 five_ok(u64 one, u64 two, u64 three, u64 four, u64 five, ...) {
          return one + two + three + four + five;
      }
      /**
       * exceeds five parameters.
       */
      u64 six_bad(u64 one, u64 two, u64 three, u64 four, u64 five, u64 six) {
          return one + two + three + four + five + six;
      }
    C
    result = run_check("--paths", "src/core/params_density.c")
    assert_exact_violations(result, [["src/core/params_density.c", 22, "param-count"]])
    assert_includes result.diagnostics.first.message, "six_bad"
    assert_clean("--paths", "src/core/params_density.c", "--max-params", "6")
    assert_clean("--paths", "src/core/params_density.c", "--no-density")
  end

  def test_nesting_depth_boundary_and_literal_braces
    add_file("src/core/nest_ok.c", HEADER + <<~C)
      /**
       * four levels of inner nesting with literal braces.
       */
      int depth_four(bool flag) {
          const char* text = "{{{{{{";
          char open_brace = '{';
          static_cast(void, text);
          static_cast(void, open_brace);
          if (flag) {
              if (flag) {
                  if (flag) {
                      if (flag) {
                          return 1;
                      }
                  }
              }
          }
          return 0;
      }
    C
    add_file("src/core/nest_bad.c", HEADER + <<~C)
      /**
       * five levels of inner nesting.
       */
      int depth_five(bool flag) {
          if (flag) {
              if (flag) {
                  if (flag) {
                      if (flag) {
                          if (flag) {
                              return 1;
                          }
                      }
                  }
              }
          }
          return 0;
      }
    C
    assert_clean("--paths", "src/core/nest_ok.c")
    bad = run_check("--paths", "src/core/nest_bad.c")
    assert_exact_violations(bad, [["src/core/nest_bad.c", 9, "nesting-depth"]])
    assert_includes bad.diagnostics.first.message, "nesting depth 5"
    assert_clean("--paths", "src/core/nest_bad.c", "--max-nesting", "5")
    assert_clean("--paths", "src/core/nest_bad.c", "--no-density")
  end

  def test_line_length_boundary_multibyte_utf8_and_override
    prefix = 'const char* text = "'
    suffix = '";'
    line_100 = "#{prefix}#{"a" * (100 - prefix.length - suffix.length)}#{suffix}"
    line_101 = "#{prefix}#{"b" * (101 - prefix.length - suffix.length)}#{suffix}"
    utf8_100 = "#{prefix}#{"\u00e9" * (100 - prefix.length - suffix.length)}#{suffix}"
    assert_equal 100, line_100.length
    assert_equal 101, line_101.length
    assert_equal 100, utf8_100.length

    add_file("src/core/line_ok.c", HEADER + "#{line_100}\n#{utf8_100}\n")
    add_file("src/core/line_bad.c", HEADER + "#{line_101}\n")
    assert_clean("--paths", "src/core/line_ok.c")
    bad = run_check("--paths", "src/core/line_bad.c")
    assert_exact_violations(bad, [["src/core/line_bad.c", 6, "line-length"]])
    assert_includes bad.diagnostics.first.message, "101 characters"
    assert_clean("--paths", "src/core/line_bad.c", "--max-line-len", "101")
  end

  def test_no_ternary_in_code_and_macros_with_masking
    add_file("src/core/ternary.c", HEADER + <<~C)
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
    result = run_check("--paths", "src/core/ternary.c")
    assert_exact_violations(
      result,
      [
        ["src/core/ternary.c", 6, "no-ternary"],
        ["src/core/ternary.c", 15, "no-ternary"],
      ]
    )
    assert_clean("--paths", "src/core/ternary.c", "--no-density")
  end

  def test_complex_condition_rules_and_guards
    add_file("src/core/cond_ok.c", HEADER + <<~C)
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
    add_file("src/core/cond_bad.c", HEADER + <<~C)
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
    assert_clean("--paths", "src/core/cond_ok.c")
    bad = run_check("--paths", "src/core/cond_bad.c")
    assert_exact_violations(
      bad,
      [
        ["src/core/cond_bad.c", 10, "complex-condition"],
        ["src/core/cond_bad.c", 13, "complex-condition"],
        ["src/core/cond_bad.c", 16, "complex-condition"],
        ["src/core/cond_bad.c", 20, "complex-condition"],
        ["src/core/cond_bad.c", 23, "complex-condition"],
      ]
    )
    assert_clean("--paths", "src/core/cond_bad.c", "--no-density")
  end
end
