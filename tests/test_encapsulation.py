# author: Walter Linhares
# created: 2026-12-28
# modified: 2026-12-29

"""exercise public header encapsulation probes against real and broken fixtures."""

import importlib.util
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
TOOL = REPO_ROOT / "tools" / "check_encapsulation.py"


def load_tool(path=TOOL):
    """load check_encapsulation as a module without writing bytecode."""
    previous = sys.dont_write_bytecode
    sys.dont_write_bytecode = True
    try:
        spec = importlib.util.spec_from_file_location("check_encapsulation", path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module
    finally:
        sys.dont_write_bytecode = previous


class EncapsulationCheckTest(unittest.TestCase):
    """verify opaque-type and private-header gates on the repo and synthetic trees."""

    def setUp(self):
        """create a minimal compliant repository skeleton in a temp directory."""
        self.tool = load_tool()
        self.temp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.temp.name)
        self.write_minimal_tree()

    def tearDown(self):
        """remove the temporary fixture tree."""
        self.temp.cleanup()

    def write_header(self, rel_path, content):
        """create a header file under the fixture src tree."""
        target = self.root / "src" / rel_path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content, encoding="utf-8")

    def write_minimal_tree(self):
        """populate all expected public headers with opaque forward declarations."""
        types_by_header = {}
        for header, type_name in self.tool.OPAQUE_TYPES:
            types_by_header.setdefault(header, []).append(type_name)
        for header in self.tool.POSITIVE_HEADERS:
            module, rel = header.split("/", 1)
            lines = ["#pragma once"]
            if header == "editor/app.h":
                lines.append("typedef struct { bool skip_rc; bool skip_languages; } AppConfig;")
            for type_name in types_by_header.get(header, []):
                lines.append(f"typedef struct {type_name} {type_name};")
            self.write_header(f"{module}/include/{module}/{rel}", "\n".join(lines) + "\n")
        self.write_header("editor/src/snippet.h", "#pragma once\ntypedef struct SnipRegistry SnipRegistry;\n")

    def run_check(self, root=None):
        """invoke check_encapsulation.py against the given root."""
        cmd = ["python3", str(TOOL)]
        if root is not None:
            cmd.extend(["--root", str(root)])
        return subprocess.run(
            cmd,
            cwd=REPO_ROOT,
            text=True,
            capture_output=True,
            check=False,
            env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
        )

    def test_real_repository_passes(self):
        """accept the real repository headers and reject all private internals."""
        result = self.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)
        expected = 3 + len(self.tool.OPAQUE_TYPES) + len(self.tool.PRIVATE_HEADERS)
        self.assertIn(f"{expected}/{expected} probes passed", result.stdout)

    def test_loader_does_not_write_bytecode(self):
        """avoid writing pyc files when loading the check tool in process."""
        with tempfile.TemporaryDirectory() as directory:
            target = pathlib.Path(directory) / "check_encapsulation.py"
            shutil.copyfile(TOOL, target)
            load_tool(target)
            self.assertFalse((pathlib.Path(directory) / "__pycache__").exists())

    def test_minimal_compliant_fixture_passes(self):
        """accept a synthetic tree where every declared type stays opaque."""
        result = self.run_check(self.root)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_detects_non_opaque_struct_in_public_header(self):
        """fail when a public header exposes the full definition of an opaque type."""
        self.write_header(
            "core/include/core/arena.h",
            "#pragma once\ntypedef struct Arena { int capacity; } Arena;\n",
        )
        result = self.run_check(self.root)
        self.assertEqual(result.returncode, 1)
        self.assertIn("Arena", result.stderr)
        self.assertIn("unexpectedly compiled", result.stderr)

    def test_detects_exposed_snippet_registry_representation(self):
        """fail when the private editor header exposes the registry representation."""
        self.write_header(
            "editor/src/snippet.h",
            "#pragma once\ntypedef struct SnipRegistry { int count; } SnipRegistry;\n",
        )
        result = self.run_check(self.root)
        self.assertEqual(result.returncode, 1)
        self.assertIn("SnipRegistry", result.stderr)
        self.assertIn("unexpectedly compiled", result.stderr)

    def test_detects_leaked_private_header_in_public_include(self):
        """fail when a private header is placed under a public include directory."""
        self.write_header("buffer/include/piece_tree_internal.h", "#pragma once\n")
        result = self.run_check(self.root)
        self.assertEqual(result.returncode, 1)
        self.assertIn("piece_tree_internal.h", result.stderr)
        self.assertIn("unexpectedly compiled", result.stderr)

    def test_detects_strict_warning_in_public_header(self):
        """fail the positive client probe when a public header violates strict flags."""
        self.write_header(
            "core/include/core/types.h",
            "#pragma once\nstatic inline int drop_qual(const int* ptr) { return *(int*)ptr; }\n",
        )
        result = self.run_check(self.root)
        self.assertEqual(result.returncode, 1)
        self.assertIn("positive client probe failed", result.stderr)


if __name__ == "__main__":
    unittest.main()
