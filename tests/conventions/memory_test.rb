# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative 'support'

# tests raw allocation bans and ambient heap root restrictions.
class MemoryTest < Conventions::TestCase
  RAW_ALLOC_BODY = <<~C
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

  # rejects raw allocators outside mem.c and arena.c while allowing member calls.
  def test_raw_alloc
    write_source('src/buffer/alloc.c', RAW_ALLOC_BODY)
    write_source('src/core/src/mem.c', <<~C)
      /**
       * wraps malloc.
       */
      void* core_alloc(u64 size) {
          return malloc(size);
      }
    C
    write_source('src/core/src/arena.c', <<~C)
      /**
       * wraps free.
       */
      void core_free(void* block) {
          free(block);
      }
    C
    result = run_check(
      '--paths',
      'src/buffer/alloc.c',
      'src/core/src/mem.c',
      'src/core/src/arena.c'
    )
    assert_issues(
      result,
      [
        ['src/buffer/alloc.c', 13, 'raw-alloc'],
        ['src/buffer/alloc.c', 14, 'raw-alloc'],
        ['src/buffer/alloc.c', 15, 'raw-alloc'],
        ['src/buffer/alloc.c', 16, 'raw-alloc']
      ]
    )
  end

  # ignores raw allocation function names mentioned in doc comments.
  def test_raw_alloc_docs
    write_source('src/buffer/alloc_doc.c', <<~C)
      /**
       * avoids malloc(10), calloc(1, 2), realloc(pointer, 4), and free(pointer).
       */
      int safe_alloc(void) {
          return 0;
      }
    C
    assert_clean('--paths', 'src/buffer/alloc_doc.c')
  end

  AMBIENT_SOURCES = {
    'src/editor/src/ambient_bad.c' => <<~C,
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
    'src/core/include/core/allocator.h' => <<~C,
      #pragma once
      /**
       * declares root heap allocator.
       */
      static inline int heap_decl(void) {
          return allocator_heap();
      }
    C
    'src/core/src/allocator.c' =>
      "/**\n * defines heap.\n */\nint heap_def(void) {\n    return allocator_heap();\n}\n",
    'src/editor/src/app.c' =>
      "/**\n * wires root.\n */\nint boot(void) {\n    return allocator_heap();\n}\n"
  }.freeze

  # rejects allocator_heap outside the designated root files and masks literals.
  def test_no_ambient_heap
    AMBIENT_SOURCES.each do |path, body|
      write_source(path, body)
    end
    result = run_check('--paths', *AMBIENT_SOURCES.keys)
    assert_issues(result, [['src/editor/src/ambient_bad.c', 12, 'no-ambient-heap']])
  end

  # allows only the exact composition-root body in the designated test header.
  def test_allocator_boundary
    write_source('tests/unit/test_harness.h', <<~C)
      /**
       * returns the shared test allocator.
       */
      static inline Allocator test_allocator(void) {
          return allocator_heap();
      }
    C

    assert_clean('--paths', 'tests/unit/test_harness.h')
  end

  # rejects the authorized call from every other path.
  def test_allocator_wrong_path
    write_source('tests/unit/not_harness.h', <<~C)
      /**
       * returns the shared test allocator.
       */
      static inline Allocator test_allocator(void) {
          return allocator_heap();
      }
    C

    result = run_check('--paths', 'tests/unit/not_harness.h')
    assert_rule_lines(result, 'tests/unit/not_harness.h', 'no-ambient-heap', [10])
  end

  # rejects the authorized function when its body contains extra behavior.
  def test_allocator_wrong_body
    write_source('tests/unit/test_harness.h', <<~C)
      /**
       * returns the shared test allocator.
       */
      static inline Allocator test_allocator(void) {
          Allocator allocator = allocator_heap();
          return allocator;
      }
    C

    result = run_check('--paths', 'tests/unit/test_harness.h')
    assert_rule_lines(result, 'tests/unit/test_harness.h', 'no-ambient-heap', [10])
  end

  # rejects a second ambient heap call even beside the authorized definition.
  def test_allocator_duplicate
    write_source('tests/unit/test_harness.h', <<~C)
      /**
       * returns the shared test allocator.
       */
      static inline Allocator test_allocator(void) {
          return allocator_heap();
      }

      /**
       * returns another allocator.
       */
      static inline Allocator other_allocator(void) {
          return allocator_heap();
      }
    C

    result = run_check('--paths', 'tests/unit/test_harness.h')
    assert_rule_lines(result, 'tests/unit/test_harness.h', 'no-ambient-heap', [17])
  end
end
