# author: Walter Linhares
# created: 2026-12-31
# modified: 2026-12-31

"""exercise the pull request format gate through its event json interface."""

import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
CHECKER = ROOT / "tools" / "check_pr_format.py"
TEMPLATE = ROOT / ".github" / "pull_request_template.md"
REVIEW_TASKS = (
    "I reviewed the change and kept it within the stated scope.",
    "I included test evidence or explained why tests were not run.",
    "I updated relevant docs and the changelog, or explained why neither applies.",
)


def make_body():
    """return a complete body using the review tasks in the trusted template."""
    sections = {
        "Change": "Adds a focused CI check so pull requests follow Novus conventions.",
        "Verification": "`python3 -m unittest tests/test_pr_format.py` passed.",
        "Compatibility": "No user facing compatibility impact.",
    }
    lines = []
    for heading, content in sections.items():
        lines.extend((f"## {heading}", content, ""))
    lines.append("## Review checklist")
    lines.extend(f"- [x] {task}" for task in REVIEW_TASKS)
    return "\n".join(lines)


def make_event(**changes):
    """return a valid pull request event with requested field overrides."""
    pull_request = {
        "title": "ci(pr): validate pull request format",
        "body": make_body(),
        "draft": False,
        "user": {"login": "contributor", "type": "User"},
    }
    pull_request.update(changes)
    return {"pull_request": pull_request}


class PrFormatTest(unittest.TestCase):
    """check acceptance, rejection, exemptions, and template parity."""

    def run_check(self, event, template=None):
        """run the real validator with one temporary event file."""
        with tempfile.TemporaryDirectory() as temp_dir:
            event_path = pathlib.Path(temp_dir) / "event.json"
            event_path.write_text(json.dumps(event), encoding="utf-8")
            command = [sys.executable, str(CHECKER)]
            if template is not None:
                command.extend(("--template", str(template)))
            return subprocess.run(
                command,
                cwd=ROOT,
                env={**os.environ, "GITHUB_EVENT_PATH": str(event_path)},
                capture_output=True,
                text=True,
                check=False,
            )

    def test_accepts_complete_contract(self):
        """accept a complete pull request and report the format check."""
        result = self.run_check(make_event())
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("PR format: valid", result.stdout)

    def test_rejects_blank_template_contract(self):
        """reject a trusted template without review checklist tasks."""
        with tempfile.TemporaryDirectory() as temp_dir:
            template = pathlib.Path(temp_dir) / "template.md"
            template.write_text("## Review checklist\n\n", encoding="utf-8")
            result = self.run_check(make_event(), template)
        self.assertEqual(result.returncode, 2)
        self.assertIn("template checklist contract is empty", result.stderr)

    def test_rejects_invalid_title(self):
        """reject titles outside the documented commit hook format."""
        for title in ("Feature: add thing", "feat(ui): bad.", "feat(ui): bad \u2014 title"):
            with self.subTest(title=title):
                result = self.run_check(make_event(title=title))
                self.assertEqual(result.returncode, 1)

    def test_rejects_missing_and_duplicate_headings(self):
        """reject absent or repeated required sections."""
        body = make_body().replace("## Compatibility\nNo user facing compatibility impact.\n\n", "")
        duplicate = make_body() + "\n\n## Change\nSecond section.\n"
        empty = make_body().replace(
            "No user facing compatibility impact.", "<!-- state compatibility here -->"
        )
        placeholder = make_body().replace(
            "No user facing compatibility impact.", "<describe compatibility>"
        )
        for candidate in (body, duplicate, empty, placeholder):
            with self.subTest(body=candidate):
                result = self.run_check(make_event(body=candidate))
                self.assertEqual(result.returncode, 1)

    def test_rejects_incomplete_or_duplicate_checklist(self):
        """reject unchecked and repeated required acknowledgments."""
        body = make_body().replace("- [x] " + REVIEW_TASKS[0], "- [ ] " + REVIEW_TASKS[0])
        duplicate = make_body() + "\n- [x] " + REVIEW_TASKS[0]
        for candidate in (body, duplicate):
            with self.subTest(body=candidate):
                result = self.run_check(make_event(body=candidate))
                self.assertEqual(result.returncode, 1)

    def test_ignores_comment_and_fence_lookalikes(self):
        """ignore headings and checklist tasks inside comments and fences."""
        body = make_body().replace("## Compatibility\n", "<!--\n## Compatibility\n-->\n")
        result = self.run_check(make_event(body=body))
        self.assertEqual(result.returncode, 1)
        body = make_body().replace("## Compatibility\n", "```md\n## Compatibility\n```\n")
        result = self.run_check(make_event(body=body))
        self.assertEqual(result.returncode, 1)
        task = "- [x] " + REVIEW_TASKS[0]
        body = make_body().replace(task, "<!--\n" + task + "\n-->")
        result = self.run_check(make_event(body=body))
        self.assertEqual(result.returncode, 1)
        body = make_body().replace(task, "```md\n" + task + "\n```")
        result = self.run_check(make_event(body=body))
        self.assertEqual(result.returncode, 1)

    def test_allows_draft_and_real_dependabot(self):
        """exempt drafts and only the real dependabot bot identity."""
        self.assertEqual(self.run_check(make_event(draft=True)).returncode, 0)
        bot = {"login": "dependabot[bot]", "type": "Bot"}
        self.assertEqual(self.run_check(make_event(body="", user=bot)).returncode, 0)
        ordinary = {"login": "dependabot[bot]", "type": "User"}
        self.assertEqual(self.run_check(make_event(body="", user=ordinary)).returncode, 1)
        other_bot = {"login": "release-bot", "type": "Bot"}
        self.assertEqual(self.run_check(make_event(body="", user=other_bot)).returncode, 1)

    def test_rejects_malformed_payload_safely(self):
        """report malformed events without copying attacker text into output."""
        result = self.run_check({"pull_request": {"title": "attacker title"}})
        self.assertEqual(result.returncode, 2)
        self.assertNotIn("attacker title", result.stdout + result.stderr)

    def test_template_matches_required_tasks(self):
        """keep every exact validator acknowledgment in the GitHub template."""
        template = TEMPLATE.read_text(encoding="utf-8")
        for task in REVIEW_TASKS:
            self.assertIn(f"- [ ] {task}", template)

    def test_accepts_crlf_and_uppercase_checked_boxes(self):
        """accept Windows line endings and either checkbox case."""
        body = make_body().replace("[x]", "[X]").replace("\n", "\r\n")
        result = self.run_check(make_event(body=body))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_rejects_empty_verification_fence(self):
        """an empty code block does not supply verification evidence."""
        body = make_body().replace(
            "`python3 -m unittest tests/test_pr_format.py` passed.", "```sh\n\n```"
        )
        self.assertEqual(self.run_check(make_event(body=body)).returncode, 1)

    def test_ignores_shorter_nested_fence(self):
        """shorter fence delimiters do not expose checklist examples."""
        task = "- [x] " + REVIEW_TASKS[0]
        body = make_body().replace(task, "") + "\n````md\n```\n" + task + "\n````"
        self.assertEqual(self.run_check(make_event(body=body)).returncode, 1)

    def test_accepts_literal_comment_in_fence(self):
        """comment markers in code examples do not hide subsequent sections."""
        body = make_body().replace(
            "`python3 -m unittest tests/test_pr_format.py` passed.",
            "```sh\nprintf '%s' '<!--'\n```",
        )
        result = self.run_check(make_event(body=body))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_allows_fenced_verification_commands(self):
        """accept a verification section whose evidence uses a code fence."""
        body = make_body().replace(
            "`python3 -m unittest tests/test_pr_format.py` passed.",
            "```sh\npython3 -m unittest tests/test_pr_format.py\n```",
        )
        result = self.run_check(make_event(body=body))
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
