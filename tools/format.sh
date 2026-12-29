#!/usr/bin/env bash
# author: Walter Linhares
# created: 2026-12-10
# modified: 2026-12-29
# formats novus c sources with clang-format.
#
# usage:
#   tools/format.sh              format all tracked c sources (except generated)
#   tools/format.sh --check      report files that are not formatted, exit non-zero
#   tools/format.sh <file>...     format the given files
#
# generated files listed in .clang-format-ignore are skipped automatically.

set -euo pipefail

clang_format="${CLANG_FORMAT:-clang-format}"
if ! command -v "$clang_format" >/dev/null 2>&1; then
    echo "format: $clang_format not found" >&2
    exit 127
fi

repo_root="$(git rev-parse --show-toplevel)"
cd "$repo_root"

check=0
declare -a files=()
for arg in "$@"; do
    case "$arg" in
    --check) check=1 ;;
    *) files+=("$arg") ;;
    esac
done

if [ "${#files[@]}" -eq 0 ]; then
    mapfile -t files < <(git ls-files 'src/*.c' 'src/*.h' 'tests/*.c' 'tests/*.h')
fi

if [ "$check" -eq 1 ]; then
    if "$clang_format" --dry-run -Werror "${files[@]}"; then
        echo "format: all checked files are clean"
    else
        echo "format: run tools/format.sh to fix the files above" >&2
        exit 1
    fi
else
    "$clang_format" -i "${files[@]}"
    echo "format: formatted ${#files[@]} file(s)"
fi
