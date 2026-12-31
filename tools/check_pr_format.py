# author: Walter Linhares
# created: 2026-12-31
# modified: 2026-12-31

"""validate pull request metadata from a GitHub event payload."""

import argparse
import json
import os
import pathlib
import re
import sys

TITLE_PATTERN = re.compile(
    r"^(feat|fix|refactor|chore|style|test|ci|docs|perf|build)"
    r"(?:\([a-z0-9_-]+\))?: (.+)$"
)
SECTION_NAMES = ("Change", "Verification", "Compatibility", "Review checklist")
CHECKBOX_PATTERN = re.compile(r"^ {0,3}-[ \t]+\[([ xX])\][ \t]+(.+?)\s*$")
HEADING_PATTERN = re.compile(r"^##\s+(.+?)\s*#*\s*$")
FENCE_PATTERN = re.compile(r"^ {0,3}(`{3,}|~{3,})(.*)$")
PLACEHOLDER_PATTERN = re.compile(r"<[^>]+>|\[(?:describe|explain|add|enter)[^]]*\]", re.I)


def strip_comments(line, comment):
    """return visible markdown and whether a comment continues on the next line."""
    visible = []
    while line:
        if comment:
            _, delimiter, line = line.partition("-->")
            comment = not delimiter
        else:
            text, delimiter, line = line.partition("<!--")
            visible.append(text)
            comment = bool(delimiter)
    return "".join(visible), comment


def closes_fence(line, fence):
    """require the opening marker's kind and at least its width to close a block."""
    match = FENCE_PATTERN.match(line)
    if match is None:
        return False
    marker, trailing = match.groups()
    return marker.startswith(fence) and not trailing.strip()


def active_lines(body):
    """return visible structure, treating nonempty code blocks as content only."""
    lines = []
    comment = False
    fence = None
    has_code = False
    for line in body.splitlines():
        if fence is not None:
            if closes_fence(line, fence):
                if has_code:
                    lines.append("[fenced content]")
                fence = None
            elif line.strip():
                has_code = True
            continue
        visible, comment = strip_comments(line, comment)
        match = FENCE_PATTERN.match(visible)
        if match is not None:
            fence = match.group(1)
            has_code = False
        else:
            lines.append(visible)
    if fence is not None and has_code:
        lines.append("[fenced content]")
    return lines


def required_tasks(template_text):
    """read exact checklist task text from the trusted local template."""
    inside = False
    tasks = []
    for line in active_lines(template_text):
        heading = HEADING_PATTERN.match(line)
        if heading:
            if inside:
                break
            inside = heading.group(1) == "Review checklist"
            continue
        if inside:
            checkbox = CHECKBOX_PATTERN.match(line)
            if checkbox:
                tasks.append(checkbox.group(2))
    return tasks


def validate_title(title):
    """check the documented type, optional scope, and subject punctuation."""
    if not isinstance(title, str):
        return False
    match = TITLE_PATTERN.fullmatch(title)
    if match is None:
        return False
    description = match.group(2)
    return bool(description.strip()) and not title.rstrip().endswith(".") and "\u2014" not in title


def useful_content(lines):
    """reject empty and placeholder-only section content."""
    content = "\n".join(lines).strip()
    if not content:
        return False
    content = PLACEHOLDER_PATTERN.sub("", content)
    content = re.sub(r"(?im)^\s*(?:todo|tbd)\b[^\n]*$", "", content)
    return bool(content.strip())


def validate_body(body, tasks):
    """validate required sections and exact checked review acknowledgments."""
    lines = active_lines(body)
    sections = {}
    current = None
    for line in lines:
        heading = HEADING_PATTERN.match(line)
        if heading:
            current = heading.group(1)
            sections.setdefault(current, []).append([])
        elif current is not None:
            sections[current][-1].append(line)
    for name in SECTION_NAMES:
        if len(sections.get(name, [])) != 1:
            return False
        if not useful_content(sections[name][0]):
            return False
    checklist = sections["Review checklist"][0]
    found = {}
    for line in checklist:
        checkbox = CHECKBOX_PATTERN.match(line)
        if checkbox:
            found.setdefault(checkbox.group(2), []).append(checkbox.group(1))
    return all(found.get(task) == ["x"] or found.get(task) == ["X"] for task in tasks)


def read_event(event_path):
    """load and validate the GitHub pull request event shape."""
    try:
        payload = json.loads(event_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeError, json.JSONDecodeError):
        return None
    if not isinstance(payload, dict):
        return None
    request = payload.get("pull_request")
    if not isinstance(request, dict):
        return None
    author = request.get("user")
    if not isinstance(request.get("title"), str) or not isinstance(request.get("draft"), bool):
        return None
    if request.get("body") is not None and not isinstance(request.get("body"), str):
        return None
    if not isinstance(author, dict) or not isinstance(author.get("login"), str):
        return None
    if not isinstance(author.get("type"), str):
        return None
    return request, author


def validate_event(event_path, template_path):
    """return a safe status and message for one event and local template."""
    result = read_event(event_path)
    if result is None:
        return 2, "PR format: malformed GitHub pull request event"
    request, author = result
    if request["draft"]:
        return 0, "PR format: draft pull request is exempt"
    if author["login"] == "dependabot[bot]" and author["type"] == "Bot":
        return 0, "PR format: Dependabot pull request is exempt"
    try:
        template_text = template_path.read_text(encoding="utf-8")
    except (OSError, UnicodeError):
        return 2, "PR format: cannot read local pull request template"
    tasks = required_tasks(template_text)
    if not tasks or len(tasks) != len(set(tasks)):
        return 2, "PR format: template checklist contract is empty or duplicated"
    body = request.get("body") or ""
    failures = []
    if not validate_title(request["title"]):
        failures.append("title must use an allowed type, optional lowercase scope, and valid description")
    if not validate_body(body, tasks):
        failures.append("body must contain the required sections and checked review acknowledgments")
    if failures:
        return 1, "PR format: " + "; ".join(failures)
    return 0, "PR format: valid"


def main(argv=None):
    """run the format gate using the event path supplied by GitHub Actions."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--template", type=pathlib.Path,
                        default=pathlib.Path(__file__).parents[1] / ".github" / "pull_request_template.md")
    args = parser.parse_args(argv)
    raw_path = os.environ.get("GITHUB_EVENT_PATH")
    if not raw_path:
        print("PR format: GITHUB_EVENT_PATH is not set", file=sys.stderr)
        return 2
    code, message = validate_event(pathlib.Path(raw_path), args.template)
    stream = sys.stdout if code == 0 else sys.stderr
    print(message, file=stream)
    return code


if __name__ == "__main__":
    raise SystemExit(main())
