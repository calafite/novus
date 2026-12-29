# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative 'support'

# tests parameter naming rules and function name word and length limits.
class NamingTest < Conventions::TestCase
  PARAM_NAMES_BODY = <<~C
    /**
     * checks banned names.
     */
    int sample(char* buf, int ws, int ctx, u64 idx, u64 pos) {
        return 0;
    }
    /**
     * checks single letter names.
     */
    int counters(int i, int n) {
        return i + n;
    }
    /**
     * checks descriptive names and arrays.
     */
    int clean(char* buffer, int workspace, u64 index, u64 offset, u8 bytes[16]) {
        return 0;
    }
    /**
     * checks banned function pointer param.
     */
    int with_bad_cb(void (*cb)(int count)) {
        return 0;
    }
    /**
     * checks descriptive function pointer param.
     */
    int with_good_cb(void (*callback)(int count)) {
        return 0;
    }
  C

  # rejects banned, single-letter, and callback abbreviations unless disabled.
  def test_param_names
    write_source('src/core/names.c', PARAM_NAMES_BODY)
    strict = run_check('--paths', 'src/core/names.c')
    assert_issues(
      strict,
      [
        ['src/core/names.c', 9, 'param-name'],
        ['src/core/names.c', 9, 'param-name'],
        ['src/core/names.c', 9, 'param-name'],
        ['src/core/names.c', 9, 'param-name'],
        ['src/core/names.c', 9, 'param-name'],
        ['src/core/names.c', 15, 'param-name'],
        ['src/core/names.c', 15, 'param-name'],
        ['src/core/names.c', 27, 'param-name']
      ]
    )
    %w['buf' 'ws' 'ctx' 'idx' 'pos' 'i' 'n' 'cb'].each do |name|
      assert_includes strict.messages, name
    end
    %w['buffer' 'workspace' 'index' 'offset' 'bytes' 'callback' 'count'].each do |name|
      refute_includes strict.messages, name
    end
    assert_clean('--paths', 'src/core/names.c', '--no-strict-names')
  end

  NAME_28 = 'aaaa_bbbbbb_ccccccc_dddddddd'
  NAME_29 = 'xxxx_yyyyyy_zzzzzzz_wwwwwwwww'

  FUNC_NAMES_BODY = <<~C
    int one_two_three_four_five(void);
    int #{NAME_29}(void);
    int #{NAME_28}(void);
    /**
     * five-word definition.
     */
    int alpha_beta_gamma_delta_eps(void) {
        return 0;
    }
    /**
     * 29-char definition.
     */
    int superlongidentifiernametwent9(void) {
        return 0;
    }
    /**
     * compliant four-word definition.
     */
    int four_words_only_here(void) {
        return 0;
    }
  C

  # enforces word and character limits on declarations and definitions.
  def test_func_name_limits
    assert_equal 28, NAME_28.length
    assert_equal 29, NAME_29.length

    write_source('src/core/func_names.c', FUNC_NAMES_BODY)
    strict = run_check('--paths', 'src/core/func_names.c')
    assert_issues(
      strict,
      [
        ['src/core/func_names.c', 6, 'func-name'],
        ['src/core/func_names.c', 7, 'func-name'],
        ['src/core/func_names.c', 12, 'func-name'],
        ['src/core/func_names.c', 18, 'func-name']
      ]
    )
    assert_clean(
      '--paths',
      'src/core/func_names.c',
      '--max-func-words',
      '5',
      '--max-func-chars',
      '30'
    )
    assert_clean('--paths', 'src/core/func_names.c', '--no-strict-names')
  end
end
