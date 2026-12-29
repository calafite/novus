# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

"""exercise the ci image tag checker against synthetic repository trees."""

import hashlib
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

TOOL = pathlib.Path(__file__).resolve().parents[1] / "tools" / "check_ci_image.py"
RECIPE = b"FROM scratch\n"
DIGEST = hashlib.sha256(RECIPE).hexdigest()[:12]
STALE_DIGEST = "000000000000"
IMAGE = "ghcr.io/calafite/novus-ci"


class CiImageCheckTest(unittest.TestCase):
    """verify that only tags matching the current dockerfile pass the gate."""

    def setUp(self):
        """create a temporary tree holding one dockerfile."""
        self.temp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.temp.name)
        self.write_file(".github/ci/Dockerfile", RECIPE)

    def tearDown(self):
        """remove the temporary tree."""
        self.temp.cleanup()

    def write_file(self, rel_path, content):
        """write fixture bytes and make any parent directories."""
        target = self.root / rel_path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(content)

    def write_workflow(self, *tags):
        """write a workflow that references one image per tag."""
        lines = [f"    image: {IMAGE}:{tag}\n" for tag in tags]
        content = "jobs:\n" + "".join(lines)
        self.write_file(".github/workflows/ci.yml", content.encode("utf-8"))

    def run_check(self):
        """run the checker against the temporary tree."""
        return subprocess.run(
            [sys.executable, str(TOOL), "--root", str(self.root)],
            text=True,
            capture_output=True,
            check=False,
            env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
        )

    def test_match(self):
        """accept current tags for every published target."""
        self.write_workflow(f"gcc-{DIGEST}", f"clang-{DIGEST}", f"lint-{DIGEST}")
        result = self.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(DIGEST, result.stdout)

    def test_stale(self):
        """reject one outdated tag even when another tag is current."""
        self.write_workflow(f"gcc-{DIGEST}", f"lint-{STALE_DIGEST}")
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn(f"lint-{STALE_DIGEST}", result.stderr)
        self.assertIn(f"lint-{DIGEST}", result.stderr)
        self.assertNotIn(f"gcc-{DIGEST}", result.stderr)

    def test_missing(self):
        """reject a workflow that references no image at all."""
        self.write_workflow()
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("no novus-ci image tag", result.stderr)

    def test_unknown_target(self):
        """reject a current digest on a target that is never published."""
        self.write_workflow(f"rust-{DIGEST}")
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn(f"rust-{DIGEST}", result.stderr)

    def test_unreadable(self):
        """fail closed when the workflow cannot be read."""
        result = self.run_check()
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("cannot read", result.stderr)


if __name__ == "__main__":
    unittest.main()
