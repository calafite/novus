# author: Walter Linhares
# created: 2026-12-12
# modified: 2026-12-12

"""Exercise changed-file header validation against isolated git histories."""

import os
import pathlib
import subprocess
import tempfile
import unittest

TOOL = pathlib.Path(__file__).parents[1] / "tools" / "check_source_headers.py"
EXCLUDES = "src/generated.c\ntests/generated.h\n"


class SourceHeaderCheckTest(unittest.TestCase):
    """Verify the git selector and header policy without changing the checkout."""

    def setUp(self):
        """Create a temporary repository with the validator configuration."""
        self.temp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.temp.name)
        self.run_git("init", "-q")
        self.run_git("config", "user.email", "fixture@example.invalid")
        self.run_git("config", "user.name", "Fixture")
        (self.root / ".clang-format-ignore").write_text(EXCLUDES, encoding="utf-8")
        (self.root / "tools").mkdir()
        (self.root / "tools" / "check_source_headers.py").write_bytes(TOOL.read_bytes())
        self.commit("initial")
        self.base = self.git("rev-parse", "HEAD")

    def tearDown(self):
        """Remove the temporary repository after each fixture."""
        self.temp.cleanup()

    def run_git(self, *args):
        """Run git in the fixture and return its standard output."""
        return subprocess.run(
            ["git", *args], cwd=self.root, check=True, text=True, capture_output=True
        ).stdout.strip()

    def git(self, *args):
        """Run a read-only git command in the fixture."""
        return self.run_git(*args)

    def commit(self, message):
        """Commit all fixture files and return the new commit identifier."""
        self.run_git("add", "--all")
        self.run_git("commit", "-qm", message)
        return self.git("rev-parse", "HEAD")

    def check(self, base, head):
        """Run the validator for a real two-commit range."""
        return subprocess.run(
            ["python3", "tools/check_source_headers.py", base, head],
            cwd=self.root,
            text=True,
            capture_output=True,
            check=False,
            env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
        )

    def add_file(self, path, content):
        """Create a fixture file and make its parent directories."""
        target = self.root / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content, encoding="utf-8")

    def test_accepts_valid_header_in_changed_source(self):
        """Accept a correctly shaped header with chronological calendar dates."""
        self.add_file(
            "src/unit.c",
            "/*\n * author: Someone Else\n * created: 2020-02-29\n"
            " * modified: 2026-12-12\n */\nint value;\n",
        )
        result = self.check(self.base, self.commit("valid source"))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_rejects_missing_header(self):
        """Reject a changed C header that has no metadata block."""
        self.add_file("src/unit.c", "int value;\n")
        result = self.check(self.base, self.commit("missing header"))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("missing or malformed", result.stderr)

    def test_rejects_invalid_and_old_dates(self):
        """Reject impossible dates and modification dates before creation."""
        for index, header in enumerate(
            (
                "/*\n * author: A\n * created: 2025-02-29\n * modified: 2026-01-01\n */\n",
                "/*\n * author: A\n * created: 2026-01-02\n * modified: 2026-01-01\n */\n",
            )
        ):
            with self.subTest(index=index):
                self.add_file(f"src/date{index}.h", header)
        result = self.check(self.base, self.commit("bad dates"))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("invalid date", result.stderr)
        self.assertIn("chronology", result.stderr)

    def test_ignores_generated_deleted_and_untouched_files(self):
        """Skip configured generated files, deletions and unchanged files."""
        self.add_file("src/untouched.c", "int untouched;\n")
        self.add_file("src/generated.c", "int generated;\n")
        self.add_file("tests/generated.h", "int generated_test;\n")
        self.add_file("src/remove.c", "int remove_me;\n")
        self.commit("baseline fixtures")
        before = self.git("rev-parse", "HEAD")
        (self.root / "src" / "remove.c").unlink()
        self.add_file(
            "src/changed.c",
            "/*\n * author: A\n * created: 2024-01-01\n * modified: 2024-01-01\n */\n",
        )
        result = self.check(before, self.commit("mixed files"))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_checks_renamed_destination_and_rejects_bad_range(self):
        """Validate a moved file at its new path and fail closed on bad revisions."""
        self.add_file(
            "src/old.c",
            "/*\n * author: A\n * created: 2024-01-01\n * modified: 2024-01-01\n */\nint x;\n",
        )
        base = self.commit("source file")
        (self.root / "tests").mkdir()
        self.run_git("mv", "src/old.c", "tests/new.c")
        (self.root / "tests" / "new.c").write_text(
            "/*\n * author: A\n * created: 2024-01-01\n * modified: 2023-12-31\n */\nint x;\n",
            encoding="utf-8",
        )
        head = self.commit("move source file")
        result = self.check(base, head)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("tests/new.c", result.stderr)
        bad = self.check("not-a-revision", head)
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("invalid git revision", bad.stderr)


if __name__ == "__main__":
    unittest.main()
