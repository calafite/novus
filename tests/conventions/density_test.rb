# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative 'support'

# tests function length, parameter count, nesting depth, and line length limits.
class DensityTest < Conventions::TestCase
  NEST_OK_BODY = <<~C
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

  NEST_BAD_BODY = <<~C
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

  # checks the 65-line body threshold, override flag, and no-density switch.
  def test_func_length
    lines_65 = "    total += 1;\n" * 63
    lines_66 = "    total += 1;\n" * 64
    prefix = "/**\n * body limit.\n */\nu64 check_limit(void) {\n    u64 total = 0;\n"
    suffix = "    return total;\n}\n"
    write_source('src/core/len_ok.c', prefix + lines_65 + suffix)
    write_source('src/core/len_bad.c', prefix + lines_66 + suffix)

    assert_clean('--paths', 'src/core/len_ok.c')
    bad = run_check('--paths', 'src/core/len_bad.c')
    assert_issues(bad, [['src/core/len_bad.c', 9, 'func-length']])
    assert_includes bad.issues.first.message, '66 body lines'
    assert_clean('--paths', 'src/core/len_bad.c', '--max-func-lines', '66')
    assert_clean('--paths', 'src/core/len_bad.c', '--no-density')
  end

  # checks the 5-param limit, void, ellipsis, ignored decls, and overrides.
  def test_param_count
    write_source('src/core/params_density.c', <<~C)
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
    result = run_check('--paths', 'src/core/params_density.c')
    assert_issues(result, [['src/core/params_density.c', 22, 'param-count']])
    assert_includes result.issues.first.message, 'six_bad'
    assert_clean('--paths', 'src/core/params_density.c', '--max-params', '6')
    assert_clean('--paths', 'src/core/params_density.c', '--no-density')
  end

  # checks the 4-level nesting limit, literal brace masking, and overrides.
  def test_nesting_depth
    write_source('src/core/nest_ok.c', NEST_OK_BODY)
    write_source('src/core/nest_bad.c', NEST_BAD_BODY)

    assert_clean('--paths', 'src/core/nest_ok.c')
    bad = run_check('--paths', 'src/core/nest_bad.c')
    assert_issues(bad, [['src/core/nest_bad.c', 9, 'nesting-depth']])
    assert_includes bad.issues.first.message, 'nesting depth 5'
    assert_clean('--paths', 'src/core/nest_bad.c', '--max-nesting', '5')
    assert_clean('--paths', 'src/core/nest_bad.c', '--no-density')
  end

  # checks the 100-char line limit using ASCII and multibyte UTF-8 characters.
  def test_line_length
    prefix = 'const char* text = "'
    suffix = '";'
    line_100 = "#{prefix}#{'a' * (100 - prefix.length - suffix.length)}#{suffix}"
    line_101 = "#{prefix}#{'b' * (101 - prefix.length - suffix.length)}#{suffix}"
    utf8_100 = "#{prefix}#{"\u00e9" * (100 - prefix.length - suffix.length)}#{suffix}"
    assert_equal 100, line_100.length
    assert_equal 101, line_101.length
    assert_equal 100, utf8_100.length

    write_source('src/core/line_ok.c', "#{line_100}\n#{utf8_100}\n")
    write_source('src/core/line_bad.c', "#{line_101}\n")
    assert_clean('--paths', 'src/core/line_ok.c')
    bad = run_check('--paths', 'src/core/line_bad.c')
    assert_issues(bad, [['src/core/line_bad.c', 6, 'line-length']])
    assert_includes bad.issues.first.message, '101 characters'
    assert_clean('--paths', 'src/core/line_bad.c', '--max-line-len', '101')
  end
end
