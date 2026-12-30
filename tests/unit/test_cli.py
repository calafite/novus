# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-30
"""Check terminal-independent command-line behavior."""

import fcntl
import os
import pty
import re
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time


def run_cli(binary, *arguments):
    """run the editor without a terminal and capture both output streams."""
    return subprocess.run(
        [binary, *arguments], capture_output=True, check=False, text=True
    )


def run_literal_path(binary, filename, marker, separator=True):
    """open one filename through a pseudo-terminal, optionally after --."""
    binary_path = os.path.abspath(binary)
    with tempfile.TemporaryDirectory() as directory:
        with open(os.path.join(directory, filename), "w", encoding="utf-8") as file:
            file.write(marker)

        child, master = pty.fork()
        if child == 0:
            os.chdir(directory)
            arguments = [binary_path, "-u", "NONE"]
            if separator:
                arguments.append("--")
            arguments.append(filename)
            os.execve(
                binary_path,
                arguments,
                {**os.environ, "TERM": "xterm-256color"},
            )
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
        output = bytearray()
        deadline = time.monotonic() + 5
        marker_bytes = marker.encode("utf-8")
        while marker_bytes not in output and time.monotonic() < deadline:
            ready, _, _ = select.select([master], [], [], 0.1)
            if ready:
                try:
                    output.extend(os.read(master, 65536))
                except OSError:
                    break
        plain_output = re.sub(rb"\x1b\[[0-?]*[ -/]*[@-~]", b"", bytes(output))
        if marker_bytes not in plain_output:
            waited, _ = os.waitpid(child, os.WNOHANG)
            if waited == 0:
                os.kill(child, signal.SIGTERM)
                os.waitpid(child, 0)
            os.close(master)
            raise AssertionError("the literal post-separator file was not opened")
        os.write(master, b":q\r")
        deadline = time.monotonic() + 5
        while True:
            waited, status = os.waitpid(child, os.WNOHANG)
            if waited == child:
                break
            if time.monotonic() >= deadline:
                os.kill(child, signal.SIGTERM)
                os.waitpid(child, 0)
                os.close(master)
                raise AssertionError("editor did not quit after :q")
            ready, _, _ = select.select([master], [], [], 0.1)
            if ready:
                try:
                    output.extend(os.read(master, 65536))
                except OSError:
                    pass
        assert os.waitstatus_to_exitcode(status) == 0
        os.close(master)
        return plain_output.decode("utf-8", errors="replace")


def main():
    """verify help, version, option errors, and literal post-separator paths."""
    binary = sys.argv[1]
    help_result = run_cli(binary, "--help")
    assert help_result.returncode == 0
    assert "usage: novus" in help_result.stdout
    assert not help_result.stderr

    short_help = run_cli(binary, "-h")
    assert short_help.returncode == 0
    assert "usage: novus" in short_help.stdout

    version = run_cli(binary, "--version")
    assert version.returncode == 0
    assert version.stdout.startswith("novus ")
    assert not version.stderr

    version_with_rc = run_cli(binary, "-u", "NONE", "--version")
    assert version_with_rc.returncode == 0
    assert version_with_rc.stdout == version.stdout
    assert not version_with_rc.stderr

    help_with_languages = run_cli(binary, "-L", "NONE", "--help")
    assert help_with_languages.returncode == 0
    assert "usage: novus" in help_with_languages.stdout
    assert not help_with_languages.stderr

    unknown = run_cli(binary, "--unknown")
    assert unknown.returncode == 2
    assert unknown.stderr == "novus: unknown option\n"

    literal = run_cli(binary, "--", "--unknown")
    assert literal.returncode == 1
    assert "must be a terminal" in literal.stderr

    literal_file = run_literal_path(binary, "--version", "long-option-file-content")
    assert "long-option-file-content" in literal_file

    dash_file = run_literal_path(binary, "-", "dash-file-content", separator=False)
    assert "dash-file-content" in dash_file

    dash = run_cli(binary, "-")
    assert dash.returncode == 1
    assert "must be a terminal" in dash.stderr


if __name__ == "__main__":
    main()
