# author: Walter Linhares
# created: 2026-12-28
# modified: 2026-12-29

"""verify public header encapsulation with strict compiler probes."""

import argparse
import concurrent.futures
import os
import pathlib
import shlex
import subprocess
import sys

STRICT_FLAGS = (
    "-std=c23",
    "-Wall",
    "-Wextra",
    "-Wpedantic",
    "-Wconversion",
    "-Wshadow",
    "-Wcast-qual",
    "-Wstrict-prototypes",
    "-Wmissing-prototypes",
    "-Wswitch-enum",
    "-Werror",
    "-fsyntax-only",
    "-D_POSIX_C_SOURCE=200809L",
)

POSITIVE_HEADERS = (
    "core/types.h",
    "core/allocator.h",
    "core/arena.h",
    "core/byte_buffer.h",
    "core/dl.h",
    "core/fs.h",
    "core/mem.h",
    "core/pages.h",
    "core/proc.h",
    "core/scheduler.h",
    "core/slab.h",
    "git/gitdiff.h",
    "text/utf8.h",
    "text/grapheme.h",
    "text/width.h",
    "buffer/buffer.h",
    "buffer/change.h",
    "buffer/undo.h",
    "buffer/text_source.h",
    "buffer/observer.h",
    "regex/regex.h",
    "selection/selection.h",
    "syntax/lex.h",
    "syntax/syntax.h",
    "syntax/highlight_provider.h",
    "grammar/grammar.h",
    "grammar/parse.h",
    "term/tty.h",
    "term/input.h",
    "term/grid.h",
    "term/layout.h",
    "ui/theme.h",
    "ui/hit_map.h",
    "ui/file_tree.h",
    "ui/gitignore.h",
    "ui/statusline.h",
    "ui/tabline.h",
    "ui/tree_view.h",
    "lsp/host_port.h",
    "lsp/lsp.h",
    "lsp/host.h",
    "lsp/ui.h",
    "lsp/overlay.h",
    "lsp/diag.h",
    "lsp/mirror.h",
    "lsp/feature.h",
    "config/config_port.h",
    "config/toml_doc.h",
    "config/langconf.h",
    "config/format.h",
    "script/script.h",
    "script/script_port.h",
    "editor/app.h",
)

OPAQUE_TYPES = (
    ("core/arena.h", "Arena"),
    ("core/byte_buffer.h", "ByteBuffer"),
    ("core/mem.h", "MappedBuffer"),
    ("core/pages.h", "PageList"),
    ("core/slab.h", "SlabPool"),
    ("core/proc.h", "ChildProcess"),
    ("core/dl.h", "DynamicLib"),
    ("core/scheduler.h", "TaskScheduler"),
    ("git/gitdiff.h", "GitHunkList"),
    ("buffer/buffer.h", "Buffer"),
    ("buffer/change.h", "ChangeSet"),
    ("buffer/undo.h", "UndoTree"),
    ("buffer/undo.h", "UndoNode"),
    ("regex/regex.h", "Regex"),
    ("regex/regex.h", "RegexSearch"),
    ("regex/regex.h", "RegexIter"),
    ("selection/selection.h", "SelectionSet"),
    ("syntax/syntax.h", "SyntaxCache"),
    ("syntax/lex.h", "StateTable"),
    ("grammar/grammar.h", "GrammarRegistry"),
    ("grammar/parse.h", "GrammarParse"),
    ("term/tty.h", "TtySession"),
    ("term/input.h", "InputParser"),
    ("term/grid.h", "CellGrid"),
    ("term/grid.h", "ScreenComposer"),
    ("term/layout.h", "LayoutCache"),
    ("ui/theme.h", "Theme"),
    ("ui/hit_map.h", "HitMap"),
    ("ui/file_tree.h", "FileTree"),
    ("ui/gitignore.h", "IgnoreSet"),
    ("lsp/lsp.h", "Lsp"),
    ("lsp/lsp.h", "LspDoc"),
    ("lsp/lsp.h", "LspServer"),
    ("lsp/lsp.h", "LspConfig"),
    ("lsp/ui.h", "LspUi"),
    ("lsp/overlay.h", "LspHints"),
    ("lsp/overlay.h", "LspSymbols"),
    ("lsp/overlay.h", "LspSemanticTokens"),
    ("lsp/diag.h", "LspDiagSet"),
    ("lsp/mirror.h", "LspMirror"),
    ("config/toml_doc.h", "TomlDoc"),
    ("config/langconf.h", "LangConf"),
    ("config/format.h", "FormatState"),
    ("script/script.h", "ScriptVm"),
)

PRIVATE_HEADERS = (
    "piece_tree_internal.h",
    "store_internal.h",
    "workspace_internal.h",
    "workspace.h",
    "editor.h",
    "session.h",
    "picker.h",
    "tree.h",
    "render.h",
    "ex.h",
    "complete.h",
    "keymap.h",
    "ucd_tables.h",
    "regex_internal.h",
    "syntax_internal.h",
    "grammar_internal.h",
    "server.h",
    "host_internal.h",
    "lsp_internal.h",
    "lsp_test_internal.h",
    "ui_internal.h",
    "overlay_internal.h",
    "diag_internal.h",
    "mirror_internal.h",
    "toml_internal.h",
)

INCOMPLETE_MARKERS = ("incomplete type", "incomplete definition")
MISSING_HEADER_MARKERS = ("no such file or directory", "file not found")


def public_include_flags(root):
    """collect -I flags for every src/<module>/include directory."""
    src_dir = root / "src"
    if not src_dir.is_dir():
        return []
    flags = []
    for entry in sorted(src_dir.iterdir()):
        include_dir = entry / "include"
        if entry.is_dir() and include_dir.is_dir():
            flags.append(f"-I{include_dir}")
    return flags


def run_compiler(compiler, include_flags, source):
    """run the C compiler in syntax-only mode on source from stdin."""
    cmd = [*compiler, *STRICT_FLAGS, *include_flags, "-x", "c", "-"]
    return subprocess.run(
        cmd,
        input=source,
        text=True,
        capture_output=True,
        check=False,
    )


def positive_probe_source(headers):
    """build a synthetic client source that includes every public header."""
    lines = [f'#include "{header}"' for header in headers]
    lines.extend([
        "",
        "int novus_encapsulation_probe(void);",
        "",
        "int novus_encapsulation_probe(void) {",
        "    return 0;",
        "}",
        "",
    ])
    return "\n".join(lines)


def app_config_probe_source():
    """build a positive probe verifying AppConfig is exposed by editor/app.h."""
    return (
        '#include "editor/app.h"\n'
        "\n"
        "int novus_app_config_probe(void);\n"
        "\n"
        "int novus_app_config_probe(void) {\n"
        "    AppConfig config = {};\n"
        "    if (config.skip_rc || config.skip_languages) {\n"
        "        return 1;\n"
        "    }\n"
        "    return 0;\n"
        "}\n"
    )


def opaque_probe_source(header, type_name):
    """build a negative probe applying sizeof to an opaque type."""
    return (
        f'#include "{header}"\n'
        "\n"
        "unsigned long novus_sizeof_probe(void);\n"
        "\n"
        "unsigned long novus_sizeof_probe(void) {\n"
        f"    return sizeof({type_name});\n"
        "}\n"
    )


def private_header_probe_source(header):
    """build a negative probe including a private module header."""
    return (
        f'#include "{header}"\n'
        "\n"
        "int novus_private_probe(void);\n"
        "\n"
        "int novus_private_probe(void) {\n"
        "    return 0;\n"
        "}\n"
    )


def matches_any(text, markers):
    """check whether lowercased text contains any diagnostic marker."""
    lowered = text.lower()
    return any(marker in lowered for marker in markers)


def build_probes():
    """construct ordered list of encapsulation probe descriptors."""
    probes = [
        ("positive", "positive client probe", positive_probe_source(POSITIVE_HEADERS)),
        ("app_config", "AppConfig probe", app_config_probe_source()),
    ]
    for header, type_name in OPAQUE_TYPES:
        probes.append(
            ("opaque", f"{type_name} ({header})", opaque_probe_source(header, type_name))
        )
    probes.append(
        (
            "snip_opaque",
            "SnipRegistry (private editor header)",
            opaque_probe_source("snippet.h", "SnipRegistry"),
        )
    )
    for header in PRIVATE_HEADERS:
        probes.append(("private", header, private_header_probe_source(header)))
    return probes


def evaluate_probe(kind, label, result):
    """validate one completed compiler probe result and return an optional error string."""
    if kind in ("positive", "app_config"):
        if result.returncode != 0:
            detail = result.stderr.strip() or f"exit {result.returncode}"
            return f"{label} failed:\n{detail}"
        return None
    if kind in ("opaque", "snip_opaque"):
        if result.returncode == 0:
            return f"opaque probe {label} unexpectedly compiled"
        if not matches_any(result.stderr, INCOMPLETE_MARKERS):
            detail = result.stderr.strip() or f"exit {result.returncode}"
            return f"opaque probe {label} failed without incomplete-type error:\n{detail}"
        return None
    if result.returncode == 0:
        return f"private header probe {label} unexpectedly compiled"
    if not matches_any(result.stderr, MISSING_HEADER_MARKERS):
        detail = result.stderr.strip() or f"exit {result.returncode}"
        return f"private header probe {label} failed without missing-header error:\n{detail}"
    return None


def run_all_probes(root, compiler):
    """execute positive, opaque-type, and private-header probes concurrently."""
    include_flags = public_include_flags(root)
    if not include_flags:
        return [f"no public include directories found under {root / 'src'}"], 0

    probes = build_probes()
    workers = max(1, os.cpu_count() or 4)
    failures = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as executor:
        def run_probe(probe):
            """run a probe with its required include boundary."""
            kind, _label, source = probe
            flags = include_flags
            if kind == "snip_opaque":
                flags = [*include_flags, f"-I{root / 'src' / 'editor' / 'src'}"]
            return run_compiler(compiler, flags, source)

        results = list(executor.map(run_probe, probes))

    for (kind, label, _), result in zip(probes, results):
        error = evaluate_probe(kind, label, result)
        if error is not None:
            failures.append(error)

    return failures, len(probes)


def parse_args(argv):
    """parse command-line arguments for the encapsulation gate."""
    default_root = pathlib.Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(
        description="check public header encapsulation with strict C23 compiler probes",
    )
    parser.add_argument(
        "--root",
        type=pathlib.Path,
        default=default_root,
        help="repository root containing src/<module>/include directories",
    )
    return parser.parse_args(argv)


def main(argv=None):
    """run encapsulation probes and return a process exit code."""
    args = parse_args(argv)
    compiler_raw = os.environ.get("CC", "cc")
    compiler = shlex.split(compiler_raw)
    if not compiler:
        print("encapsulation: CC environment variable is empty", file=sys.stderr)
        return 2

    root = args.root.resolve()
    try:
        failures, probe_count = run_all_probes(root, compiler)
    except OSError as exc:
        print(f"encapsulation: failed to invoke compiler {compiler_raw!r}: {exc}", file=sys.stderr)
        return 2

    if failures:
        for failure in failures:
            print(f"encapsulation: {failure}", file=sys.stderr)
        print(f"encapsulation: {len(failures)}/{probe_count} probe(s) failed", file=sys.stderr)
        return 1

    print(f"encapsulation: {probe_count}/{probe_count} probes passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
