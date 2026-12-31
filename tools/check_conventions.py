# author: Walter Linhares
# created: 2026-12-27
# modified: 2026-12-31

"""Enforce Novus C23 refactor conventions and module DAG boundaries."""

import argparse
import bisect
import concurrent.futures
import datetime
import os
import pathlib
import posixpath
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
SCRIPT_HEADER = re.compile(
    rb"\A(?:#![^\r\n]*\r?\n)?"
    rb"# author: ([^\r\n]+)\r?\n"
    rb"# created: (\d{4}-\d{2}-\d{2})\r?\n"
    rb"# modified: (\d{4}-\d{2}-\d{2})(?:\r?\n|\Z)"
)
NOLINT_COMMENT = re.compile(
    r"^/\*\s*NOLINT(?:BEGIN|END|NEXTLINE)?(?:\([^)]*\))?\s*\*/$"
)
RAW_ALLOC = re.compile(r"(?<![.>])\b(malloc|calloc|realloc|free)\s*\(")
AMBIENT_HEAP = re.compile(r"(?<![.>])\ballocator_heap\s*\(")
RAW_NUMERIC_TYPE = re.compile(
    r"\b(int8_t|int16_t|int32_t|int64_t|uint8_t|uint16_t|uint32_t|uint64_t"
    r"|size_t|ptrdiff_t|uintptr_t|intptr_t)\b"
)
INCLUDE_DIRECTIVE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', re.MULTILINE)
WORD_TOKEN = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
PARAM_TOKEN = re.compile(r"[A-Za-z_][A-Za-z0-9_]*|\*")
CAST_TOKEN = re.compile(r"[A-Za-z_][A-Za-z0-9_]*|\*|[^ \t\r\n]")
PROSE_TOKEN = re.compile(r"[A-Za-z][A-Za-z0-9_-]*")
CONDITION_KEYWORD = re.compile(r"\b(?:if|while)\s*\(")
BOOL_OPERATOR = re.compile(r"&&|\|\|")
SIG_PREFIX = re.compile(r"\ASIG(?:[A-Z0-9_]+)?(?:\b|(?=\W))")
FN_PTR_PARAM = re.compile(r"\(\s*\*\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)")
SOURCE_SUFFIXES = (".c", ".h")
PRODUCTION_C_LINE_LIMIT = 1200
LEGACY_C_LINE_LIMITS = {
    "src/config/src/config.c": 1765,
    "src/core/src/fs.c": 1971,
    "src/editor/src/app.c": 1263,
    "src/editor/src/command.c": 1454,
    "src/editor/src/complete.c": 1309,
    "src/editor/src/ex_commands.c": 1884,
    "src/editor/src/githunk.c": 1338,
    "src/editor/src/keymap.c": 1234,
    "src/editor/src/mouse.c": 1373,
    "src/editor/src/plugin_mgr.c": 1461,
    "src/editor/src/tree_ops.c": 1299,
    "src/lsp/src/host_lifecycle.c": 1249,
    "src/syntax/src/lex_generic.c": 1792,
    "src/term/src/input.c": 1209,
    "src/term/src/layout.c": 1623,
    "src/ui/src/file_tree.c": 1557,
}
SCRIPT_SUFFIXES = (".py", ".rb", ".sh")
RUBY_MAX_FUNC_LINES = 40
RUBY_HEREDOC_OPENER = re.compile(
    r"<<([-~]?)(?:'([^']*)'|\"([^\"]*)\"|`([^`]*)`|([A-Za-z_][A-Za-z0-9_]*))"
)
RUBY_PERCENT_TAG = frozenset("wWiIqQrsx")
RUBY_PERCENT_PAIRS = {"(": ")", "[": "]", "{": "}", "<": ">"}
RUBY_VALUE_STARTER_KEYWORDS = frozenset({
    "if",
    "unless",
    "while",
    "until",
    "elsif",
    "when",
    "case",
    "return",
    "and",
    "or",
    "not",
    "in",
    "do",
    "then",
    "else",
    "begin",
    "rescue",
    "ensure",
    "yield",
    "next",
    "break",
})
RUBY_VALUE_STARTER_TOKENS = frozenset({
    "(", "[", "{", ",", "=", "==", "!=", "=~", "!~", "<", ">", "<=", ">=",
    "+", "-", "*", "/", "%", "&", "|", "^", "!", "~", "?", ":", "&&", "||",
    "=>", "<<", ">>", ";", "\n",
})
RUBY_BLOCK_OPEN_ALWAYS = frozenset({"def", "class", "module", "begin", "case", "do"})
RUBY_BLOCK_OPEN_SOL = frozenset({"if", "unless", "while", "until", "for"})
RUBY_SOL_PRECEDERS = frozenset({
    "then",
    "else",
    "elsif",
    "when",
    "do",
    "begin",
    "rescue",
    "ensure",
})
RUBY_SOL_CHARS = frozenset({";", "=", "=>", "(", "[", "{", ",", ":"})
RUBY_TOKEN = re.compile(
    r"::|=>|&&|\|\||==|!=|<=|>=|<<|>>"
    r"|[A-Za-z_][A-Za-z0-9_]*[?!]?"
    r"|[0-9]+(?:\.[0-9]+)?"
    r"|\n|[^\s]"
)
RUBY_IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")

RAW_ALLOC_ALLOWED = frozenset({
    "src/core/mem.c",
    "src/core/arena.c",
    "src/core/src/mem.c",
    "src/core/src/arena.c",
})

AMBIENT_HEAP_ALLOWED = frozenset({
    "src/core/include/core/allocator.h",
    "src/core/src/allocator.c",
    "src/editor/src/app.c",
})

TEST_ALLOCATOR_PATH = "tests/unit/test_harness.h"

TYPES_HEADER_ALLOWED = frozenset({
    "src/core/include/core/types.h",
})

CONTROL_KEYWORDS = frozenset({
    "if",
    "for",
    "while",
    "switch",
    "sizeof",
    "alignof",
    "typeof",
    "else",
    "do",
    "return",
    "case",
    "struct",
    "union",
    "enum",
    "typedef",
    "_Static_assert",
    "static_assert",
    "constexpr",
    "attribute",
    "__attribute__",
    "static_cast",
    "reinterpret_cast",
    "const_cast",
})

CAST_ALLOWED_PRECEDERS = frozenset({
    "return",
    "else",
    "case",
    "do",
})

QUALIFIER_KEYWORDS = frozenset({
    "const",
    "volatile",
    "restrict",
    "_Atomic",
    "register",
    "static",
    "extern",
    "inline",
    "auto",
    "constexpr",
})

TAG_KEYWORDS = frozenset({"struct", "union", "enum"})

TYPE_KEYWORDS = frozenset({
    "void",
    "char",
    "short",
    "int",
    "long",
    "signed",
    "unsigned",
    "float",
    "double",
    "bool",
    "_Bool",
    "_Complex",
    "i8",
    "i16",
    "i32",
    "i64",
    "u8",
    "u16",
    "u32",
    "u64",
    "usize",
    "isize",
    "uptr",
    "iptr",
    "f32",
    "f64",
})

CAST_PRIMITIVE_TYPES = TYPE_KEYWORDS | frozenset({
    "int8_t",
    "int16_t",
    "int32_t",
    "int64_t",
    "uint8_t",
    "uint16_t",
    "uint32_t",
    "uint64_t",
    "size_t",
    "ptrdiff_t",
    "uintptr_t",
    "intptr_t",
    "ssize_t",
    "tcflag_t",
    "pid_t",
    "mode_t",
    "off_t",
    "uid_t",
    "gid_t",
    "sig_atomic_t",
    "nfds_t",
    "time_t",
})

CAST_OPERAND_STARTERS = frozenset("(&*!~+-'\"")

BANNED_PARAMS = frozenset({
    "ws",
    "buf",
    "ed",
    "ctx",
    "cx",
    "idx",
    "cnt",
    "pos",
    "len",
    "cap",
    "off",
    "dst",
    "src",
    "col",
    "sel",
    "cur",
    "dir",
    "err",
    "fg",
    "bg",
    "hl",
    "lang",
    "cfg",
    "srv",
    "req",
    "rsp",
    "doc",
    "ut",
    "cs",
    "mb",
    "re",
    "sc",
    "st",
    "fd",
    "ch",
    "pt",
    "ptr",
    "str",
    "num",
    "val",
    "res",
    "ret",
    "tmp",
    "arg",
    "cmd",
    "msg",
    "tok",
    "pat",
    "lit",
    "reg",
    "cb",
})

PROPER_WORDS = frozenset({
    "UTF-8",
    "ASCII",
    "POSIX",
    "LSP",
    "JSON",
    "TOML",
    "C23",
    "EOF",
    "NULL",
    "HTTP",
    "API",
    "ABI",
    "AST",
    "BOM",
    "CRLF",
    "LF",
    "SGR",
    "OSC",
    "URL",
    "URI",
    "XDG",
    "AVL",
    "DAG",
    "ID",
    "IO",
    "OS",
    "FD",
    "PID",
    "TTY",
    "CPU",
    "NUL",
    "UCD",
    "CLI",
    "RGB",
    "ANSI",
    "TLS",
    "TCP",
    "UDP",
    "IPC",
    "RPC",
    "HTML",
    "CSS",
    "XML",
    "SQL",
    "GCC",
    "IEEE",
    "RFC",
    "ISO",
    "MIME",
    "PNG",
    "SVG",
    "PDF",
    "MD",
    "README",
    "Novus",
})

ALLOWED_INCLUDES = {
    "core": frozenset({"core"}),
    "text": frozenset({"core", "text"}),
    "git": frozenset({"core", "git"}),
    "buffer": frozenset({"core", "text", "buffer"}),
    "regex": frozenset({"core", "text", "buffer", "regex"}),
    "selection": frozenset({"core", "text", "buffer", "selection"}),
    "syntax": frozenset({"core", "text", "buffer", "syntax"}),
    "grammar": frozenset({"core", "text", "buffer", "regex", "syntax", "grammar"}),
    "term": frozenset({"core", "text", "buffer", "term"}),
    "ui": frozenset({"core", "text", "buffer", "git", "syntax", "term", "ui"}),
    "lsp": frozenset({
        "core",
        "text",
        "buffer",
        "selection",
        "syntax",
        "grammar",
        "term",
        "lsp",
    }),
    "config": frozenset({
        "core",
        "text",
        "buffer",
        "grammar",
        "lsp",
        "term",
        "ui",
        "config",
    }),
    "script": frozenset({"core", "script"}),
    "editor": frozenset({
        "core",
        "text",
        "buffer",
        "git",
        "regex",
        "selection",
        "syntax",
        "grammar",
        "term",
        "ui",
        "lsp",
        "config",
        "script",
        "editor",
    }),
    "main.c": frozenset({"core", "term", "config", "grammar", "editor"}),
}


class CheckError(Exception):
    """Represent a configuration or command-line error."""


def find_root():
    """Locate the repository root using config markers or git metadata."""
    cwd = pathlib.Path.cwd()
    if (cwd / ".clang-format-ignore").is_file():
        return cwd
    result = subprocess.run(
        ["git", "rev-parse", "--show-toplevel"],
        check=False,
        capture_output=True,
    )
    if result.returncode == 0:
        return pathlib.Path(result.stdout.decode("utf-8").strip())
    raise CheckError("cannot locate repository root (.clang-format-ignore not found)")


def load_excluded(root):
    """Read exact generated-file exclusions from .clang-format-ignore."""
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


def normalize_path(root, raw_path):
    """Convert a supplied path to a normalized posix path relative to root."""
    candidate = pathlib.Path(raw_path)
    resolved = candidate.resolve() if candidate.is_absolute() else (pathlib.Path.cwd() / candidate).resolve()
    root_resolved = root.resolve()
    if not resolved.is_file():
        raise CheckError(f"file not found: {raw_path}")
    try:
        return resolved.relative_to(root_resolved).as_posix()
    except ValueError as error:
        raise CheckError(f"path outside repository root: {raw_path}") from error


def collect_sources(root, excluded, directories=("src",)):
    """Return sorted hand-authored C and header files from selected trees."""
    paths = []
    for directory in directories:
        source_dir = root / directory
        if not source_dir.is_dir():
            if directory == "src":
                raise CheckError("missing src directory")
            continue
        for entry in source_dir.rglob("*"):
            if not entry.is_file() or entry.suffix not in SOURCE_SUFFIXES:
                continue
            rel = entry.relative_to(root).as_posix()
            if rel not in excluded:
                paths.append(rel)
    return sorted(paths)


def valid_date(value):
    """Accept only real ISO calendar dates, not normalized or partial dates."""
    try:
        parsed = datetime.date.fromisoformat(value.decode("ascii"))
    except (ValueError, UnicodeDecodeError):
        return None
    if parsed.isoformat().encode("ascii") != value:
        return None
    return parsed


def format_issue(path, line, rule, message):
    """Format a single convention violation line."""
    return f"{path}:{line}: {rule}: {message}"


def line_offsets(text):
    """Compute starting character offsets for every line in text."""
    offsets = [0]
    start = 0
    while True:
        found = text.find("\n", start)
        if found == -1:
            return offsets
        offsets.append(found + 1)
        start = found + 1


def line_number(offsets, index):
    """Return the one-based line number for a character offset."""
    return bisect.bisect_right(offsets, index)


def blank_span(chars, start, end):
    """Replace non-newline characters in a slice with spaces."""
    for index in range(start, end):
        if chars[index] != "\n":
            chars[index] = " "


def scan_source_full(text):
    """strip comments and mask strings while recording doc blocks and non-doc comments."""
    length = len(text)
    no_comments = list(text)
    masked = list(text)
    doc_blocks = {}
    inline_comments = []
    index = 0
    while index < length:
        current = text[index]
        nxt = text[index + 1] if index + 1 < length else ""
        if current == "/" and nxt == "/":
            start = index
            index += 2
            while index < length and text[index] != "\n":
                index += 1
            blank_span(no_comments, start, index)
            blank_span(masked, start, index)
            inline_comments.append((start, text[start:index]))
            continue
        if current == "/" and nxt == "*":
            start = index
            is_doc = index + 2 < length and text[index + 2] == "*" and (
                index + 3 >= length or text[index + 3] != "/"
            )
            index += 2
            while index < length:
                if text[index] == "*" and index + 1 < length and text[index + 1] == "/":
                    index += 2
                    break
                index += 1
            blank_span(no_comments, start, index)
            blank_span(masked, start, index)
            comment_text = text[start:index]
            if is_doc:
                doc_blocks[start] = (index, comment_text)
            else:
                inline_comments.append((start, comment_text))
            continue
        if current in ('"', "'"):
            quote = current
            start = index
            index += 1
            while index < length:
                char = text[index]
                if char == "\\":
                    index += 2
                    continue
                index += 1
                if char == quote or char == "\n":
                    break
            blank_span(masked, start, min(index, length))
            continue
        index += 1
    return "".join(no_comments), "".join(masked), doc_blocks, inline_comments


def scan_source(text):
    """Strip comments and mask strings in one pass while recording doc blocks."""
    no_comments, masked, doc_blocks, _ = scan_source_full(text)
    return no_comments, masked, doc_blocks


def blank_directives(masked):
    """Replace preprocessor directive lines and continuations with spaces."""
    chars = list(masked)
    length = len(masked)
    index = 0
    at_line_start = True
    while index < length:
        if at_line_start:
            cursor = index
            while cursor < length and masked[cursor] in (" ", "\t"):
                cursor += 1
            if cursor < length and masked[cursor] == "#":
                start = cursor
                while cursor < length:
                    newline = masked.find("\n", cursor)
                    if newline == -1:
                        cursor = length
                        break
                    trimmed = newline - 1
                    while trimmed >= cursor and masked[trimmed] in (" ", "\t", "\r"):
                        trimmed -= 1
                    cursor = newline + 1
                    if trimmed < start or masked[trimmed] != "\\":
                        break
                blank_span(chars, start, cursor)
                index = cursor
                at_line_start = True
                continue
        at_line_start = masked[index] == "\n"
        index += 1
    return "".join(chars)


def find_matching(text, start, open_char, close_char):
    """Return the index of the matching closing delimiter or minus one."""
    depth = 0
    for index in range(start, len(text)):
        char = text[index]
        if char == open_char:
            depth += 1
        elif char == close_char:
            depth -= 1
            if depth == 0:
                return index
    return -1


def skip_trailing_attributes(text, index):
    """Advance past whitespace and C23 or compiler attributes."""
    length = len(text)
    while index < length:
        while index < length and text[index].isspace():
            index += 1
        if text.startswith("[[", index):
            close = text.find("]]", index + 2)
            if close == -1:
                return index
            index = close + 2
            continue
        if text.startswith("__attribute__", index):
            cursor = index + len("__attribute__")
            while cursor < length and text[cursor].isspace():
                cursor += 1
            if cursor < length and text[cursor] == "(":
                close = find_matching(text, cursor, "(", ")")
                if close != -1:
                    index = close + 1
                    continue
        break
    return index


def find_head_start(text, start, end):
    """Locate the first non-whitespace token of a declaration head."""
    cursor = start
    while cursor < end and text[cursor].isspace():
        cursor += 1
    return cursor


def find_functions(body_code):
    """Collect top-level C function definitions and prototype declarations."""
    functions = []
    length = len(body_code)
    depth = 0
    stmt_start = 0
    index = 0
    while index < length:
        char = body_code[index]
        if char == "{":
            depth += 1
            index += 1
            continue
        if char == "}":
            depth = max(0, depth - 1)
            if depth == 0:
                stmt_start = index + 1
            index += 1
            continue
        if char == ";" and depth == 0:
            stmt_start = index + 1
            index += 1
            continue
        if char == "(" and depth == 0:
            head_start = find_head_start(body_code, stmt_start, index)
            head_text = body_code[head_start:index]
            if "=" in head_text:
                close = find_matching(body_code, index, "(", ")")
                index = close + 1 if close != -1 else index + 1
                continue
            words = list(WORD_TOKEN.finditer(head_text))
            if not words:
                close = find_matching(body_code, index, "(", ")")
                index = close + 1 if close != -1 else index + 1
                continue
            name_match = words[-1]
            name = name_match.group(0)
            if name in CONTROL_KEYWORDS or words[0].group(0) == "typedef":
                close = find_matching(body_code, index, "(", ")")
                index = close + 1 if close != -1 else index + 1
                continue
            has_specifier = len(words) >= 2
            close = find_matching(body_code, index, "(", ")")
            if close == -1:
                break
            after = skip_trailing_attributes(body_code, close + 1)
            if has_specifier and after < length and body_code[after] in ("{", ";"):
                is_definition = body_code[after] == "{"
                functions.append({
                    "is_definition": is_definition,
                    "head_start": head_start,
                    "name": name,
                    "name_offset": head_start + name_match.start(),
                    "params_start": index + 1,
                    "params_end": close,
                    "body_start": after if is_definition else -1,
                })
                if is_definition:
                    index = after
                    continue
                stmt_start = after + 1
                index = after + 1
                continue
            index = close + 1
            continue
        index += 1
    return functions


def strip_attributes(segment):
    """Replace C23 and compiler attributes inside a parameter segment with spaces."""
    chars = list(segment)
    index = 0
    length = len(segment)
    while index < length:
        if segment.startswith("[[", index):
            close = segment.find("]]", index + 2)
            if close == -1:
                break
            blank_span(chars, index, close + 2)
            index = close + 2
            continue
        if segment.startswith("__attribute__", index):
            cursor = index + len("__attribute__")
            while cursor < length and segment[cursor].isspace():
                cursor += 1
            if cursor < length and segment[cursor] == "(":
                close = find_matching(segment, cursor, "(", ")")
                if close != -1:
                    blank_span(chars, index, close + 1)
                    index = close + 1
                    continue
        index += 1
    return "".join(chars)


def strip_brackets(segment):
    """Replace bracketed array dimensions with spaces while recording presence."""
    chars = list(segment)
    had_bracket = False
    index = 0
    length = len(segment)
    while index < length:
        if segment[index] == "[":
            close = find_matching(segment, index, "[", "]")
            if close == -1:
                break
            had_bracket = True
            blank_span(chars, index, close + 1)
            index = close + 1
            continue
        index += 1
    return "".join(chars), had_bracket


def split_params(params_text):
    """Split a parameter list at top-level commas, returning text and offset pairs."""
    segments = []
    depth = 0
    start = 0
    for index, char in enumerate(params_text):
        if char in ("(", "["):
            depth += 1
        elif char in (")", "]"):
            depth = max(0, depth - 1)
        elif char == "," and depth == 0:
            segments.append((params_text[start:index], start))
            start = index + 1
    segments.append((params_text[start:], start))
    return segments


def extract_param(segment, base_offset):
    """Extract the declared parameter identifier name and absolute offset."""
    cleaned = strip_attributes(segment)
    if not cleaned.strip() or cleaned.strip() in ("void", "..."):
        return None
    fn_match = FN_PTR_PARAM.search(cleaned)
    if fn_match is not None:
        return fn_match.group(1), base_offset + fn_match.start(1)
    cleaned, had_bracket = strip_brackets(cleaned)
    tokens = list(PARAM_TOKEN.finditer(cleaned))
    if not tokens or tokens[-1].group(0) == "*":
        return None
    last = tokens[-1]
    name = last.group(0)
    if name in QUALIFIER_KEYWORDS or name in TYPE_KEYWORDS or name in TAG_KEYWORDS:
        return None
    preceding = tokens[:-1]
    has_pointer = any(token.group(0) == "*" for token in preceding)
    has_type_keyword = any(token.group(0) in TYPE_KEYWORDS for token in preceding)
    non_qualifier = []
    skip_tag = False
    for token in preceding:
        value = token.group(0)
        if value == "*" or value in QUALIFIER_KEYWORDS:
            continue
        if value in TAG_KEYWORDS:
            skip_tag = True
            non_qualifier.append(value)
            continue
        if skip_tag:
            skip_tag = False
            continue
        non_qualifier.append(value)
    if has_pointer or had_bracket or has_type_keyword or non_qualifier:
        return name, base_offset + last.start()
    return None


def banned_param(name):
    """Return true when a parameter name violates the strict naming policy."""
    if len(name) == 1 and name.isascii() and name.isalpha():
        return True
    return name in BANNED_PARAMS


def allowed_capital(text):
    """Return true when leading capitalized text is an allowed proper noun or acronym."""
    if text.startswith("O("):
        return True
    if SIG_PREFIX.match(text) is not None:
        return True
    match = PROSE_TOKEN.match(text)
    if match is None:
        return False
    token = match.group(0)
    if token in PROPER_WORDS:
        return True
    if token.endswith("s") and token[:-1] in PROPER_WORDS:
        return True
    return False


def check_prose_start(text):
    """Return the offending capitalized word if prose does not begin lowercase."""
    stripped = text.lstrip()
    if not stripped:
        return None
    first = stripped[0]
    if not ("A" <= first <= "Z"):
        return None
    if allowed_capital(stripped):
        return None
    match = PROSE_TOKEN.match(stripped)
    return match.group(0) if match is not None else first


def doc_lines(block_text):
    """Strip comment delimiters and leading star prefixes from a doc block."""
    inner = block_text[3:-2] if block_text.endswith("*/") else block_text[3:]
    result = []
    for raw in inner.splitlines():
        line = raw.lstrip()
        if line.startswith("*"):
            line = line[1:].lstrip()
        result.append(line.rstrip())
    return result


def doc_prose_error(block_text):
    """Validate lowercase prose starts across paragraphs and tag descriptions."""
    previous_blank = True
    for line in doc_lines(block_text):
        if not line:
            previous_blank = True
            continue
        if line.startswith("@param"):
            parts = line.split(None, 2)
            if len(parts) == 3:
                offending = check_prose_start(parts[2])
                if offending is not None:
                    return f"doc block @param prose must start lowercase (found '{offending}')"
            previous_blank = False
            continue
        if line.startswith("@return"):
            parts = line.split(None, 1)
            if len(parts) == 2:
                offending = check_prose_start(parts[1])
                if offending is not None:
                    return f"doc block @return prose must start lowercase (found '{offending}')"
            previous_blank = False
            continue
        if line.startswith("@"):
            previous_blank = False
            continue
        if previous_blank:
            offending = check_prose_start(line)
            if offending is not None:
                return f"doc block prose must start lowercase (found '{offending}')"
        previous_blank = False
    return None


def preceding_doc(text, doc_blocks, head_start):
    """Return the doc block text immediately above head_start, or None."""
    best = None
    for start, (end, block_text) in doc_blocks.items():
        if end <= head_start:
            gap = text[end:head_start]
            if not gap.strip() and gap.count("\n") <= 1:
                if best is None or end > best[0]:
                    best = (end, start, block_text)
    if best is None:
        return None
    return best[1], best[2]


def check_header(path, raw_bytes):
    """Validate exact metadata block format and chronological ISO dates."""
    match = HEADER.match(raw_bytes)
    if match is None or not match.group(1).strip():
        return [format_issue(path, 1, "header", "missing or malformed source header")]
    created = valid_date(match.group(2))
    modified = valid_date(match.group(3))
    if created is None or modified is None:
        return [format_issue(path, 1, "header", "invalid date in source header")]
    if modified < created:
        return [
            format_issue(
                path,
                1,
                "header",
                "source header chronology has modified before created",
            )
        ]
    return []


def check_emdash(path, text):
    """Reject U+2014 em-dash characters anywhere in the file."""
    issues = []
    for index, line in enumerate(text.splitlines(), start=1):
        if "\u2014" in line:
            issues.append(
                format_issue(path, index, "em-dash", "em-dash character is forbidden")
            )
    return issues


def check_allocs(path, masked, offsets):
    """Reject direct heap allocator calls outside core allocator files."""
    if path in RAW_ALLOC_ALLOWED:
        return []
    issues = []
    for match in RAW_ALLOC.finditer(masked):
        line = line_number(offsets, match.start())
        name = match.group(1)
        issues.append(
            format_issue(
                path,
                line,
                "raw-alloc",
                f"direct call to {name} is forbidden outside core allocator modules",
            )
        )
    return issues


def check_ambient_heap(path, masked, offsets, functions):
    """Reject ambient allocator_heap calls outside the allocator module and composition root."""
    if path in AMBIENT_HEAP_ALLOWED:
        return []
    matches = list(AMBIENT_HEAP.finditer(masked))
    if path == TEST_ALLOCATOR_PATH:
        authorized = []
        for item in functions:
            if not item["is_definition"] or item["name"] != "test_allocator":
                continue
            body_start = item["body_start"]
            body_end = find_matching(masked, body_start, "{", "}")
            if body_end == -1:
                continue
            body = masked[body_start:body_end + 1]
            if re.fullmatch(r"\{\s*return\s+allocator_heap\s*\(\s*\)\s*;\s*\}", body):
                authorized.append((body_start, body_end))
        if len(authorized) == 1:
            body_start, body_end = authorized[0]
            matches = [
                match
                for match in matches
                if not body_start <= match.start() <= body_end
            ]
    issues = []
    for match in matches:
        line = line_number(offsets, match.start())
        issues.append(
            format_issue(
                path,
                line,
                "no-ambient-heap",
                "allocator_heap is allowed only in src/core/include/core/allocator.h, "
                "src/core/src/allocator.c, src/editor/src/app.c, or the exact test_allocator() body in "
                "tests/unit/test_harness.h",
            )
        )
    return issues


def check_docs(path, text, doc_blocks, functions, offsets):
    """Require lowercase doc blocks immediately above every function definition."""
    issues = []
    for item in functions:
        if not item["is_definition"]:
            continue
        found = preceding_doc(text, doc_blocks, item["head_start"])
        if found is None:
            line = line_number(offsets, item["name_offset"])
            issues.append(
                format_issue(
                    path,
                    line,
                    "doc-block",
                    f"missing /** ... */ doc block for function '{item['name']}'",
                )
            )
            continue
        doc_start, block_text = found
        error = doc_prose_error(block_text)
        if error is not None:
            line = line_number(offsets, doc_start)
            issues.append(format_issue(path, line, "doc-block", error))
    return issues


def check_params(path, masked, functions, offsets):
    """Reject single-letter and banned abbreviated parameter names."""
    issues = []
    for item in functions:
        params_text = masked[item["params_start"]:item["params_end"]]
        for segment, rel_offset in split_params(params_text):
            extracted = extract_param(segment, item["params_start"] + rel_offset)
            if extracted is None:
                continue
            name, abs_offset = extracted
            if banned_param(name):
                line = line_number(offsets, abs_offset)
                issues.append(
                    format_issue(
                        path,
                        line,
                        "param-name",
                        f"banned parameter name '{name}' in '{item['name']}'",
                    )
                )
    return issues


def check_numeric_types(path, masked, offsets):
    """Reject raw fixed-width or pointer-sized integer type names outside types.h."""
    if path in TYPES_HEADER_ALLOWED:
        return []
    issues = []
    for match in RAW_NUMERIC_TYPE.finditer(masked):
        line = line_number(offsets, match.start())
        name = match.group(1)
        issues.append(
            format_issue(
                path,
                line,
                "numeric-type",
                f"raw numeric type '{name}' is forbidden outside core/types.h",
            )
        )
    return issues


def preceding_identifier(text, index):
    """Return the identifier immediately before index, ignoring whitespace."""
    cursor = index - 1
    while cursor >= 0 and text[cursor].isspace():
        cursor -= 1
    if cursor < 0 or not (text[cursor].isalnum() or text[cursor] == "_"):
        return None
    end = cursor + 1
    while cursor >= 0 and (text[cursor].isalnum() or text[cursor] == "_"):
        cursor -= 1
    return text[cursor + 1:end]


def is_pascal_type_name(token):
    """Return true when token is a PascalCase user-defined type name."""
    if not token or not ("A" <= token[0] <= "Z"):
        return False
    return any("a" <= char <= "z" for char in token)


def is_cast_type_spec(inner):
    """Return true when stripped parenthesized text looks like a C cast type."""
    stripped = inner.strip()
    if not stripped or stripped.startswith("*"):
        return False
    tokens = CAST_TOKEN.findall(stripped)
    if not tokens:
        return False
    has_tag = False
    base_tokens = []
    expect_tag_name = False
    for token in tokens:
        if token == "*":
            continue
        if not (token[0].isalpha() or token[0] == "_"):
            return False
        if token in QUALIFIER_KEYWORDS:
            continue
        if expect_tag_name:
            expect_tag_name = False
            continue
        if token in TAG_KEYWORDS:
            has_tag = True
            expect_tag_name = True
            continue
        base_tokens.append(token)
    if expect_tag_name:
        return False
    if has_tag and not base_tokens:
        return True
    if not base_tokens:
        return False
    if all(token in CAST_PRIMITIVE_TYPES for token in base_tokens):
        return True
    if len(base_tokens) == 1 and is_pascal_type_name(base_tokens[0]):
        return True
    return False


def check_raw_casts(path, body_code, no_comments, offsets):
    """Reject C-style cast expressions outside core/types.h."""
    if path in TYPES_HEADER_ALLOWED:
        return []
    issues = []
    length = len(body_code)
    index = 0
    while index < length:
        if body_code[index] != "(":
            index += 1
            continue
        close = find_matching(body_code, index, "(", ")")
        if close == -1:
            break
        preceder = preceding_identifier(body_code, index)
        if preceder is not None and preceder not in CAST_ALLOWED_PRECEDERS:
            index += 1
            continue
        inner = body_code[index + 1:close]
        if not is_cast_type_spec(inner):
            index += 1
            continue
        after = close + 1
        while after < length and no_comments[after].isspace():
            after += 1
        if after >= length:
            index += 1
            continue
        next_char = no_comments[after]
        if next_char == "{":
            index += 1
            continue
        if next_char.isalnum() or next_char == "_" or next_char in CAST_OPERAND_STARTERS:
            line = line_number(offsets, index)
            issues.append(
                format_issue(
                    path,
                    line,
                    "raw-cast",
                    f"raw C-style cast '({inner.strip()})' is forbidden outside core/types.h",
                )
            )
        index += 1
    return issues


def count_params(params_text):
    """Count declared parameters in a parameter list, excluding void and ellipsis."""
    count = 0
    for segment, _ in split_params(params_text):
        stripped = strip_attributes(segment).strip()
        if not stripped or stripped in ("void", "..."):
            continue
        count += 1
    return count


def check_density(path, body_code, functions, offsets, max_func_lines, max_params):
    """Enforce function body line count and parameter count ceilings."""
    issues = []
    for item in functions:
        if not item["is_definition"]:
            continue
        line = line_number(offsets, item["name_offset"])
        params_text = body_code[item["params_start"]:item["params_end"]]
        param_count = count_params(params_text)
        if param_count > max_params:
            issues.append(
                format_issue(
                    path,
                    line,
                    "param-count",
                    f"function '{item['name']}' has {param_count} parameters (max {max_params})",
                )
            )
        body_start = item["body_start"]
        if body_start < 0:
            continue
        body_end = find_matching(body_code, body_start, "{", "}")
        if body_end == -1:
            continue
        open_line = line_number(offsets, body_start)
        close_line = line_number(offsets, body_end)
        body_lines = max(0, close_line - open_line - 1)
        if body_lines > max_func_lines:
            issues.append(
                format_issue(
                    path,
                    line,
                    "func-length",
                    f"function '{item['name']}' has {body_lines} body lines (max {max_func_lines})",
                )
            )
    return issues


def check_no_ternary(path, masked, offsets):
    """reject every ternary operator token outside comments and literals."""
    issues = []
    for index, char in enumerate(masked):
        if char == "?":
            line = line_number(offsets, index)
            issues.append(
                format_issue(
                    path,
                    line,
                    "no-ternary",
                    "ternary operator is forbidden; use if/else or a helper",
                )
            )
    return issues


def check_complex_conditions(path, body_code, offsets):
    """reject if and while conditions with stacked or multi-line boolean clauses."""
    issues = []
    for match in CONDITION_KEYWORD.finditer(body_code):
        open_paren = match.end() - 1
        close_paren = find_matching(body_code, open_paren, "(", ")")
        if close_paren == -1:
            continue
        condition = body_code[open_paren + 1:close_paren]
        bool_count = len(BOOL_OPERATOR.findall(condition))
        if bool_count == 0:
            continue
        line = line_number(offsets, match.start())
        if bool_count >= 2:
            issues.append(
                format_issue(
                    path,
                    line,
                    "complex-condition",
                    "condition stacks 3 or more boolean clauses; split into guards, locals, or a helper",
                )
            )
        elif "\n" in condition:
            issues.append(
                format_issue(
                    path,
                    line,
                    "complex-condition",
                    "multi-line boolean condition; split into guards, locals, or a helper",
                )
            )
    return issues


def check_file(root, path, strict_names, density_limits, func_name_limits, max_line_len, max_nesting):
    """Run all file-level convention checks on one repository source path."""
    full_path = root / path
    try:
        raw_bytes = full_path.read_bytes()
    except OSError as error:
        raise CheckError(f"cannot read {path}: {error}") from error
    text = raw_bytes.decode("utf-8", errors="replace")
    offsets = line_offsets(text)
    no_comments, masked, doc_blocks, inline_comments = scan_source_full(text)
    body_code = blank_directives(masked)
    functions = find_functions(body_code)
    issues = []
    if path.startswith("src/"):
        line_limit = LEGACY_C_LINE_LIMITS.get(path, PRODUCTION_C_LINE_LIMIT)
        physical_lines = len(text.splitlines())
        if physical_lines > line_limit:
            issues.append(
                format_issue(
                    path,
                    line_limit + 1,
                    "file-lines",
                    f"production C/H has {physical_lines} physical lines; limit is {line_limit}",
                )
            )
    issues.extend(check_header(path, raw_bytes))
    issues.extend(check_emdash(path, text))
    issues.extend(check_inline_comments(path, raw_bytes, inline_comments, offsets))
    issues.extend(check_line_length(path, text, max_line_len))
    issues.extend(check_allocs(path, masked, offsets))
    issues.extend(check_ambient_heap(path, masked, offsets, functions))
    issues.extend(check_numeric_types(path, masked, offsets))
    issues.extend(check_raw_casts(path, body_code, no_comments, offsets))
    issues.extend(check_docs(path, text, doc_blocks, functions, offsets))
    if strict_names:
        max_func_words, max_func_chars = func_name_limits
        issues.extend(check_params(path, masked, functions, offsets))
        issues.extend(check_func_names(path, functions, offsets, max_func_words, max_func_chars))
    if density_limits is not None:
        max_func_lines, max_params = density_limits
        issues.extend(check_density(path, body_code, functions, offsets, max_func_lines, max_params))
        issues.extend(check_nesting_depth(path, body_code, functions, offsets, max_nesting))
        issues.extend(check_no_ternary(path, masked, offsets))
        issues.extend(check_complex_conditions(path, body_code, offsets))
    return issues


def header_span_end(raw_bytes):
    """return the decoded character end offset of a byte-0 header comment."""
    match = HEADER.match(raw_bytes)
    if match is not None:
        return len(match.group(0).decode("utf-8", errors="replace"))
    is_doc_start = raw_bytes.startswith(b"/**") and (
        len(raw_bytes) < 4 or raw_bytes[3:4] != b"/"
    )
    if raw_bytes.startswith(b"/*") and not is_doc_start:
        close = raw_bytes.find(b"*/", 2)
        if close != -1:
            return len(raw_bytes[: close + 2].decode("utf-8", errors="replace"))
    return 0


def check_inline_comments(path, raw_bytes, inline_comments, offsets):
    """reject non-doc inline and line comments outside the file header and nolint directives."""
    header_end = header_span_end(raw_bytes)
    issues = []
    for start, comment_text in inline_comments:
        if start < header_end:
            continue
        if comment_text.startswith("/*") and NOLINT_COMMENT.match(comment_text) is not None:
            continue
        line = line_number(offsets, start)
        if comment_text.startswith("//"):
            issues.append(
                format_issue(
                    path,
                    line,
                    "inline-comment",
                    "line comment '//' is forbidden; use /** ... */ doc blocks instead",
                )
            )
        else:
            issues.append(
                format_issue(
                    path,
                    line,
                    "inline-comment",
                    "non-doc block comment is forbidden; use /** ... */ doc blocks or exact NOLINT directives",
                )
            )
    return issues


def check_line_length(path, text, max_line_len):
    """reject any line exceeding the maximum character length."""
    issues = []
    for index, line in enumerate(text.splitlines(), start=1):
        if len(line) > max_line_len:
            issues.append(
                format_issue(
                    path,
                    index,
                    "line-length",
                    f"line has {len(line)} characters (max {max_line_len})",
                )
            )
    return issues


def max_inner_nesting(body_code, body_start, body_end):
    """compute maximum inner brace depth inside a function's outer braces."""
    depth = 0
    max_depth = 0
    for index in range(body_start, body_end + 1):
        char = body_code[index]
        if char == "{":
            depth += 1
            if depth > max_depth:
                max_depth = depth
        elif char == "}":
            depth = max(0, depth - 1)
    return max(0, max_depth - 1)


def check_nesting_depth(path, body_code, functions, offsets, max_nesting):
    """reject function definitions exceeding maximum inner brace nesting depth."""
    issues = []
    for item in functions:
        if not item["is_definition"]:
            continue
        body_start = item["body_start"]
        if body_start < 0:
            continue
        body_end = find_matching(body_code, body_start, "{", "}")
        if body_end == -1:
            continue
        inner_depth = max_inner_nesting(body_code, body_start, body_end)
        if inner_depth > max_nesting:
            line = line_number(offsets, item["name_offset"])
            issues.append(
                format_issue(
                    path,
                    line,
                    "nesting-depth",
                    f"function '{item['name']}' has nesting depth {inner_depth} (max {max_nesting})",
                )
            )
    return issues


def check_func_names(path, functions, offsets, max_func_words, max_func_chars):
    """reject function declarations and definitions exceeding word or character caps."""
    issues = []
    for item in functions:
        name = item["name"]
        line = line_number(offsets, item["name_offset"])
        word_count = len([word for word in name.split("_") if word])
        if word_count > max_func_words:
            issues.append(
                format_issue(
                    path,
                    line,
                    "func-name",
                    f"function '{name}' has {word_count} words (max {max_func_words})",
                )
            )
        if len(name) > max_func_chars:
            issues.append(
                format_issue(
                    path,
                    line,
                    "func-name",
                    f"function '{name}' has {len(name)} characters (max {max_func_chars})",
                )
            )
    return issues


def is_script_path(path):
    """return true when a normalized path is a hand-authored script, hook, or meson.build."""
    pure = pathlib.PurePosixPath(path)
    if pure.suffix in SCRIPT_SUFFIXES or pure.name == "meson.build":
        return True
    return len(pure.parts) >= 3 and pure.parts[0] == "tools" and pure.parts[1] == "git-hooks"


def check_script_header(path, raw_bytes):
    """validate script metadata header format and chronological ISO dates."""
    match = SCRIPT_HEADER.match(raw_bytes)
    if match is None or not match.group(1).strip():
        return [format_issue(path, 1, "header", "missing or malformed script header")]
    created = valid_date(match.group(2))
    modified = valid_date(match.group(3))
    if created is None or modified is None:
        return [format_issue(path, 1, "header", "invalid date in script header")]
    if modified < created:
        return [
            format_issue(
                path,
                1,
                "header",
                "script header chronology has modified before created",
            )
        ]
    return []


def check_trailing_space(path, text):
    """Reject trailing spaces or tabs on any line."""
    issues = []
    for index, line in enumerate(text.splitlines(), start=1):
        if line.endswith((" ", "\t")):
            issues.append(
                format_issue(
                    path,
                    index,
                    "trailing-space",
                    "line has trailing whitespace",
                )
            )
    return issues


def consume_ruby_heredocs(text, index, masked_chars, pending_heredocs):
    """Blank queued heredoc body lines and terminator lines starting after a newline."""
    length = len(text)
    while pending_heredocs and index < length:
        tag, allow_indent = pending_heredocs.pop(0)
        while index < length:
            line_end = text.find("\n", index)
            if line_end == -1:
                line = text[index:]
                blank_span(masked_chars, index, length)
                index = length
                break
            line = text[index:line_end]
            blank_span(masked_chars, index, line_end)
            index = line_end + 1
            stripped = line.rstrip("\r")
            matched = stripped.lstrip(" \t") == tag if allow_indent else stripped == tag
            if matched:
                break
    return index


def skip_ruby_single_quote(text, index, masked_chars):
    """Blank a single-quoted Ruby string literal and return the next index."""
    length = len(text)
    start = index
    index += 1
    while index < length:
        char = text[index]
        if char == "\\":
            index += 2
            continue
        index += 1
        if char == "'":
            break
    end = min(index, length)
    blank_span(masked_chars, start, end)
    return end


def skip_ruby_double_quote(text, index, masked_chars, double_quotes, pending_heredocs):
    """Blank a double-quoted Ruby string literal and record its interpolation/escape flags."""
    length = len(text)
    start = index
    index += 1
    has_interp = False
    has_escape = False
    has_single_quote = False
    while index < length:
        char = text[index]
        if char == "\\":
            has_escape = True
            index += 2
            continue
        if char == "'":
            has_single_quote = True
            index += 1
            continue
        if char == "#" and index + 1 < length and text[index + 1] == "{":
            has_interp = True
            index = scan_ruby_segment(
                text, index + 2, masked_chars, double_quotes, pending_heredocs, True
            )
            continue
        if char == '"':
            end = index + 1
            blank_span(masked_chars, start, end)
            double_quotes.append((start, has_interp, has_escape, has_single_quote))
            return end
        index += 1
    blank_span(masked_chars, start, length)
    return length


def skip_ruby_backtick(text, index, masked_chars, double_quotes, pending_heredocs):
    """Blank a backtick-quoted Ruby command literal and scan any interpolations."""
    length = len(text)
    start = index
    index += 1
    while index < length:
        char = text[index]
        if char == "\\":
            index += 2
            continue
        if char == "#" and index + 1 < length and text[index + 1] == "{":
            index = scan_ruby_segment(
                text, index + 2, masked_chars, double_quotes, pending_heredocs, True
            )
            continue
        if char == "`":
            end = index + 1
            blank_span(masked_chars, start, end)
            return end
        index += 1
    blank_span(masked_chars, start, length)
    return length


def skip_ruby_percent(text, index, masked_chars, double_quotes, pending_heredocs):
    """Blank a Ruby percent literal when index begins one, otherwise return None."""
    length = len(text)
    if index + 1 >= length:
        return None
    nxt = text[index + 1]
    if (
        nxt in RUBY_PERCENT_TAG
        and index + 2 < length
        and not text[index + 2].isalnum()
        and text[index + 2] != "_"
        and not text[index + 2].isspace()
    ):
        interpolates = nxt in "WQrIx"
        open_char = text[index + 2]
        cursor = index + 3
    elif (
        nxt in RUBY_PERCENT_PAIRS
        and (index == 0 or not (text[index - 1].isalnum() or text[index - 1] in "_)]}"))
    ):
        interpolates = True
        open_char = nxt
        cursor = index + 2
    else:
        return None
    close_char = RUBY_PERCENT_PAIRS.get(open_char, open_char)
    paired = open_char != close_char
    depth = 1
    while cursor < length:
        char = text[cursor]
        if char == "\\":
            cursor += 2
            continue
        if interpolates and char == "#" and cursor + 1 < length and text[cursor + 1] == "{":
            cursor = scan_ruby_segment(
                text, cursor + 2, masked_chars, double_quotes, pending_heredocs, True
            )
            continue
        if paired and char == open_char:
            depth += 1
        elif char == close_char:
            depth -= 1
            if depth == 0:
                end = cursor + 1
                blank_span(masked_chars, index, end)
                return end
        cursor += 1
    blank_span(masked_chars, index, length)
    return length


def skip_ruby_regex(text, index, masked_chars, double_quotes, pending_heredocs):
    """Blank a Ruby regex literal and trailing flags and return the next index."""
    length = len(text)
    start = index
    index += 1
    in_class = False
    while index < length:
        char = text[index]
        if char == "\\":
            index += 2
            continue
        if char == "[":
            in_class = True
            index += 1
            continue
        if char == "]":
            in_class = False
            index += 1
            continue
        if char == "#" and not in_class and index + 1 < length and text[index + 1] == "{":
            index = scan_ruby_segment(
                text, index + 2, masked_chars, double_quotes, pending_heredocs, True
            )
            continue
        if char == "/" and not in_class:
            index += 1
            while index < length and text[index] in "imxouesn":
                index += 1
            blank_span(masked_chars, start, index)
            return index
        index += 1
    blank_span(masked_chars, start, length)
    return length


def is_ruby_regex_start(text, index, expect_value):
    """Return true when a slash at index begins a Ruby regex literal."""
    if expect_value:
        return True
    if index + 1 >= len(text):
        return False
    prev_char = text[index - 1] if index > 0 else "\n"
    next_char = text[index + 1]
    return prev_char in (" ", "\t") and next_char not in (" ", "\t", "\r", "\n", "=")


def try_ruby_heredoc(text, index, pending_heredocs):
    """Queue a Ruby heredoc terminator if index starts a heredoc opener."""
    if index > 0 and (text[index - 1].isalnum() or text[index - 1] in "_)]}"):
        return None
    match = RUBY_HEREDOC_OPENER.match(text, index)
    if match is None:
        return None
    allow_indent = match.group(1) in ("-", "~")
    tag = match.group(2) or match.group(3) or match.group(4) or match.group(5)
    if tag is None:
        return None
    pending_heredocs.append((tag, allow_indent))
    return match.end()


def scan_ruby_segment(text, index, masked_chars, double_quotes, pending_heredocs, stop_brace):
    """Scan Ruby source text, blanking comments and literals while collecting double quotes."""
    length = len(text)
    brace_depth = 0
    expect_value = True
    at_line_start = index == 0
    while index < length:
        char = text[index]
        if at_line_start and text.startswith("=begin", index):
            after_begin = index + 6
            if after_begin >= length or text[after_begin] in (" ", "\t", "\r", "\n"):
                start = index
                while index < length:
                    line_end = text.find("\n", index)
                    next_pos = length if line_end == -1 else line_end + 1
                    if text.startswith("=end", index):
                        end_after = index + 4
                        if end_after >= length or text[end_after] in (" ", "\t", "\r", "\n"):
                            blank_span(masked_chars, start, next_pos)
                            index = next_pos
                            break
                    index = next_pos
                else:
                    blank_span(masked_chars, start, length)
                at_line_start = True
                continue
        if char == "\n":
            index += 1
            at_line_start = True
            expect_value = True
            if not stop_brace and pending_heredocs:
                index = consume_ruby_heredocs(text, index, masked_chars, pending_heredocs)
            continue
        if char in (" ", "\t", "\r"):
            index += 1
            continue
        at_line_start = False
        if char == "#":
            start = index
            line_end = text.find("\n", index)
            end = length if line_end == -1 else line_end
            blank_span(masked_chars, start, end)
            index = end
            continue
        if char == "'":
            index = skip_ruby_single_quote(text, index, masked_chars)
            expect_value = False
            continue
        if char == '"':
            index = skip_ruby_double_quote(
                text, index, masked_chars, double_quotes, pending_heredocs
            )
            expect_value = False
            continue
        if char == "`":
            index = skip_ruby_backtick(
                text, index, masked_chars, double_quotes, pending_heredocs
            )
            expect_value = False
            continue
        if char == "?" and expect_value and index + 1 < length and not text[index + 1].isspace():
            step = 3 if text[index + 1] == "\\" else 2
            end = min(length, index + step)
            blank_span(masked_chars, index, end)
            index = end
            expect_value = False
            continue
        if char == "<" and index + 1 < length and text[index + 1] == "<":
            heredoc_end = try_ruby_heredoc(text, index, pending_heredocs)
            if heredoc_end is not None:
                index = heredoc_end
                expect_value = False
                continue
        if char == "%":
            percent_end = skip_ruby_percent(
                text, index, masked_chars, double_quotes, pending_heredocs
            )
            if percent_end is not None:
                index = percent_end
                expect_value = False
                continue
        if char == "/" and is_ruby_regex_start(text, index, expect_value):
            index = skip_ruby_regex(
                text, index, masked_chars, double_quotes, pending_heredocs
            )
            expect_value = False
            continue
        if char == "{":
            if stop_brace:
                brace_depth += 1
            index += 1
            expect_value = True
            continue
        if char == "}":
            if stop_brace:
                if brace_depth == 0:
                    return index + 1
                brace_depth -= 1
            index += 1
            expect_value = False
            continue
        if char.isalpha() or char == "_":
            start = index
            index += 1
            while index < length and (text[index].isalnum() or text[index] == "_"):
                index += 1
            word = text[start:index]
            if index < length and text[index] in ("?", "!"):
                index += 1
            expect_value = word in RUBY_VALUE_STARTER_KEYWORDS
            continue
        if char.isdigit():
            index += 1
            while index < length and (text[index].isalnum() or text[index] in "_."):
                index += 1
            expect_value = False
            continue
        two = text[index:index + 2]
        if two in ("::", "=>", "&&", "||", "==", "!=", "<=", ">=", "=~", "!~", "<<", ">>"):
            index += 2
            expect_value = two in RUBY_VALUE_STARTER_TOKENS
            continue
        index += 1
        expect_value = char in RUBY_VALUE_STARTER_TOKENS
    return index


def scan_ruby(text):
    """Return masked Ruby code text and collected double-quoted string descriptors."""
    masked_chars = list(text)
    double_quotes = []
    pending_heredocs = []
    scan_ruby_segment(text, 0, masked_chars, double_quotes, pending_heredocs, False)
    return "".join(masked_chars), double_quotes


def parse_ruby_def(masked, tokens, def_index):
    """Parse receiver, base name, offset, and optional param span for a Ruby def token."""
    count = len(tokens)
    cursor = def_index + 1
    if cursor >= count:
        return None
    name_tok, name_start, name_end = tokens[cursor]
    if not (name_tok[0].isalpha() or name_tok[0] == "_"):
        return None
    cursor += 1
    if cursor + 1 < count and tokens[cursor][0] == ".":
        next_tok, next_start, next_end = tokens[cursor + 1]
        if next_tok[0].isalpha() or next_tok[0] == "_":
            name_tok, name_start, name_end = next_tok, next_start, next_end
            cursor += 2
    if cursor < count and tokens[cursor][0] == "=" and tokens[cursor][1] == name_end:
        cursor += 1
    base_name = name_tok.rstrip("?!=")
    params_span = None
    if cursor < count and tokens[cursor][0] == "(":
        open_paren = tokens[cursor][1]
        close_paren = find_matching(masked, open_paren, "(", ")")
        if close_paren != -1:
            params_span = (open_paren + 1, close_paren)
    return {
        "name": base_name,
        "name_offset": name_start,
        "params_span": params_span,
    }


def find_ruby_methods(text, masked, offsets):
    """Collect Ruby method definitions and matched end lines using block-depth tracking.

    Literals are blank in the masked text, so the original text tells whether one sits
    before a keyword such as unless, which makes that keyword a modifier.
    """
    tokens = [(match.group(0), match.start(), match.end()) for match in RUBY_TOKEN.finditer(masked)]
    methods = []
    stack = []
    prev_tok = None
    prev_on_line = None
    prev_end = 0
    optional_do_line = -1
    count = len(tokens)
    for index, (tok, start, end) in enumerate(tokens):
        gap = text[prev_end:start].rpartition("\n")[2]
        prev_end = end
        if gap.strip():
            prev_on_line = "literal"
        if tok == "\n":
            prev_tok = tok
            prev_on_line = None
            optional_do_line = -1
            continue
        if tok == ";":
            prev_tok = tok
            prev_on_line = tok
            optional_do_line = -1
            continue
        next_tok = tokens[index + 1][0] if index + 1 < count else None
        is_member_or_key = prev_tok in (".", "::", ":") or next_tok == ":"
        line = line_number(offsets, start)
        if not is_member_or_key and tok == "def":
            parsed = parse_ruby_def(masked, tokens, index)
            if parsed is not None:
                parsed["def_line"] = line
                parsed["end_line"] = None
                methods.append(parsed)
                stack.append(("def", parsed))
            else:
                stack.append(("def", None))
        elif not is_member_or_key and tok == "do":
            if optional_do_line == line:
                optional_do_line = -1
            else:
                stack.append(("do", None))
        elif not is_member_or_key and tok in RUBY_BLOCK_OPEN_ALWAYS:
            stack.append((tok, None))
        elif not is_member_or_key and tok in RUBY_BLOCK_OPEN_SOL:
            if prev_on_line is None or prev_on_line in RUBY_SOL_CHARS or prev_on_line in RUBY_SOL_PRECEDERS:
                stack.append((tok, None))
                if tok in ("while", "until", "for"):
                    optional_do_line = line
        elif not is_member_or_key and tok == "end":
            if stack:
                kind, method = stack.pop()
                if kind == "def" and method is not None:
                    method["end_line"] = line
        prev_tok = tok
        prev_on_line = tok
    return methods


def ruby_header_line_count(raw_bytes):
    """Return the number of lines occupied by a valid script metadata header."""
    match = SCRIPT_HEADER.match(raw_bytes)
    if match is None:
        return 0
    header_text = match.group(0).decode("utf-8", errors="replace")
    return len(header_text.splitlines())


def check_ruby_docs(path, raw_bytes, text, methods):
    """Require a lowercase hash comment block immediately above every Ruby def."""
    raw_lines = text.splitlines()
    header_lines = ruby_header_line_count(raw_bytes)
    issues = []
    for method in methods:
        def_line = method["def_line"]
        cursor = def_line - 1
        comment_lines = []
        while cursor > header_lines:
            stripped = raw_lines[cursor - 1].lstrip()
            if not stripped.startswith("#"):
                break
            comment_lines.append((cursor, stripped[1:].rstrip()))
            cursor -= 1
        if not comment_lines:
            issues.append(
                format_issue(
                    path,
                    def_line,
                    "doc-block",
                    f"missing '# ...' doc comment for method '{method['name']}'",
                )
            )
            continue
        comment_lines.reverse()
        previous_blank = True
        for comment_line, prose in comment_lines:
            text_body = prose.strip()
            if not text_body:
                previous_blank = True
                continue
            if previous_blank:
                offending = check_prose_start(text_body)
                if offending is not None:
                    issues.append(
                        format_issue(
                            path,
                            comment_line,
                            "doc-block",
                            f"doc comment prose must start lowercase (found '{offending}')",
                        )
                    )
                    break
            previous_blank = False
    return issues


def check_ruby_func_names(path, methods, max_func_words, max_func_chars):
    """Reject Ruby method names exceeding word or character limits."""
    issues = []
    for method in methods:
        name = method["name"]
        line = method["def_line"]
        word_count = len([word for word in name.split("_") if word])
        if word_count > max_func_words:
            issues.append(
                format_issue(
                    path,
                    line,
                    "func-name",
                    f"method '{name}' has {word_count} words (max {max_func_words})",
                )
            )
        if len(name) > max_func_chars:
            issues.append(
                format_issue(
                    path,
                    line,
                    "func-name",
                    f"method '{name}' has {len(name)} characters (max {max_func_chars})",
                )
            )
    return issues


def check_ruby_func_length(path, methods):
    """Reject Ruby methods whose body exceeds RUBY_MAX_FUNC_LINES lines."""
    issues = []
    for method in methods:
        end_line = method["end_line"]
        if end_line is None:
            continue
        body_lines = max(0, end_line - method["def_line"] - 1)
        if body_lines > RUBY_MAX_FUNC_LINES:
            issues.append(
                format_issue(
                    path,
                    method["def_line"],
                    "func-length",
                    f"method '{method['name']}' has {body_lines} body lines (max {RUBY_MAX_FUNC_LINES})",
                )
            )
    return issues


def extract_ruby_param(segment, base_offset):
    """Extract parameter identifier and offset from a single Ruby parameter segment."""
    leading = len(segment) - len(segment.lstrip())
    stripped = segment.strip()
    if not stripped or stripped in ("*", "**", "..."):
        return None
    offset = base_offset + leading
    if stripped.startswith("**"):
        stripped = stripped[2:].lstrip()
        offset = base_offset + segment.find(stripped, leading)
    elif stripped.startswith(("*", "&")):
        stripped = stripped[1:].lstrip()
        offset = base_offset + segment.find(stripped, leading)
    if not stripped:
        return None
    match = RUBY_IDENT.match(stripped)
    if match is None:
        return None
    name = match.group(0)
    tail = stripped[match.end():].lstrip()
    if tail and tail[0] not in ("=", ":"):
        return None
    return name, offset


def check_ruby_params(path, masked, methods, offsets):
    """Reject banned abbreviated and single-letter Ruby method parameter names."""
    issues = []
    for method in methods:
        span = method["params_span"]
        if span is None:
            continue
        params_text = masked[span[0]:span[1]]
        for segment, rel_offset in split_params(params_text):
            extracted = extract_ruby_param(segment, span[0] + rel_offset)
            if extracted is None:
                continue
            name, abs_offset = extracted
            if banned_param(name):
                line = line_number(offsets, abs_offset)
                issues.append(
                    format_issue(
                        path,
                        line,
                        "param-name",
                        f"banned parameter name '{name}' in '{method['name']}'",
                    )
                )
    return issues


def check_ruby_quotes(path, double_quotes, offsets):
    """Reject double-quoted plain Ruby strings lacking interpolation, escapes, or single quotes."""
    issues = []
    for start, has_interp, has_escape, has_single_quote in double_quotes:
        if has_interp or has_escape or has_single_quote:
            continue
        line = line_number(offsets, start)
        issues.append(
            format_issue(
                path,
                line,
                "ruby-quotes",
                "use single quotes for plain string literal without interpolation or escapes",
            )
        )
    return issues


def check_ruby_file(path, raw_bytes, text, func_name_limits, max_line_len):
    """Run all Ruby style convention checks on one .rb file."""
    offsets = line_offsets(text)
    masked, double_quotes = scan_ruby(text)
    methods = find_ruby_methods(text, masked, offsets)
    max_func_words, max_func_chars = func_name_limits
    issues = []
    issues.extend(check_line_length(path, text, max_line_len))
    issues.extend(check_trailing_space(path, text))
    issues.extend(check_ruby_docs(path, raw_bytes, text, methods))
    issues.extend(check_ruby_func_names(path, methods, max_func_words, max_func_chars))
    issues.extend(check_ruby_func_length(path, methods))
    issues.extend(check_ruby_params(path, masked, methods, offsets))
    issues.extend(check_ruby_quotes(path, double_quotes, offsets))
    return issues


def check_script_file(root, path, func_name_limits=(4, 28), max_line_len=100):
    """validate header metadata, em-dash absence, and Ruby rules on a script, hook, or build file."""
    full_path = root / path
    try:
        raw_bytes = full_path.read_bytes()
    except OSError as error:
        raise CheckError(f"cannot read {path}: {error}") from error
    text = raw_bytes.decode("utf-8", errors="replace")
    issues = []
    issues.extend(check_script_header(path, raw_bytes))
    issues.extend(check_emdash(path, text))
    if path.endswith(".rb"):
        issues.extend(check_ruby_file(path, raw_bytes, text, func_name_limits, max_line_len))
    return issues


def check_emdash_file(root, path):
    """check a repository file for U+2014 em-dashes, skipping binary or non-utf8 files."""
    full_path = root / path
    try:
        raw_bytes = full_path.read_bytes()
    except OSError as error:
        raise CheckError(f"cannot read {path}: {error}") from error
    if b"\x00" in raw_bytes:
        return []
    try:
        text = raw_bytes.decode("utf-8")
    except UnicodeDecodeError:
        return []
    return check_emdash(path, text)


def source_module(path):
    """Return the Novus module name for a repository-relative path under src."""
    parts = pathlib.PurePosixPath(path).parts
    if len(parts) < 2 or parts[0] != "src":
        return None
    if len(parts) == 2 and parts[1] == "main.c":
        return "main.c"
    return parts[1]


def resolve_include(path, include_text):
    """Resolve the target module and normalized path for a quoted include."""
    first = include_text.split("/", 1)[0]
    if first in ALLOWED_INCLUDES:
        return first, posixpath.normpath(include_text)
    parent = posixpath.dirname(path)
    resolved = posixpath.normpath(posixpath.join(parent, include_text))
    if resolved.startswith("src/"):
        return source_module(resolved), resolved
    if "/" not in include_text:
        return source_module(path), resolved
    return None, resolved


def is_private_header(include_text, resolved):
    """Return true when an include path references a private or src-internal header."""
    return (
        include_text.endswith("_internal.h")
        or "/src/" in include_text
        or include_text.startswith("src/")
        or "/src/" in resolved
    )


def check_dag_file(root, path):
    """enforce module include boundaries and private header rules for one source file."""
    origin = source_module(path)
    if origin is None:
        return []
    try:
        text = (root / path).read_bytes().decode("utf-8", errors="replace")
    except OSError as error:
        raise CheckError(f"cannot read {path}: {error}") from error
    no_comments, _, _ = scan_source(text)
    offsets = line_offsets(text)
    issues = []
    for match in INCLUDE_DIRECTIVE.finditer(no_comments):
        include_text = match.group(1)
        target, resolved = resolve_include(path, include_text)
        if target is None or target == origin:
            continue
        line = line_number(offsets, match.start())
        if is_private_header(include_text, resolved):
            issues.append(
                format_issue(
                    path,
                    line,
                    "dag",
                    f"cross-module include of private header '{include_text}'",
                )
            )
        allowed = ALLOWED_INCLUDES.get(origin)
        if allowed is not None and target in ALLOWED_INCLUDES and target not in allowed:
            issues.append(
                format_issue(
                    path,
                    line,
                    "dag",
                    f"module '{origin}' may not include '{target}' ('{include_text}')",
                )
            )
    return issues


def run_file_task(task):
    """unpack and execute a single file convention check task."""
    return check_file(*task)


def run_dag_task(task):
    """unpack and execute a single file DAG check task."""
    return check_dag_file(*task)


def map_parallel(worker, tasks):
    """execute worker across tasks concurrently when batch size warrants processes."""
    if len(tasks) < 32:
        return [worker(task) for task in tasks]
    workers = max(1, os.cpu_count() or 4)
    try:
        with concurrent.futures.ProcessPoolExecutor(max_workers=workers) as executor:
            return list(executor.map(worker, tasks))
    except (OSError, PermissionError):
        return [worker(task) for task in tasks]


def check_dag(root, excluded, filter_paths):
    """Enforce module include boundaries and block cross-module private headers."""
    sources = collect_sources(root, excluded)
    targets = [path for path in sources if filter_paths is None or path in filter_paths]
    dag_tasks = [(root, path) for path in targets]
    issues = []
    for file_issues in map_parallel(run_dag_task, dag_tasks):
        issues.extend(file_issues)
    return issues


def build_parser():
    """Construct the command-line argument parser."""
    parser = argparse.ArgumentParser(
        prog="check_conventions.py",
        description="check Novus C23 source conventions and module DAG rules",
    )
    parser.add_argument("--paths", nargs="+", help="specific C source or header files")
    parser.add_argument(
        "--script-paths",
        nargs="+",
        help="specific script, hook, or meson.build files to validate",
    )
    parser.add_argument(
        "--check-emdash",
        nargs="+",
        help="specific repository-relative files to scan for U+2014 em-dashes",
    )
    parser.add_argument(
        "--all", action="store_true", help="check hand-authored C and headers under src and tests"
    )
    parser.add_argument(
        "--check-dag",
        action="store_true",
        help="enforce module DAG and private header boundaries",
    )
    parser.add_argument(
        "--no-strict-names",
        action="store_true",
        help="disable banned parameter name and function name checks",
    )
    parser.add_argument(
        "--max-func-words",
        type=int,
        default=4,
        help="maximum underscore-separated words in a function name (default: 4)",
    )
    parser.add_argument(
        "--max-func-chars",
        type=int,
        default=28,
        help="maximum characters in a function name (default: 28)",
    )
    parser.add_argument(
        "--max-line-len",
        type=int,
        default=100,
        help="maximum characters allowed per line (default: 100)",
    )
    parser.add_argument(
        "--max-nesting",
        type=int,
        default=4,
        help="maximum inner brace nesting depth in a function body (default: 4)",
    )
    parser.add_argument(
        "--max-func-lines",
        type=int,
        default=65,
        help="maximum body lines between opening and closing braces (default: 65)",
    )
    parser.add_argument(
        "--max-params",
        type=int,
        default=5,
        help="maximum parameters allowed in a function definition (default: 5)",
    )
    parser.add_argument(
        "--no-density",
        action="store_true",
        help="disable function length, parameter count, nesting depth, ternary, and complex condition checks",
    )
    return parser


def main(arguments):
    """Run requested convention and DAG checks and return a shell exit status."""
    parser = build_parser()
    try:
        options = parser.parse_args(arguments)
    except SystemExit as exit_signal:
        return exit_signal.code if isinstance(exit_signal.code, int) else 2
    if (
        not options.paths
        and not options.script_paths
        and not options.check_emdash
        and not options.all
        and not options.check_dag
    ):
        print(
            "conventions: specify --paths, --script-paths, --check-emdash, --all, or --check-dag",
            file=sys.stderr,
        )
        return 2
    if options.max_func_lines < 1 or options.max_params < 0:
        print("conventions: density limits must be positive lines and non-negative params", file=sys.stderr)
        return 2
    if (
        options.max_func_words < 1
        or options.max_func_chars < 1
        or options.max_line_len < 1
        or options.max_nesting < 1
    ):
        print(
            "conventions: func-word, func-char, line-len, and nesting limits must be positive",
            file=sys.stderr,
        )
        return 2
    try:
        root = find_root()
        excluded = load_excluded(root)
        strict_names = not options.no_strict_names
        density_limits = (
            None if options.no_density else (options.max_func_lines, options.max_params)
        )
        func_name_limits = (options.max_func_words, options.max_func_chars)
        selected = []
        if options.all:
            selected.extend(collect_sources(root, excluded, ("src", "tests")))
        if options.paths:
            for raw_path in options.paths:
                normalized = normalize_path(root, raw_path)
                if normalized in excluded or not normalized.endswith(SOURCE_SUFFIXES):
                    continue
                if normalized not in selected:
                    selected.append(normalized)
        selected_scripts = []
        if options.script_paths:
            for raw_path in options.script_paths:
                normalized = normalize_path(root, raw_path)
                if normalized in excluded or not is_script_path(normalized):
                    continue
                if normalized not in selected_scripts:
                    selected_scripts.append(normalized)
        checked_emdash = set(selected) | set(selected_scripts)
        selected_emdash = []
        if options.check_emdash:
            for raw_path in options.check_emdash:
                normalized = normalize_path(root, raw_path)
                if normalized in checked_emdash:
                    continue
                checked_emdash.add(normalized)
                selected_emdash.append(normalized)
        issues = []
        file_tasks = [
            (
                root,
                path,
                strict_names,
                density_limits,
                func_name_limits,
                options.max_line_len,
                options.max_nesting,
            )
            for path in selected
        ]
        for file_issues in map_parallel(run_file_task, file_tasks):
            issues.extend(file_issues)
        for path in selected_scripts:
            issues.extend(check_script_file(root, path, func_name_limits, options.max_line_len))
        for path in selected_emdash:
            issues.extend(check_emdash_file(root, path))
        if options.check_dag:
            filter_paths = set(selected) if (options.paths and not options.all) else None
            issues.extend(check_dag(root, excluded, filter_paths))
    except CheckError as error:
        print(f"conventions: {error}", file=sys.stderr)
        return 2
    if issues:
        for issue in issues:
            print(issue, file=sys.stderr)
        return 1
    total_checked = len(selected) + len(selected_scripts) + len(selected_emdash)
    if options.check_dag and total_checked == 0:
        print("conventions: DAG check passed")
    else:
        print(f"conventions: checked {total_checked} file(s)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
