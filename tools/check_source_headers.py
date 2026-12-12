# author: Walter Linhares
# created: 2026-12-12
# modified: 2026-12-12

"""Validate file headers for hand-authored C sources changed in a git range."""

import datetime
import pathlib
import re
import subprocess
import sys

HEADER = re.compile(
    rb"\A/\*\n"
    rb" \* author: ([^\r\n]+)\n"
    rb" \* created: (\d{4}-\d{2}-\d{2})\n"
    rb" \* modified: (\d{4}-\d{2}-\d{2})\n"
    rb" \*/(?:\n|\Z)"
)
SOURCE_ROOTS = ("src/", "tests/")
SOURCE_SUFFIXES = (".c", ".h")


class CheckError(Exception):
    """Represent an expected failure with git input or repository configuration."""


def run_git(arguments, *, check=True):
    """Run git without a shell and report failures instead of accepting empty output."""
    result = subprocess.run(["git", *arguments], check=False, capture_output=True)
    if check and result.returncode:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        raise CheckError(detail or "git command failed")
    return result


def resolve_commit(revision):
    """Resolve one full commit identifier, rejecting unknown and non-commit revisions."""
    result = run_git(
        ["rev-parse", "--verify", "--end-of-options", f"{revision}^{{commit}}"],
        check=False,
    )
    if result.returncode:
        raise CheckError(f"invalid git revision: {revision}")
    return result.stdout.strip().decode("ascii")


def generated_paths(root):
    """Read exact generated-file exclusions shared with the formatter configuration."""
    config = root / ".clang-format-ignore"
    try:
        lines = config.read_text(encoding="utf-8").splitlines()
    except OSError as error:
        raise CheckError(f"cannot read .clang-format-ignore: {error}") from error
    return {
        line.strip()
        for line in lines
        if line.strip() and not line.lstrip().startswith("#")
    }


def source_path(path):
    """Select C and header files rooted directly under src or tests trees."""
    return path.startswith(SOURCE_ROOTS) and path.endswith(SOURCE_SUFFIXES)


def changed_sources(base, head, excluded):
    """Return extant changed C and header paths, excluding deletions and generated files."""
    pathspecs = ["src/*.c", "src/*.h", "tests/*.c", "tests/*.h"]
    result = run_git(
        [
            "diff",
            "--name-only",
            "-z",
            "--diff-filter=ACMR",
            base,
            head,
            "--",
            *pathspecs,
        ],
        check=False,
    )
    if result.returncode:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        raise CheckError(f"git diff failed: {detail or 'unknown error'}")
    candidates = [
        pathlib.PurePosixPath(
            value.decode("utf-8", errors="surrogateescape")
        ).as_posix()
        for value in result.stdout.split(b"\0")
        if value
    ]
    selected = []
    for path in candidates:
        if path.startswith("/") or ".." in pathlib.PurePosixPath(path).parts:
            raise CheckError(f"unsafe path from git diff: {path!r}")
        if not source_path(path) or path in excluded:
            continue
        try:
            exists = (
                run_git(["cat-file", "-e", f"{head}:{path}"], check=False).returncode
                == 0
            )
        except OSError as error:
            raise CheckError(
                f"cannot inspect changed path {path!r}: {error}"
            ) from error
        if exists:
            selected.append(path)
    return sorted(set(selected))


def valid_date(value):
    """Accept only real ISO calendar dates, not normalized or partial dates."""
    try:
        parsed = datetime.date.fromisoformat(value.decode("ascii"))
    except (ValueError, UnicodeDecodeError):
        return None
    if parsed.isoformat().encode("ascii") != value:
        return None
    return parsed


def validate_file(root, path):
    """Require the exact metadata block and valid chronological dates at byte zero."""
    try:
        contents = (root / path).read_bytes()
    except OSError as error:
        return f"{path}: cannot read file: {error}"
    match = HEADER.match(contents)
    if match is None or not match.group(1).strip():
        return f"{path}: missing or malformed source header"
    created = valid_date(match.group(2))
    modified = valid_date(match.group(3))
    if created is None or modified is None:
        return f"{path}: invalid date in source header"
    if modified < created:
        return f"{path}: source header chronology has modified before created"
    return None


def main(arguments):
    """Validate exactly the changed source paths in the supplied two-commit range."""
    if len(arguments) != 2:
        print("usage: check_source_headers.py BASE_COMMIT HEAD_COMMIT", file=sys.stderr)
        return 2
    try:
        root = pathlib.Path(
            run_git(["rev-parse", "--show-toplevel"]).stdout.decode().strip()
        )
        base = resolve_commit(arguments[0])
        head = resolve_commit(arguments[1])
        excluded = generated_paths(root)
        paths = changed_sources(base, head, excluded)
        failures = [failure for path in paths if (failure := validate_file(root, path))]
    except CheckError as error:
        print(f"source headers: {error}", file=sys.stderr)
        return 2
    if failures:
        for failure in failures:
            print(failure, file=sys.stderr)
        return 1
    print(f"source headers: checked {len(paths)} changed file(s)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
