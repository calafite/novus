# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

"""generate the C header containing the embedded Ruby prelude bytes."""

import argparse
import pathlib
import re

SOURCE_HEADER = re.compile(
    rb"\A# author: [^\r\n]*\r?\n"
    rb"# created: \d{4}-\d{2}-\d{2}\r?\n"
    rb"# modified: \d{4}-\d{2}-\d{2}\r?\n\r?\n"
)
CHUNK_BYTES = 64


def read_sources(paths: list[pathlib.Path]) -> bytes:
    """read ordered Ruby sources after validating and removing their headers."""
    result = bytearray()
    for path in paths:
        content = path.read_bytes()
        match = SOURCE_HEADER.match(content)
        if match is None:
            raise ValueError(f"invalid Ruby source header: {path}")
        result.extend(content[match.end() :])
    return bytes(result)


def make_header(content: bytes) -> bytes:
    """encode prelude bytes as a NUL-terminated C byte array."""
    lines = [
        "/* generated from Ruby source; do not edit */",
        "#pragma once",
        "",
        "static const unsigned char NOVUS_PRELUDE[] = {",
    ]
    for start in range(0, len(content), CHUNK_BYTES):
        chunk = content[start : start + CHUNK_BYTES]
        encoded = ", ".join(f"0x{byte:02x}" for byte in chunk)
        lines.append(f"    {encoded},")
    lines.append("    0x00,")
    lines.append("};")
    return ("\n".join(lines) + "\n").encode()


def main() -> int:
    """write the generated header requested by the command line."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=pathlib.Path)
    parser.add_argument("sources", nargs="+", type=pathlib.Path)
    arguments = parser.parse_args()
    content = read_sources(arguments.sources)
    arguments.output.write_bytes(make_header(content))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
