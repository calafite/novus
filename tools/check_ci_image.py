# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

"""check that the ci workflow uses images built from the current dockerfile."""

import argparse
import hashlib
import pathlib
import re
import sys

DOCKERFILE = ".github/ci/Dockerfile"
WORKFLOW = ".github/workflows/ci.yml"
TARGETS = ("gcc", "clang", "lint")
DIGEST_LENGTH = 12
IMAGE_TAG = re.compile(r"ghcr\.io/calafite/novus-ci:([^\s\"']+)")


def recipe_digest(root):
    """return the short sha256 that names images built from the dockerfile."""
    content = (root / DOCKERFILE).read_bytes()
    return hashlib.sha256(content).hexdigest()[:DIGEST_LENGTH]


def workflow_tags(root):
    """return every image tag referenced by the workflow, in file order."""
    text = (root / WORKFLOW).read_text(encoding="utf-8")
    return IMAGE_TAG.findall(text)


def tag_failure(tag, digest):
    """explain why a tag is not current, or return None when it is."""
    target, _, suffix = tag.rpartition("-")
    if target not in TARGETS:
        return f"tag {tag} names no published target; expected one of {', '.join(TARGETS)}"
    if suffix != digest:
        return f"stale tag {tag}; expected {target}-{digest}"
    return None


def parse_args(argv):
    """parse the optional repository root."""
    default_root = pathlib.Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(
        description="check ci image tags against the toolchain dockerfile",
    )
    parser.add_argument(
        "--root",
        type=pathlib.Path,
        default=default_root,
        help="repository root containing the .github directory",
    )
    return parser.parse_args(argv)


def main(argv=None):
    """exit 0 when all tags are current, 1 when not, 2 when input is unreadable."""
    args = parse_args(argv)
    try:
        digest = recipe_digest(args.root)
        tags = workflow_tags(args.root)
    except (OSError, UnicodeDecodeError) as error:
        print(f"ci image: cannot read input: {error}", file=sys.stderr)
        return 2

    if not tags:
        print(f"ci image: no novus-ci image tag found in {WORKFLOW}", file=sys.stderr)
        return 1

    failures = [failure for tag in tags if (failure := tag_failure(tag, digest))]
    if failures:
        for failure in failures:
            print(f"ci image: {failure}", file=sys.stderr)
        return 1

    print(f"ci image: {len(tags)} tag(s) match dockerfile digest {digest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
