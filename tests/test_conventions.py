# author: Walter Linhares
# created: 2026-12-27
# modified: 2026-12-27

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
            + "static inline uint64_t advance_offset(uint64_t base, uint64_t delta) {\n"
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
            + "    uint64_t index,\n"
            + "    uint64_t offset\n"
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
            + "void* make_block(uint64_t size) {\n"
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
            + "void* core_alloc(uint64_t size) {\n"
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
            + "int sample(char* buf, int ws, int i, uint64_t idx, uint64_t pos) {\n"
            + "    return 0;\n"
            + "}\n"
            + "/**\n * checks descriptive names.\n */\n"
            + "int clean(char* buffer, int workspace, uint64_t index, uint64_t offset) {\n"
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

    def test_cli_error_returns_exit_code_two(self):
        """Return exit code 2 when invoked without a mode or with missing file."""
        empty = self.run_check()
        self.assertEqual(empty.returncode, 2)
        missing = self.run_check("--paths", "src/core/nope.c")
        self.assertEqual(missing.returncode, 2)


if __name__ == "__main__":
    unittest.main()
