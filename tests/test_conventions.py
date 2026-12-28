# author: Walter Linhares
# created: 2026-12-27
# modified: 2026-12-28

"""Exercise Novus C23 convention and DAG checks against temporary fixtures."""

import os
import pathlib
import subprocess
import tempfile
import unittest

TOOL = pathlib.Path(__file__).parents[1] / "tools" / "check_conventions.py"
HEADER = (
    "/*\n"
    " * author: Walter Linhares\n"
    " * created: 2026-12-27\n"
    " * modified: 2026-12-27\n"
    " */\n"
)


class ConventionsCheckTest(unittest.TestCase):
    """Verify file-level convention rules and module DAG enforcement."""

    def setUp(self):
        """Create an isolated temporary repository containing the checker."""
        self.temp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.temp.name)
        (self.root / ".clang-format-ignore").write_text(
            "src/text/src/ucd_tables.c\nsrc/text/src/ucd_tables.h\n",
            encoding="utf-8",
        )
        (self.root / "tools").mkdir()
        (self.root / "tools" / "check_conventions.py").write_bytes(TOOL.read_bytes())
        (self.root / "src").mkdir()

    def tearDown(self):
        """Delete the temporary repository after each test."""
        self.temp.cleanup()

    def add_file(self, path, content):
        """Create a fixture file and any missing parent directories."""
        target = self.root / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content, encoding="utf-8")

    def run_check(self, *args):
        """Execute check_conventions.py in the temporary fixture directory."""
        return subprocess.run(
            ["python3", "tools/check_conventions.py", *args],
            cwd=self.root,
            text=True,
            capture_output=True,
            check=False,
            env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
        )

    def test_valid_compliant_file_passes_all_checks(self):
        """Accept compliant headers, attributes, multi-line signatures, and inline helpers."""
        self.add_file(
            "src/buffer/sample.h",
            HEADER
            + "#pragma once\n"
            + '#include "core/types.h"\n\n'
            + "/**\n"
            + " * computes a UTF-8 byte offset.\n"
            + " *\n"
            + " * @param base starting offset.\n"
            + " * @param delta bytes to advance.\n"
            + " * @return combined offset.\n"
            + " */\n"
            + "static inline u64 advance_offset(u64 base, u64 delta) {\n"
            + "    return base + delta;\n"
            + "}\n",
        )
        self.add_file(
            "src/buffer/sample.c",
            HEADER
            + '#include "buffer/sample.h"\n'
            + '#include "text/utf8.h"\n\n'
            + "/**\n"
            + " * updates buffer content using POSIX semantics.\n"
            + " *\n"
            + " * @param buffer target buffer.\n"
            + " * @param workspace active workspace.\n"
            + " * @param index line index.\n"
            + " * @param offset byte offset.\n"
            + " * @return zero on success.\n"
            + " */\n"
            + "[[nodiscard]] int update_buffer(\n"
            + "    Buffer* buffer,\n"
            + "    Workspace* workspace,\n"
            + "    u64 index,\n"
            + "    u64 offset\n"
            + ") {\n"
            + "    return 0;\n"
            + "}\n",
        )
        result = self.run_check("--all", "--check-dag")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_rejects_missing_malformed_and_bad_chronology_headers(self):
        """Reject missing headers, malformed metadata, and inverted dates."""
        self.add_file("src/core/missing.c", "int value;\n")
        self.add_file(
            "src/core/chronology.c",
            "/*\n * author: Walter\n * created: 2026-12-28\n * modified: 2026-12-27\n */\n",
        )
        result = self.run_check("--paths", "src/core/missing.c", "src/core/chronology.c")
        self.assertEqual(result.returncode, 1)
        self.assertIn("src/core/missing.c:1: header:", result.stderr)
        self.assertIn("src/core/chronology.c:1: header:", result.stderr)

    def test_rejects_em_dash_anywhere_including_comments(self):
        """Reject U+2014 em-dash characters inside comments and code."""
        self.add_file(
            "src/core/dash.c",
            HEADER + "/* note \u2014 forbidden */\nint value;\n",
        )
        result = self.run_check("--paths", "src/core/dash.c")
        self.assertEqual(result.returncode, 1)
        self.assertIn("src/core/dash.c:6: em-dash:", result.stderr)

    def test_raw_alloc_policy_and_comment_string_masking(self):
        """Reject raw allocation outside core allocators while ignoring comments and strings."""
        self.add_file(
            "src/buffer/alloc.c",
            HEADER
            + "/**\n * allocates memory.\n */\n"
            + "void* make_block(u64 size) {\n"
            + '    const char* text = "malloc(10)";\n'
            + "    /* free(text); */\n"
            + "    // calloc(1, 2);\n"
            + "    void* block = malloc(size);\n"
            + "    free(block);\n"
            + "    return block;\n"
            + "}\n",
        )
        self.add_file(
            "src/core/src/mem.c",
            HEADER
            + "/**\n * wraps allocator.\n */\n"
            + "void* core_alloc(u64 size) {\n"
            + "    return malloc(size);\n"
            + "}\n",
        )
        result = self.run_check("--paths", "src/buffer/alloc.c", "src/core/src/mem.c")
        self.assertEqual(result.returncode, 1)
        self.assertIn("src/buffer/alloc.c:13: raw-alloc:", result.stderr)
        self.assertIn("src/buffer/alloc.c:14: raw-alloc:", result.stderr)
        self.assertNotIn("src/buffer/alloc.c:10:", result.stderr)
        self.assertNotIn("src/buffer/alloc.c:11:", result.stderr)
        self.assertNotIn("src/buffer/alloc.c:12:", result.stderr)
        self.assertNotIn("src/core/src/mem.c", result.stderr)

    def test_doc_block_required_and_declarations_ignored(self):
        """Flag missing docs on public and static functions while ignoring declarations."""
        self.add_file(
            "src/core/docs.c",
            HEADER
            + "int declared_only(int count);\n"
            + "static int undocumented_static(void) {\n"
            + "    if (1) {\n"
            + "        return 1;\n"
            + "    }\n"
            + "    return 0;\n"
            + "}\n"
            + "int undocumented_public(void) {\n"
            + "    return undocumented_static();\n"
            + "}\n"
            + "/**\n * Starts uppercase.\n */\n"
            + "int bad_case(void) {\n"
            + "    return 0;\n"
            + "}\n",
        )
        result = self.run_check("--paths", "src/core/docs.c")
        self.assertEqual(result.returncode, 1)
        self.assertIn("undocumented_static", result.stderr)
        self.assertIn("undocumented_public", result.stderr)
        self.assertIn("must start lowercase", result.stderr)
        self.assertNotIn("declared_only", result.stderr)

    def test_param_name_checks_and_no_strict_flag(self):
        """Reject banned parameter names by default and allow disabling with flag."""
        self.add_file(
            "src/core/names.c",
            HEADER
            + "/**\n * checks banned names.\n */\n"
            + "int sample(char* buf, int ws, int i, u64 idx, u64 pos) {\n"
            + "    return 0;\n"
            + "}\n"
            + "/**\n * checks descriptive names.\n */\n"
            + "int clean(char* buffer, int workspace, u64 index, u64 offset) {\n"
            + "    return 0;\n"
            + "}\n",
        )
        strict = self.run_check("--paths", "src/core/names.c")
        self.assertEqual(strict.returncode, 1)
        for banned in ("'buf'", "'ws'", "'i'", "'idx'", "'pos'"):
            self.assertIn(banned, strict.stderr)
        for allowed in ("'buffer'", "'workspace'", "'index'", "'offset'"):
            self.assertNotIn(allowed, strict.stderr)
        relaxed = self.run_check("--paths", "src/core/names.c", "--no-strict-names")
        self.assertEqual(relaxed.returncode, 0, relaxed.stderr)

    def test_dag_rejects_upward_cycle_and_private_headers(self):
        """Detect upward includes, cycles, and cross-module private header leakage."""
        self.add_file(
            "src/core/bad.c",
            HEADER + '#include "term/term.h"\n',
        )
        self.add_file(
            "src/ui/cycle.c",
            HEADER + '#include "editor/app.h"\n',
        )
        self.add_file(
            "src/editor/leak.c",
            HEADER + '#include "core/arena_internal.h"\n'
            + '#include "ui/src/panel.h"\n',
        )
        self.add_file(
            "src/buffer/valid.c",
            HEADER + '#include "core/mem.h"\n#include "text/utf8.h"\n',
        )
        result = self.run_check("--all", "--check-dag")
        self.assertEqual(result.returncode, 1)
        self.assertIn("src/core/bad.c:6: dag:", result.stderr)
        self.assertIn("src/ui/cycle.c:6: dag:", result.stderr)
        self.assertIn("src/editor/leak.c:6: dag:", result.stderr)
        self.assertIn("src/editor/leak.c:7: dag:", result.stderr)
        self.assertNotIn("src/buffer/valid.c", result.stderr)
        scoped = self.run_check("--paths", "src/buffer/valid.c", "--check-dag")
        self.assertEqual(scoped.returncode, 0, scoped.stderr)

    def test_generated_files_in_clang_format_ignore_are_skipped(self):
        """Ignore generated files listed in .clang-format-ignore."""
        self.add_file(
            "src/text/src/ucd_tables.c",
            "/* no header \u2014 generated */\nvoid* x(int i) { return malloc(1); }\n",
        )
        result = self.run_check("--all", "--check-dag")
        self.assertEqual(result.returncode, 0, result.stderr)
        explicit = self.run_check("--paths", "src/text/src/ucd_tables.c")
        self.assertEqual(explicit.returncode, 0, explicit.stderr)

    def test_numeric_type_rule_and_types_header_exemption(self):
        """Reject raw numeric types outside core/types.h while ignoring comments and strings."""
        self.add_file(
            "src/core/numeric.c",
            HEADER
            + "/**\n * tests numeric aliases.\n */\n"
            + "u64 check_numeric(u32 count, usize bytes) {\n"
            + '    const char* note = "uint64_t size_t";\n'
            + "    /* int32_t ptrdiff_t */\n"
            + "    // uintptr_t intptr_t\n"
            + "    uint64_t bad_count = count;\n"
            + "    size_t bad_bytes = bytes;\n"
            + "    return bad_count + bad_bytes;\n"
            + "}\n",
        )
        self.add_file(
            "src/core/include/core/types.h",
            HEADER
            + "#pragma once\n"
            + "#define u64 uint64_t\n"
            + "#define usize size_t\n",
        )
        result = self.run_check(
            "--paths", "src/core/numeric.c", "src/core/include/core/types.h"
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("src/core/numeric.c:13: numeric-type:", result.stderr)
        self.assertIn("src/core/numeric.c:14: numeric-type:", result.stderr)
        self.assertNotIn("src/core/numeric.c:10:", result.stderr)
        self.assertNotIn("src/core/numeric.c:11:", result.stderr)
        self.assertNotIn("src/core/numeric.c:12:", result.stderr)
        self.assertNotIn("src/core/include/core/types.h", result.stderr)

    def test_raw_cast_rule_and_false_positive_exclusions(self):
        """Reject C-style casts while allowing compound literals, cast macros, and expressions."""
        self.add_file(
            "src/core/casts.c",
            HEADER
            + "/**\n * tests raw cast detection.\n */\n"
            + "u32 check_casts(void* memory, bool flag, u64 value) {\n"
            + '    const char* text = "(u32)value";\n'
            + "    /* (Arena*)memory */\n"
            + "    Arena* arena = reinterpret_cast(Arena*, memory);\n"
            + "    u8* mutable = const_cast(u8*, memory);\n"
            + "    u64 width = sizeof(u64);\n"
            + "    ByteSlice empty = (ByteSlice){ 0 };\n"
            + "    u64 combined = (value) + 1;\n"
            + "    u32 chosen = (flag) ? 1U : 0U;\n"
            + "    static_cast(void, arena);\n"
            + "    static_cast(void, mutable);\n"
            + "    static_cast(void, empty);\n"
            + "    static_cast(void, width);\n"
            + "    static_cast(void, combined);\n"
            + "    static_cast(void, chosen);\n"
            + "    (void)text;\n"
            + "    Arena* bad_arena = (Arena*)memory;\n"
            + "    const u8* bad_bytes = (const u8*)\"abc\";\n"
            + "    u32 bad_num = (u32)value;\n"
            + "    return bad_arena != nullptr && bad_bytes != nullptr ? bad_num : 0;\n"
            + "}\n",
        )
        self.add_file(
            "src/core/include/core/types.h",
            HEADER
            + "#pragma once\n"
            + "#define static_cast(type, value) ((type)(value))\n",
        )
        result = self.run_check(
            "--paths", "src/core/casts.c", "src/core/include/core/types.h", "--no-density"
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("src/core/casts.c:24: raw-cast:", result.stderr)
        self.assertIn("src/core/casts.c:25: raw-cast:", result.stderr)
        self.assertIn("src/core/casts.c:26: raw-cast:", result.stderr)
        self.assertIn("src/core/casts.c:27: raw-cast:", result.stderr)
        for allowed_line in range(10, 24):
            self.assertNotIn(f"src/core/casts.c:{allowed_line}:", result.stderr)
        self.assertNotIn("src/core/include/core/types.h", result.stderr)

    def test_cli_error_returns_exit_code_two(self):
        """Return exit code 2 when invoked without a mode or with missing file."""
        empty = self.run_check()
        self.assertEqual(empty.returncode, 2)
        missing = self.run_check("--paths", "src/core/nope.c")
        self.assertEqual(missing.returncode, 2)

    def test_func_length_rule_and_thresholds(self):
        """Flag functions exceeding max body lines and honor overrides and --no-density."""
        lines_65 = "".join("    total += 1;\n" for _ in range(63))
        lines_66 = "".join("    total += 1;\n" for _ in range(64))
        self.add_file(
            "src/core/len_ok.c",
            HEADER
            + "/**\n * fits within 65 body lines.\n */\n"
            + "u64 fits_limit(void) {\n"
            + "    u64 total = 0;\n"
            + lines_65
            + "    return total;\n"
            + "}\n",
        )
        self.add_file(
            "src/core/len_bad.c",
            HEADER
            + "/**\n * exceeds 65 body lines.\n */\n"
            + "u64 over_limit(void) {\n"
            + "    u64 total = 0;\n"
            + lines_66
            + "    return total;\n"
            + "}\n",
        )
        ok_default = self.run_check("--paths", "src/core/len_ok.c")
        self.assertEqual(ok_default.returncode, 0, ok_default.stderr)
        bad_default = self.run_check("--paths", "src/core/len_bad.c")
        self.assertEqual(bad_default.returncode, 1)
        self.assertIn("func-length:", bad_default.stderr)
        self.assertIn("over_limit", bad_default.stderr)
        self.assertIn("66 body lines", bad_default.stderr)
        raised = self.run_check("--paths", "src/core/len_bad.c", "--max-func-lines", "66")
        self.assertEqual(raised.returncode, 0, raised.stderr)
        disabled = self.run_check("--paths", "src/core/len_bad.c", "--no-density")
        self.assertEqual(disabled.returncode, 0, disabled.stderr)

    def test_param_count_rule_and_thresholds(self):
        """Flag definitions exceeding max params while ignoring declarations and --no-density."""
        self.add_file(
            "src/core/params_density.c",
            HEADER
            + "u64 decl_six(u64 one, u64 two, u64 three, u64 four, u64 five, u64 six);\n"
            + "/**\n * accepts five parameters.\n */\n"
            + "u64 five_ok(u64 one, u64 two, u64 three, u64 four, u64 five) {\n"
            + "    return one + two + three + four + five;\n"
            + "}\n"
            + "/**\n * exceeds five parameters.\n */\n"
            + "u64 six_bad(u64 one, u64 two, u64 three, u64 four, u64 five, u64 six) {\n"
            + "    return one + two + three + four + five + six;\n"
            + "}\n",
        )
        default = self.run_check("--paths", "src/core/params_density.c")
        self.assertEqual(default.returncode, 1)
        self.assertIn("param-count:", default.stderr)
        self.assertIn("six_bad", default.stderr)
        self.assertNotIn("five_ok", default.stderr)
        self.assertNotIn("decl_six", default.stderr)
        raised = self.run_check("--paths", "src/core/params_density.c", "--max-params", "6")
        self.assertEqual(raised.returncode, 0, raised.stderr)
        disabled = self.run_check("--paths", "src/core/params_density.c", "--no-density")
        self.assertEqual(disabled.returncode, 0, disabled.stderr)

    def test_no_ternary_rule_and_masking(self):
        """reject ternary operators in code and macros while ignoring comments and literals."""
        self.add_file(
            "src/core/ternary.c",
            HEADER
            + "#define PICK(first, second) ((first) ? (first) : (second))\n"
            + "/**\n * checks ternary handling.\n */\n"
            + "u32 check_ternary(bool flag, u32 first, u32 second) {\n"
            + '    const char* text = "a?b";\n'
            + "    char mark = '?';\n"
            + "    // flag ? first : second\n"
            + "    /* flag ? second : first */\n"
            + "    static_cast(void, text);\n"
            + "    static_cast(void, mark);\n"
            + "    return flag ? first : second;\n"
            + "}\n",
        )
        result = self.run_check("--paths", "src/core/ternary.c")
        self.assertEqual(result.returncode, 1)
        self.assertIn(
            "src/core/ternary.c:6: no-ternary: ternary operator is forbidden; use if/else or a helper",
            result.stderr,
        )
        self.assertIn(
            "src/core/ternary.c:17: no-ternary: ternary operator is forbidden; use if/else or a helper",
            result.stderr,
        )
        for ignored_line in (11, 12, 13, 14):
            self.assertNotIn(f"src/core/ternary.c:{ignored_line}:", result.stderr)
        disabled = self.run_check("--paths", "src/core/ternary.c", "--no-density")
        self.assertEqual(disabled.returncode, 0, disabled.stderr)

    def test_complex_condition_rule(self):
        """reject stacked or multi-line boolean conditions while allowing simple guards."""
        self.add_file(
            "src/core/cond_ok.c",
            HEADER
            + "/**\n * keeps conditions simple.\n */\n"
            + "u32 simple_conditions(u32 first, u32 second, u32 mask) {\n"
            + "    if (first && second) {\n"
            + "        return 1;\n"
            + "    }\n"
            + "    if ((first & mask) && second) {\n"
            + "        return 2;\n"
            + "    }\n"
            + "    if (some_fn(\n"
            + "        first, second\n"
            + "    )) {\n"
            + "        return 3;\n"
            + "    }\n"
            + "    do {\n"
            + "        break;\n"
            + "    } while (false);\n"
            + "    return 0;\n"
            + "}\n",
        )
        self.add_file(
            "src/core/cond_bad.c",
            HEADER
            + "/**\n * stacks and wraps boolean conditions.\n */\n"
            + "u32 bad_conditions(bool alpha, bool beta, bool gamma) {\n"
            + "    if (alpha && beta && gamma) {\n"
            + "        return 1;\n"
            + "    }\n"
            + "    if (alpha || beta && gamma) {\n"
            + "        return 2;\n"
            + "    }\n"
            + "    if (alpha\n"
            + "        && beta) {\n"
            + "        return 3;\n"
            + "    }\n"
            + "    while (alpha && beta && gamma) {\n"
            + "        return 4;\n"
            + "    }\n"
            + "    return 0;\n"
            + "}\n",
        )
        ok_result = self.run_check("--paths", "src/core/cond_ok.c")
        self.assertEqual(ok_result.returncode, 0, ok_result.stderr)
        bad_result = self.run_check("--paths", "src/core/cond_bad.c")
        self.assertEqual(bad_result.returncode, 1)
        self.assertIn(
            "src/core/cond_bad.c:10: complex-condition: condition stacks 3 or more boolean clauses; split into guards, locals, or a helper",
            bad_result.stderr,
        )
        self.assertIn(
            "src/core/cond_bad.c:13: complex-condition: condition stacks 3 or more boolean clauses; split into guards, locals, or a helper",
            bad_result.stderr,
        )
        self.assertIn(
            "src/core/cond_bad.c:16: complex-condition: multi-line boolean condition; split into guards, locals, or a helper",
            bad_result.stderr,
        )
        self.assertIn(
            "src/core/cond_bad.c:20: complex-condition: condition stacks 3 or more boolean clauses; split into guards, locals, or a helper",
            bad_result.stderr,
        )
        disabled = self.run_check("--paths", "src/core/cond_bad.c", "--no-density")
        self.assertEqual(disabled.returncode, 0, disabled.stderr)


    def test_no_ambient_heap_policy_and_comment_string_masking(self):
        """Reject allocator_heap calls outside allowed roots while ignoring comments and strings."""
        self.add_file(
            "src/editor/src/ambient_bad.c",
            HEADER
            + "/**\n * allocates memory.\n */\n"
            + "int make_item(void) {\n"
            + '    const char* text = "allocator_heap()";\n'
            + "    /* allocator_heap(); */\n"
            + "    // allocator_heap();\n"
            + "    allocator_heap();\n"
            + "    return 0;\n"
            + "}\n",
        )
        self.add_file(
            "src/editor/src/app.c",
            HEADER
            + "/**\n * wires root allocator.\n */\n"
            + "int boot(void) {\n"
            + "    allocator_heap();\n"
            + "    return 0;\n"
            + "}\n",
        )
        self.add_file(
            "src/core/src/allocator.c",
            HEADER
            + "/**\n * returns heap allocator.\n */\n"
            + "int heap_def(void) {\n"
            + "    allocator_heap();\n"
            + "    return 0;\n"
            + "}\n",
        )
        result = self.run_check(
            "--paths",
            "src/editor/src/ambient_bad.c",
            "src/editor/src/app.c",
            "src/core/src/allocator.c",
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("src/editor/src/ambient_bad.c:13: no-ambient-heap:", result.stderr)
        self.assertNotIn("src/editor/src/ambient_bad.c:10:", result.stderr)
        self.assertNotIn("src/editor/src/ambient_bad.c:11:", result.stderr)
        self.assertNotIn("src/editor/src/ambient_bad.c:12:", result.stderr)
        self.assertNotIn("src/editor/src/app.c", result.stderr)
        self.assertNotIn("src/core/src/allocator.c", result.stderr)


if __name__ == "__main__":
    unittest.main()
