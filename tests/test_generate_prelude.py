# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

"""verify invalid Ruby prelude inputs fail before a header is written."""

import pathlib
import re
import subprocess
import sys
import tempfile
import unittest

GENERATOR = pathlib.Path(__file__).parents[1] / "tools" / "generate_prelude.py"
SOURCE_HEADER = (
    b"# author: Walter Linhares\n"
    b"# created: 2026-12-29\n"
    b"# modified: 2026-12-29\n\n"
)


class PreludeGeneratorTest(unittest.TestCase):
    """check the generator rejects Ruby sources without required headers."""

    def test_rejects_missing_source_header(self):
        """reject a malformed source and leave the output path absent."""
        with tempfile.TemporaryDirectory() as temp_dir:
            source = pathlib.Path(temp_dir) / "invalid.rb"
            output = pathlib.Path(temp_dir) / "generated.h"
            source.write_text("module Novus\nend\n", encoding="utf-8")
            result = subprocess.run(
                [sys.executable, str(GENERATOR), "--output", str(output), str(source)],
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("invalid Ruby source header", result.stderr)
            self.assertFalse(output.exists())

    def test_decodes_generated_literals(self):
        """decode generated C literals back to every source byte."""
        with tempfile.TemporaryDirectory() as temp_dir:
            source = pathlib.Path(temp_dir) / "prelude.rb"
            output = pathlib.Path(temp_dir) / "generated.h"
            payload = bytes(range(256))
            source.write_bytes(SOURCE_HEADER + payload)
            result = subprocess.run(
                [sys.executable, str(GENERATOR), "--output", str(output), str(source)],
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            generated = output.read_bytes()
            literals = re.findall(rb"0x([0-9a-f]{2})", generated)
            decoded = bytes(int(value, 16) for value in literals)
            self.assertGreater(len(decoded), 0)
            self.assertEqual(decoded[:-1], payload)
            self.assertEqual(decoded[-1], 0)


if __name__ == "__main__":
    unittest.main()
