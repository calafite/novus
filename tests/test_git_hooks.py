# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-31

"""end-to-end tests for Novus pre-commit and commit-msg git hooks."""

import json
import os
import pathlib
import stat
import subprocess
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).parents[1]
HEADER = (
    "/*\n"
    " * author: Walter Linhares\n"
    " * created: 2026-12-29\n"
    " * modified: 2026-12-29\n"
    " */\n"
)
SCRIPT_HEADER = (
    "#!/usr/bin/env bash\n"
    "# author: Walter Linhares\n"
    "# created: 2026-12-29\n"
    "# modified: 2026-12-29\n"
)
COMPLIANT_C = (
    HEADER
    + "/**\n"
    + " * add two unsigned values.\n"
    + " *\n"
    + " * @param left first operand.\n"
    + " * @param right second operand.\n"
    + " * @return sum of operands.\n"
    + " */\n"
    + "int add_pair(int left, int right) {\n"
    + "    return left + right;\n"
    + "}\n"
)


class GitHooksTest(unittest.TestCase):
    """verify fail-closed behavior of pre-commit and commit-msg hooks."""

    def setUp(self):
        """create an isolated git repository configured with copied hooks."""
        self.temp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.temp.name)
        hooks_dir = self.root / "tools" / "git-hooks"
        hooks_dir.mkdir(parents=True)
        for name in ("pre-commit", "commit-msg"):
            dst = hooks_dir / name
            dst.write_bytes((REPO_ROOT / "tools" / "git-hooks" / name).read_bytes())
            dst.chmod(dst.stat().st_mode | stat.S_IXUSR)
        (self.root / "tools" / "check_conventions.py").write_bytes(
            (REPO_ROOT / "tools" / "check_conventions.py").read_bytes()
        )
        for config_name in (".clang-format", ".clang-format-ignore"):
            (self.root / config_name).write_bytes((REPO_ROOT / config_name).read_bytes())
        self.run_git("init")
        self.run_git("config", "user.name", "Test User")
        self.run_git("config", "user.email", "test@example.com")
        self.run_git("config", "core.hooksPath", "tools/git-hooks")

    def tearDown(self):
        """delete the isolated git repository."""
        self.temp.cleanup()

    def write_file(self, rel_path, content):
        """write UTF-8 content to a file inside the temporary repository."""
        target = self.root / rel_path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(content, encoding="utf-8")
        return target

    def run_git(self, *args, env_overrides=None):
        """execute git in the temporary repository with controlled environment."""
        env = {**os.environ, "PYTHONDONTWRITEBYTECODE": "1"}
        if env_overrides:
            for key, value in env_overrides.items():
                if value is None:
                    env.pop(key, None)
                else:
                    env[key] = value
        return subprocess.run(
            ["git", *args],
            cwd=self.root,
            text=True,
            capture_output=True,
            check=False,
            env=env,
        )

    def stage_and_commit(self, rel_path, content, message, env_overrides=None):
        """write, stage, and attempt to commit a single file."""
        self.write_file(rel_path, content)
        self.run_git("add", "--", rel_path)
        env = {"NOVUS_SKIP_TIDY": "1", "NOVUS_SKIP_ENCAP": "1"}
        if env_overrides:
            env.update(env_overrides)
        return self.run_git("commit", "-m", message, env_overrides=env)

    def test_compliant_c_script_markdown_and_message_succeed(self):
        """allow compliant C, script, Markdown, and commit message."""
        self.write_file("src/core/src/sample.c", COMPLIANT_C)
        self.write_file("tools/helper.sh", SCRIPT_HEADER + "echo ok\n")
        self.write_file("docs/note.md", "# Notes\n\nPlain technical note.\n")
        self.run_git("add", "--", "src/core/src/sample.c", "tools/helper.sh", "docs/note.md")
        result = self.run_git(
            "commit",
            "-m",
            "feat(core): add sample helper and note",
            env_overrides={"NOVUS_SKIP_TIDY": "1", "NOVUS_SKIP_ENCAP": "1"},
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_clean_staged_test_c_and_header_pass(self):
        """allow compliant staged test C and header files through pre-commit."""
        self.write_file("tests/unit/clean_test.c", COMPLIANT_C)
        self.write_file("tests/unit/clean_test.h", COMPLIANT_C)
        self.run_git("add", "--", "tests/unit/clean_test.c", "tests/unit/clean_test.h")
        result = self.run_git(
            "commit",
            "-m",
            "test: add clean test fixtures",
            env_overrides={"NOVUS_SKIP_TIDY": "1", "NOVUS_SKIP_ENCAP": "1"},
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_staged_test_c_violation_is_rejected(self):
        """reject a staged test C violation and report its path."""
        invalid_c = (
            HEADER
            + "/**\n * return the ambient heap.\n */\n"
            + "void* test_heap(void) {\n"
            + "    return allocator_heap();\n"
            + "}\n"
        )
        result = self.stage_and_commit(
            "tests/unit/invalid_test.c",
            invalid_c,
            "test: add invalid c fixture",
        )
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertRegex(
            result.stderr,
            r"(?m)^tests/unit/invalid_test\.c:\d+: no-ambient-heap:",
        )

    def test_staged_oversized_production_c_is_rejected(self):
        """reject a staged production C file above the physical line budget."""
        declarations = "".join(
            f"static constexpr int line_{index} = {index};\n" for index in range(1196)
        )
        content = HEADER + declarations
        result = self.stage_and_commit(
            "src/core/src/oversized.c",
            content,
            "feat(core): add oversized source",
        )
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertRegex(
            result.stderr,
            r"(?m)^src/core/src/oversized\.c:1201: file-lines:",
        )

    def test_staged_test_header_violation_is_rejected(self):
        """reject a staged test header violation and report its path."""
        invalid_h = (
            HEADER
            + "/**\n * return the ambient heap.\n */\n"
            + "void* test_heap(void) {\n"
            + "    return allocator_heap();\n"
            + "}\n"
        )
        result = self.stage_and_commit(
            "tests/unit/invalid_test.h",
            invalid_h,
            "test: add invalid header fixture",
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertRegex(
            result.stderr,
            r"(?m)^tests/unit/invalid_test\.h:\d+: no-ambient-heap:",
        )

    def test_staged_test_rename_violation_is_rejected(self):
        """check a renamed staged C file under its new path."""
        config = self.run_git("config", "diff.renames", "true")
        self.assertEqual(config.returncode, 0, config.stderr)
        self.write_file("tests/unit/before_test.c", COMPLIANT_C)
        self.run_git("add", "--", "tests/unit/before_test.c")
        initial = self.run_git(
            "commit",
            "-m",
            "test: add valid fixture",
            env_overrides={"NOVUS_SKIP_TIDY": "1", "NOVUS_SKIP_ENCAP": "1"},
        )
        self.assertEqual(initial.returncode, 0, initial.stderr)

        self.run_git("mv", "tests/unit/before_test.c", "tests/unit/after_test.c")
        renamed = COMPLIANT_C.replace("return left + right;", "return allocator_heap();")
        self.write_file("tests/unit/after_test.c", renamed)
        self.run_git("add", "--", "tests/unit/after_test.c")
        status = self.run_git("diff", "--cached", "--name-status")
        self.assertEqual(status.returncode, 0, status.stderr)
        self.assertRegex(
            status.stdout,
            r"^R\d+\ttests/unit/before_test\.c\ttests/unit/after_test\.c\n$",
        )

        result = self.run_git(
            "commit",
            "-m",
            "test: rename invalid fixture",
            env_overrides={"NOVUS_SKIP_TIDY": "1", "NOVUS_SKIP_ENCAP": "1"},
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertRegex(
            result.stderr,
            r"(?m)^tests/unit/after_test\.c:\d+: no-ambient-heap:",
        )

    def test_pre_commit_rejects_long_function_name(self):
        """reject function names exceeding word and character caps."""
        content = (
            HEADER
            + "/**\n * compute total value.\n */\n"
            + "int compute_really_long_function_name_value(int value) {\n"
            + "    return value;\n"
            + "}\n"
        )
        result = self.stage_and_commit("src/core/src/long_name.c", content, "chore: add sample")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("func-name", result.stderr)

    def test_pre_commit_rejects_stray_line_comment(self):
        """reject stray double-slash inline comments."""
        content = (
            HEADER
            + "/**\n * return constant value.\n */\n"
            + "int get_value(void) {\n"
            + "    // stray comment\n"
            + "    return 1;\n"
            + "}\n"
        )
        result = self.stage_and_commit("src/core/src/comment.c", content, "chore: add sample")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("inline-comment", result.stderr)

    def test_pre_commit_rejects_line_over_100_chars(self):
        """reject lines exceeding the 100-column limit even after formatting."""
        long_name = "a" * 105
        content = (
            HEADER
            + f"static constexpr int {long_name} = 1;\n"
            + "/**\n * return constant value.\n */\n"
            + "int get_value(void) {\n"
            + f"    return {long_name};\n"
            + "}\n"
        )
        result = self.stage_and_commit("src/core/src/long_line.c", content, "chore: add sample")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("line-length", result.stderr)

    def test_pre_commit_rejects_nesting_depth_over_four(self):
        """reject functions nested more than four brace levels deep."""
        content = (
            HEADER
            + "/**\n * check deep nesting.\n */\n"
            + "int deep_check(int first, int second) {\n"
            + "    if (first > 0) {\n"
            + "        if (second > 0) {\n"
            + "            if (first > second) {\n"
            + "                if (second > 1) {\n"
            + "                    if (first > 2) {\n"
            + "                        return 1;\n"
            + "                    }\n"
            + "                }\n"
            + "            }\n"
            + "        }\n"
            + "    }\n"
            + "    return 0;\n"
            + "}\n"
        )
        result = self.stage_and_commit("src/core/src/nested.c", content, "chore: add sample")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("nesting-depth", result.stderr)

    def test_pre_commit_rejects_ternary_operator(self):
        """reject ternary expressions in C source files."""
        content = (
            HEADER
            + "/**\n * pick larger value.\n */\n"
            + "int pick_max(int left, int right) {\n"
            + "    return left > right ? left : right;\n"
            + "}\n"
        )
        result = self.stage_and_commit("src/core/src/ternary.c", content, "chore: add sample")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no-ternary", result.stderr)

    def test_pre_commit_rejects_stacked_condition(self):
        """reject if conditions stacking three or more boolean clauses."""
        content = (
            HEADER
            + "/**\n * check three flags.\n */\n"
            + "int check_flags(int alpha, int beta, int gamma) {\n"
            + "    if (alpha && beta && gamma) {\n"
            + "        return 1;\n"
            + "    }\n"
            + "    return 0;\n"
            + "}\n"
        )
        result = self.stage_and_commit("src/core/src/stacked.c", content, "chore: add sample")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("complex-condition", result.stderr)

    def test_pre_commit_rejects_emdash_in_markdown(self):
        """reject U+2014 em-dashes in staged Markdown files."""
        result = self.stage_and_commit(
            "docs/bad.md",
            "# Heading\n\nText with \u2014 dash.\n",
            "docs: add note",
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("em-dash", result.stderr)

    def test_pre_commit_rejects_missing_script_header(self):
        """reject staged script files missing metadata headers."""
        result = self.stage_and_commit(
            "tools/missing_header.sh",
            "#!/usr/bin/env bash\necho hi\n",
            "chore: add helper",
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("header", result.stderr)

    def test_pre_commit_rejects_sloppy_ruby_style(self):
        """reject staged Ruby files violating style rules."""
        ruby_header = (
            "# author: Walter Linhares\n"
            "# created: 2026-12-29\n"
            "# modified: 2026-12-29\n"
        )
        result = self.stage_and_commit(
            "tools/sloppy.rb",
            ruby_header + 'puts "plain"\n',
            "chore: add ruby helper",
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ruby-quotes", result.stderr)

    def test_pre_commit_rejects_ruby_syntax_error(self):
        """reject staged Ruby files failing ruby -c syntax validation."""
        ruby_header = (
            "# author: Walter Linhares\n"
            "# created: 2026-12-29\n"
            "# modified: 2026-12-29\n"
        )
        result = self.stage_and_commit(
            "tools/broken.rb",
            ruby_header + "# breaks syntax.\ndef broken_method(\n  1\n",
            "chore: add broken ruby helper",
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("syntax error", result.stderr.lower())

    def test_pre_commit_fails_closed_when_clang_format_missing(self):
        """fail when clang-format binary is missing instead of silently skipping."""
        result = self.stage_and_commit(
            "src/core/src/sample.c",
            COMPLIANT_C,
            "chore: add sample",
            env_overrides={"CLANG_FORMAT": "nonexistent-clang-format-bin"},
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not found", result.stderr)

    def test_pre_commit_fails_closed_when_clang_tidy_missing(self):
        """fail when clang-tidy is missing on staged C source."""
        result = self.stage_and_commit(
            "src/core/src/sample.c",
            COMPLIANT_C,
            "chore: add sample",
            env_overrides={
                "NOVUS_SKIP_TIDY": None,
                "CLANG_TIDY": "nonexistent-clang-tidy-bin",
            },
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not found", result.stderr)

    def test_pre_commit_fails_closed_without_clang_compdb(self):
        """fail when no Clang compile_commands.json exists for staged C source."""
        gcc_dir = self.root / "build"
        gcc_dir.mkdir()
        (gcc_dir / "compile_commands.json").write_text(
            json.dumps(
                [
                    {
                        "directory": str(self.root / "build"),
                        "command": "gcc -c ../src/core/src/sample.c",
                        "file": "../src/core/src/sample.c",
                    }
                ]
            ),
            encoding="utf-8",
        )
        result = self.stage_and_commit(
            "src/core/src/sample.c",
            COMPLIANT_C,
            "chore: add sample",
            env_overrides={"NOVUS_SKIP_TIDY": None, "NOVUS_COMPDB_DIR": None},
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("CC=clang meson setup build-asan --buildtype=debug", result.stderr)

    def test_commit_msg_rejects_non_conventional_subject(self):
        """reject commit messages missing Conventional Commits prefix."""
        result = self.stage_and_commit("docs/ok.md", "# Ok\n", "update docs")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Conventional Commits", result.stderr)

    def test_commit_msg_rejects_trailing_period(self):
        """reject commit subjects ending with a period."""
        result = self.stage_and_commit("docs/ok.md", "# Ok\n", "docs: add note.")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("period", result.stderr)

    def test_commit_msg_rejects_emdash_in_subject_and_body(self):
        """reject U+2014 em-dashes in commit subjects and bodies."""
        bad_subject = self.stage_and_commit(
            "docs/ok.md",
            "# Ok\n",
            "docs: add note \u2014 brief",
        )
        self.assertNotEqual(bad_subject.returncode, 0)
        self.assertIn("em-dash", bad_subject.stderr)

        bad_body = self.run_git(
            "commit",
            "-m",
            "docs: add note",
            "-m",
            "body with \u2014 dash",
            env_overrides={"NOVUS_SKIP_TIDY": "1", "NOVUS_SKIP_ENCAP": "1"},
        )
        self.assertNotEqual(bad_body.returncode, 0)
        self.assertIn("em-dash", bad_body.stderr)

    def test_commit_msg_rejects_co_authored_by_trailer(self):
        """reject Co-Authored-By trailers regardless of letter casing."""
        result = self.stage_and_commit(
            "docs/ok.md",
            "# Ok\n",
            "docs: add note\n\nco-Authored-By: Bot <bot@example.com>",
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Co-Authored-By", result.stderr)


if __name__ == "__main__":
    unittest.main()
