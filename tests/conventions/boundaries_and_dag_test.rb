# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative "helper"

class BoundariesAndDagTest < ConventionsTestCase
  def test_raw_alloc_policy_and_member_or_literal_masking
    add_file("src/buffer/alloc.c", HEADER + <<~C)
      /**
       * allocates memory and calls member free.
       */
      void* make_block(u64 size, Obj obj, Obj* obj_ptr) {
          const char* text = "malloc(10) calloc(1, 2) realloc(text, 4) free(text)";
          obj.free(text);
          obj_ptr->free(text);
          void* block = malloc(size);
          block = calloc(1, size);
          block = realloc(block, size * 2);
          free(block);
          return block;
      }
    C
    add_file("src/core/src/mem.c", HEADER + <<~C)
      /**
       * wraps malloc.
       */
      void* core_alloc(u64 size) {
          return malloc(size);
      }
    C
    add_file("src/core/src/arena.c", HEADER + <<~C)
      /**
       * wraps free.
       */
      void core_free(void* block) {
          free(block);
      }
    C
    result = run_check(
      "--paths",
      "src/buffer/alloc.c",
      "src/core/src/mem.c",
      "src/core/src/arena.c"
    )
    assert_exact_violations(
      result,
      [
        ["src/buffer/alloc.c", 13, "raw-alloc"],
        ["src/buffer/alloc.c", 14, "raw-alloc"],
        ["src/buffer/alloc.c", 15, "raw-alloc"],
        ["src/buffer/alloc.c", 16, "raw-alloc"],
      ]
    )
  end

  def test_raw_alloc_ignored_in_doc_comments
    add_file("src/buffer/alloc_doc.c", HEADER + <<~C)
      /**
       * avoids malloc(10), calloc(1, 2), realloc(p, 4), and free(p).
       */
      int safe_alloc(void) {
          return 0;
      }
    C
    assert_clean("--paths", "src/buffer/alloc_doc.c")
  end

  def test_no_ambient_heap_policy_and_allowed_roots
    add_file("src/editor/src/ambient_bad.c", HEADER + <<~C)
      /**
       * documents avoiding allocator_heap().
       */
      int make_item(void) {
          const char* text = "allocator_heap()";
          static_cast(void, text);
          allocator_heap();
          return 0;
      }
    C
    add_file("src/core/include/core/allocator.h", HEADER + <<~C)
      #pragma once
      /**
       * declares root heap allocator.
       */
      static inline int heap_decl(void) {
          return allocator_heap();
      }
    C
    add_file("src/core/src/allocator.c", HEADER + <<~C)
      /**
       * defines heap allocator.
       */
      int heap_def(void) {
          return allocator_heap();
      }
    C
    add_file("src/editor/src/app.c", HEADER + <<~C)
      /**
       * wires root allocator.
       */
      int boot(void) {
          return allocator_heap();
      }
    C
    result = run_check(
      "--paths",
      "src/editor/src/ambient_bad.c",
      "src/core/include/core/allocator.h",
      "src/core/src/allocator.c",
      "src/editor/src/app.c"
    )
    assert_exact_violations(result, [["src/editor/src/ambient_bad.c", 12, "no-ambient-heap"]])
  end

  def test_dag_upward_cycle_script_main_and_private_includes
    add_file("src/core/bad.c", HEADER + "#include \"term/term.h\"\n")
    add_file("src/ui/cycle.c", HEADER + "#include \"editor/app.h\"\n")
    add_file("src/script/ok.c", HEADER + "#include \"core/mem.h\"\n")
    add_file("src/script/bad.c", HEADER + <<~C)
      #include "editor/app.h"
      #include "buffer/buf.h"
      #include "lsp/client.h"
    C
    add_file("src/main.c", HEADER + <<~C)
      #include "core/mem.h"
      #include "term/term.h"
      #include "config/cfg.h"
      #include "grammar/gram.h"
      #include "editor/app.h"
      #include "lsp/client.h"
      #include "script/host.h"
    C
    add_file("src/editor/leak.c", HEADER + <<~C)
      #include "core/arena_internal.h"
      #include "ui/src/panel.h"
      #include "../core/src/private.h"
    C
    add_file("src/buffer/valid.c", HEADER + <<~C)
      #include "core/mem.h"
      #include "text/utf8.h"
    C

    result = run_check("--all", "--check-dag")
    assert_exact_violations(
      result,
      [
        ["src/core/bad.c", 6, "dag"],
        ["src/ui/cycle.c", 6, "dag"],
        ["src/script/bad.c", 6, "dag"],
        ["src/script/bad.c", 7, "dag"],
        ["src/script/bad.c", 8, "dag"],
        ["src/main.c", 11, "dag"],
        ["src/main.c", 12, "dag"],
        ["src/editor/leak.c", 6, "dag"],
        ["src/editor/leak.c", 7, "dag"],
        ["src/editor/leak.c", 8, "dag"],
      ]
    )
    assert_clean("--paths", "src/buffer/valid.c", "src/script/ok.c", "--check-dag")
  end

  def test_generated_files_in_clang_format_ignore_are_skipped
    add_file(
      "src/text/src/ucd_tables.c",
      "/* no header \u2014 generated */\nvoid* x(int i) { return malloc(1); }\n"
    )
    assert_clean("--all", "--check-dag")
    assert_clean("--paths", "src/text/src/ucd_tables.c")
  end
end
