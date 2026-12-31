# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-31

"""run python gate unittest methods concurrently in isolated subprocesses."""

import concurrent.futures
import os
import pathlib
import subprocess
import sys
import unittest

DEFAULT_MODULES = (
    "tests/test_source_headers.py",
    "tests/test_encapsulation.py",
    "tests/test_git_hooks.py",
    "tests/test_ci_image.py",
    "tests/test_pr_format.py",
)

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]


def collect_test_ids(suite):
    """recursively collect dotted unittest method identifiers from a suite."""
    test_ids = []
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            test_ids.extend(collect_test_ids(item))
        else:
            test_ids.append(item.id())
    return test_ids


def module_name_from_path(repo_root, raw_path):
    """convert a test file path into its dotted unittest module identifier."""
    candidate = pathlib.Path(raw_path)
    resolved = candidate.resolve() if candidate.is_absolute() else (repo_root / candidate).resolve()
    rel = resolved.relative_to(repo_root).with_suffix("")
    return ".".join(rel.parts)


def discover_tests(repo_root, paths):
    """discover sorted unittest method ids across the provided test module paths."""
    loader = unittest.TestLoader()
    test_ids = []
    for raw_path in paths:
        module_name = module_name_from_path(repo_root, raw_path)
        suite = loader.loadTestsFromName(module_name)
        test_ids.extend(collect_test_ids(suite))
    return sorted(test_ids)


def run_single_test(repo_root, test_id):
    """execute one unittest method in an isolated python subprocess."""
    env = {**os.environ, "PYTHONDONTWRITEBYTECODE": "1"}
    result = subprocess.run(
        [sys.executable, "-m", "unittest", test_id],
        cwd=repo_root,
        text=True,
        capture_output=True,
        check=False,
        env=env,
    )
    return test_id, result.returncode, result.stdout, result.stderr


def main(argv=None):
    """run all discovered gate tests in parallel and report a deterministic summary."""
    paths = list(argv) if argv else list(DEFAULT_MODULES)
    if str(REPO_ROOT) not in sys.path:
        sys.path.insert(0, str(REPO_ROOT))
    try:
        test_ids = discover_tests(REPO_ROOT, paths)
    except (OSError, ValueError, ImportError) as exc:
        print(f"gate-tests: discovery failed: {exc}", file=sys.stderr)
        return 2
    if not test_ids:
        print("gate-tests: no tests discovered", file=sys.stderr)
        return 2

    workers = max(1, os.cpu_count() or 4)
    results = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as executor:
        futures = [executor.submit(run_single_test, REPO_ROOT, test_id) for test_id in test_ids]
        for future in concurrent.futures.as_completed(futures):
            test_id, returncode, stdout, stderr = future.result()
            results[test_id] = (returncode, stdout, stderr)

    failures = []
    for test_id in test_ids:
        returncode, stdout, stderr = results[test_id]
        if returncode == 0:
            print(f"PASS {test_id}")
        else:
            print(f"FAIL {test_id} (exit {returncode})")
            failures.append((test_id, stdout, stderr))

    if failures:
        for test_id, stdout, stderr in failures:
            print(f"\n=== {test_id} ===", file=sys.stderr)
            if stdout.strip():
                print(stdout.rstrip(), file=sys.stderr)
            if stderr.strip():
                print(stderr.rstrip(), file=sys.stderr)
        print(f"gate-tests: {len(failures)}/{len(test_ids)} failed", file=sys.stderr)
        return 1

    print(f"Ran {len(test_ids)} tests OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
