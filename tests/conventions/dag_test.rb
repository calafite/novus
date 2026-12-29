# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative 'support'

# tests module DAG boundaries, private include leaks, and ignore lists.
class DagTest < Conventions::TestCase
  MAIN_INCLUDES = <<~C
    #include "core/mem.h"
    #include "term/term.h"
    #include "config/cfg.h"
    #include "grammar/gram.h"
    #include "editor/app.h"
    #include "lsp/client.h"
    #include "script/host.h"
  C

  # rejects upward edges, cycles, script leaks, main leaks, and private headers.
  def test_dag_boundaries
    write_source('src/core/bad.c', "#include \"term/term.h\"\n")
    write_source('src/ui/cycle.c', "#include \"editor/app.h\"\n")
    write_source('src/script/ok.c', "#include \"core/mem.h\"\n")
    write_source('src/script/bad.c', <<~C)
      #include "editor/app.h"
      #include "buffer/buf.h"
      #include "lsp/client.h"
    C
    write_source('src/main.c', MAIN_INCLUDES)
    write_source('src/editor/leak.c', <<~C)
      #include "core/arena_internal.h"
      #include "ui/src/panel.h"
      #include "../core/src/private.h"
    C
    write_source('src/buffer/valid.c', "#include \"core/mem.h\"\n#include \"text/utf8.h\"\n")

    result = run_check('--all', '--check-dag')
    assert_issues(
      result,
      [
        ['src/core/bad.c', 6, 'dag'],
        ['src/ui/cycle.c', 6, 'dag'],
        ['src/script/bad.c', 6, 'dag'],
        ['src/script/bad.c', 7, 'dag'],
        ['src/script/bad.c', 8, 'dag'],
        ['src/main.c', 11, 'dag'],
        ['src/main.c', 12, 'dag'],
        ['src/editor/leak.c', 6, 'dag'],
        ['src/editor/leak.c', 7, 'dag'],
        ['src/editor/leak.c', 8, 'dag']
      ]
    )
    assert_clean('--paths', 'src/buffer/valid.c', 'src/script/ok.c', '--check-dag')
  end

  # checks test sources for conventions while keeping DAG inventory src-only.
  def test_dag_scope
    write_source('src/core/dag_regression.c', "#include \"term/term.h\"\n")
    write_source('tests/unit/dag_regression.c', <<~C)
      #include "editor/app.h"

      /**
       * returns the ambient heap.
       */
      void* test_value(void) {
          return allocator_heap();
      }
    C

    result = run_check('--all', '--check-dag')
    assert_issues(
      result,
      [
        ['src/core/dag_regression.c', 6, 'dag'],
        ['tests/unit/dag_regression.c', 12, 'no-ambient-heap']
      ]
    )
    test_dag = result.issues.any? do |issue|
      issue.path == 'tests/unit/dag_regression.c' && issue.rule == 'dag'
    end
    refute test_dag
  end

  # skips generated files listed in clang-format-ignore across all modes.
  def test_format_ignore_skip
    write_text(
      'src/text/src/ucd_tables.c',
      "/* no header \u2014 generated */\nvoid* make_val(int count) { return malloc(1); }\n"
    )
    assert_clean('--all', '--check-dag')
    assert_clean('--paths', 'src/text/src/ucd_tables.c')
  end
end
