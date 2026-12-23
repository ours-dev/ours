#!/usr/bin/env python3
"""Generate API documents from the `///` comments of C++ headers.

    python3 scripts/gen_api_docs.py HEADER...
    python3 scripts/gen_api_docs.py --all-comments HEADER...

Each header's commented types and public functions go to
docs/api/<header path>.md. The script also checks the function comments you
changed (every one with --all-comments, or in an untracked header) against the
slots of modern-cpp-development/references/comments.md, and exits 1 if any is
out of them. The documents are written either way: a comment that predates the
slots is carried over as the prose it is.

The header is read as text, not compiled, so a declaration built by a macro is
not seen.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import textwrap
from dataclasses import dataclass, field
from pathlib import Path
from typing import Optional

from gitdiff import added_lines, git_env, has_head, repo_diff

OUTPUT = "docs/api"
SLOTS = ("Behavior", "Returns", "Pre", "Post")
LISTS = ("Returns", "Pre", "Post")
HEADINGS = {"Behavior": "Behavior", "Returns": "Returns", "Pre": "Preconditions",
            "Post": "Postconditions"}

LABEL = re.compile(r"^([A-Z][A-Za-z]*):(?:\s+|$)")
ANNOTATION = re.compile(r"\bTA_[A-Z_]+\b")
TYPE = re.compile(r"^(?:typedef\s+)?(class|struct|union|enum(?:\s+class|\s+struct)?)\s+(\w+(?:::\w+)*)")
NAMESPACE = re.compile(r"^(?:inline\s+)?namespace\b\s*([\w:]*)")
FUNCTION_NAME = re.compile(r"(operator\b.*|~?\w+(?:::~?\w+)*)\s*$")
RETURNS_STATUS = re.compile(r"->\s*(?:ours::|ustl::)?(?:Status|Result)\b")
NEVER = (
    (re.compile(r"[@\\](?:param|return|returns|brief|note|throws)\b"), "a Doxygen tag"),
    (re.compile(r"\b(?:now|no longer|refactored)\b", re.I), "history"),
    (re.compile(r"\b(?:efficient(?:ly)?|robust(?:ly)?|simply|probably|basically)\b", re.I),
     "praise or a guess"),
    (re.compile(r"\.agents/tasks|\bdecision D\d"), "a task file or decision number"),
)


@dataclass
class Item:
    """One commented declaration."""

    kind: str  # "function" or "type"
    name: str
    signature: str
    comment: list[str]
    first_line: int
    last_line: int
    annotations: list[str] = field(default_factory=list)


@dataclass
class Scope:
    kind: str  # "namespace", "class" or "block"
    name: str = ""
    access: str = "public"


def strip_comments(line: str, in_block: bool) -> tuple[str, bool]:
    """`line` without its comments, and whether a `/*` is still open."""
    out, i = [], 0
    while i < len(line):
        if in_block:
            end = line.find("*/", i)
            if end < 0:
                return "".join(out), True
            i, in_block = end + 2, False
        elif line.startswith("//", i):
            break
        elif line.startswith("/*", i):
            i, in_block = i + 2, True
        elif line[i] == '"':
            literal = re.compile(r'"(?:\\.|[^"\\])*"').match(line, i)
            end = literal.end() if literal else len(line)
            out.append(line[i:end])
            i = end
        else:
            out.append(line[i])
            i += 1
    return "".join(out), in_block


def closing(text: str, start: int, opening: str, close: str) -> int:
    """The index just past the bracket that closes the one at `start`."""
    depth = 0
    for i in range(start, len(text)):
        depth += (text[i] == opening) - (text[i] == close)
        if depth == 0:
            return i + 1
    return len(text)


def take_annotations(text: str) -> tuple[str, list[str]]:
    """`text` without its thread-safety annotations, and the annotations."""
    found = []
    while match := ANNOTATION.search(text):
        end = match.end()
        if text[end:].startswith("("):
            end = closing(text, end, "(", ")")
        found.append(text[match.start():end])
        text = text[:match.start()].rstrip(" ") + text[end:]
    return text, found


def bare(declaration: str) -> str:
    """A declaration on one line, without what may precede its first word."""
    text, _ = take_annotations(" ".join(declaration.split()))
    text = re.sub(r"\[\[.*?\]\]", "", text).strip()
    while match := re.match(r"template\s*<", text):
        text = text[closing(text, match.end() - 1, "<", ">"):].strip()
    return text


def open_scope(statement: str) -> Scope:
    text = bare(statement)
    if match := NAMESPACE.match(text):
        return Scope("namespace", match[1])
    if text.startswith('extern "'):
        return Scope("namespace")
    if (match := TYPE.match(text)) and not match[1].startswith("enum"):
        return Scope("class", match[2], "private" if match[1] == "class" else "public")
    return Scope("block")


def declaration_after(lines: list[str], start: int) -> str:
    """The declaration that starts on `lines[start]`, up to its `;` or body."""
    taken, depth, in_block = [], 0, False
    for line in lines[start:]:
        code, in_block = strip_comments(line, in_block)
        if not taken and (not code.strip() or code.lstrip().startswith("#")):
            break
        for i, char in enumerate(code):
            depth += (char in "([") - (char in ")]")
            if depth == 0 and char in ";{":
                taken.append(code[:i])
                return textwrap.dedent("\n".join(taken)).strip() + ("{" if char == "{" else ";")
        taken.append(code.rstrip())
    return ""


def classify(declaration: str, scopes: list[Scope], comment: list[str], first: int,
             last: int) -> Optional[Item]:
    if not declaration:
        return None
    has_body = declaration.endswith("{")
    signature, annotations = take_annotations(declaration[:-1].rstrip())
    signature = textwrap.dedent(signature.strip("\n")).strip()
    text = bare(signature)
    path = [scope.name for scope in scopes if scope.name]
    if match := TYPE.match(text):
        if not has_body:
            return None
        return Item("type", "::".join(path + [match[2]]), signature, comment, first, last)
    if text.startswith(("using ", "typedef ", "static_assert", "friend ")) or "(" not in text:
        return None
    head = text[:text.index("(")]
    if "=" in head and "operator" not in head:
        return None
    name = FUNCTION_NAME.search(head)
    if not name:
        return None
    if has_body:  # A constructor's initializer list is not part of its signature.
        signature = re.sub(r"(\)(?:\s*noexcept)?)\s*:(?!:).*", r"\1", signature, flags=re.S)
    return Item("function", "::".join(path + [name[1].strip()]), signature + ";", comment, first,
                last, annotations)


def parse(source: str) -> list[Item]:
    lines = source.split("\n")
    items: list[Item] = []
    scopes: list[Scope] = []
    statement, in_block, in_macro, index = "", False, False, 0
    while index < len(lines):
        stripped = lines[index].strip()
        if not in_block and stripped.startswith("///") and not stripped.startswith("///<"):
            end = index
            while end < len(lines) and lines[end].strip().startswith("///"):
                end += 1
            public = all(s.kind != "block" and s.access == "public" for s in scopes)
            comment = [re.sub(r"^\s*/// ?", "", line) for line in lines[index:end]]
            if public and not any("SPDX-" in line for line in comment):
                if item := classify(declaration_after(lines, end), scopes, comment, index + 1, end):
                    items.append(item)
            index = end
            continue
        if in_macro or (not in_block and stripped.startswith("#")):
            in_macro = stripped.endswith("\\")
            index += 1
            continue
        code, in_block = strip_comments(lines[index], in_block)
        if scopes and (label := re.match(r"\s*(public|private|protected)\s*:(?!:)", code)):
            scopes[-1].access, statement = label[1], ""
            code = code[label.end():]
        for char in re.sub(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])\'', '""', code):
            if char == "{":
                scopes.append(open_scope(statement))
                statement = ""
            elif char == "}":
                if scopes:
                    scopes.pop()
                statement = ""
            elif char == ";":
                statement = ""
            else:
                statement += char
        statement += " "
        index += 1
    return items


def paragraphs(comment: list[str]) -> list[list[str]]:
    found: list[list[str]] = [[]]
    for line in comment:
        if line.strip():
            found[-1].append(line)
        elif found[-1]:
            found.append([])
    return [p for p in found if p]


def sentences(text: str) -> int:
    text = re.sub(r"`[^`]*`|\be\.g\.|\bi\.e\.|\betc\.", "", text)
    return max(1, len(re.findall(r"[.!?](?=\s|$)", text.strip())))


def list_items(lines: list[str]) -> tuple[list[str], list[list[str]]]:
    """The lines before the first `- `, and the lines of each item."""
    lead: list[str] = []
    found: list[list[str]] = []
    for line in lines:
        if line.lstrip().startswith("- "):
            found.append([line.lstrip()[2:]])
        elif found:
            found[-1].append(line.strip())
        elif line.strip():
            lead.append(line.strip())
    return lead, found


def check(item: Item) -> list[str]:
    """What is wrong with a function's comment."""
    if item.kind != "function":
        return []
    problems: list[str] = []
    parts = paragraphs(item.comment)
    if not parts or LABEL.match(parts[0][0]):
        problems.append("there is no Summary")
    elif sentences(" ".join(parts[0])) > 1:
        problems.append("the Summary is one sentence")
    seen: list[int] = []
    for part in parts[1:]:
        label = LABEL.match(part[0])
        if not label:
            problems.append(f"a paragraph with no slot: '{part[0][:40]}'")
            continue
        slot = label[1]
        if slot not in SLOTS:
            problems.append(f"unknown slot '{slot}'")
            continue
        if seen and SLOTS.index(slot) <= seen[-1]:
            problems.append(f"'{slot}' is out of order: {', '.join(SLOTS)}, each once")
        seen.append(SLOTS.index(slot))
        rest = [part[0][label.end():]] + part[1:]
        if slot not in LISTS:
            if sentences(" ".join(rest)) > 4:
                problems.append("Behavior is at most 4 sentences")
            continue
        lead, found = list_items(rest)
        if lead or not found:
            problems.append(f"'{slot}:' stands alone on its line, followed by '- ' items")
        if any(len(lines) > 2 for lines in found):
            problems.append(f"{slot}: at most 2 lines an item")
        if slot != "Returns" and len(found) > 4:
            problems.append(f"{slot}: at most 4 items")
    if RETURNS_STATUS.search(item.signature) and SLOTS.index("Returns") not in seen:
        problems.append("it returns a Status or Result, so it needs 'Returns:'")
    text = "\n".join(item.comment)
    problems += [f"never written: {what}" for pattern, what in NEVER if pattern.search(text)]
    return problems


def escape(text: str) -> str:
    """Keeps `<T>` outside backticks from being read as an HTML tag."""
    pieces = text.split("`")
    pieces[::2] = [piece.replace("<", "&lt;") for piece in pieces[::2]]
    return "`".join(pieces)


def wrap(text: str, first: str = "", rest: str = "") -> str:
    return textwrap.fill(escape(text), 80, initial_indent=first, subsequent_indent=rest,
                         break_long_words=False, break_on_hyphens=False)


def block(lines: list[str]) -> list[str]:
    """A paragraph of a comment, and any list in it, as Markdown."""
    lead, found = list_items(lines)
    out = [wrap(" ".join(lead))] if lead else []
    if found:
        out.append("\n".join(wrap(" ".join(entry), "- ", "  ") for entry in found))
    return out


def render_item(item: Item) -> list[str]:
    parts = paragraphs(item.comment)
    out = [f"## {escape(item.name)}", f"```cpp\n{item.signature}\n```"]
    slots: dict[str, list[str]] = {}
    for number, part in enumerate(parts):
        label = LABEL.match(part[0])
        if label and label[1] in SLOTS:
            slots[label[1]] = [part[0][label.end():]] + part[1:]
        else:
            out += block(part) if number else [wrap(" ".join(part))]
    held = {"Pre": [], "Post": []}
    for annotation in item.annotations:
        if "NO_THREAD_SAFETY" not in annotation:
            slot = "Pre" if annotation.startswith(("TA_REQ", "TA_EXCL")) else "Post"
            held[slot].append(f"- `{annotation}`")
    for slot in SLOTS:
        body = block(slots[slot]) if slot in slots else []
        if held.get(slot):
            body = ["\n".join(held[slot])] + body
            if len(body) == 2 and body[1].startswith("- "):
                body = ["\n".join(body)]
        if body:
            out += [f"**{HEADINGS[slot]}**"] + body
    return out


def render(path: str, items: list[Item]) -> str:
    out = [f"# {path}",
           f"<!-- Generated by scripts/gen_api_docs.py. Do not edit.\n     From {path} -->"]
    for item in items:
        out += render_item(item)
    return "\n\n".join(out) + "\n"


def generate(root: Path, rel: str, changed: Optional[set[int]]) -> list[str]:
    """Writes the document of the header `rel`; returns what is wrong with the
    comments that have a line in `changed`, or with all of them when None."""
    items = parse((root / rel).read_text(encoding="utf-8"))
    document = root / OUTPUT / f"{rel}.md"
    if items:
        document.parent.mkdir(parents=True, exist_ok=True)
        document.write_text(render(rel, items), encoding="utf-8")
    elif document.is_file():
        document.unlink()
    return [f"{rel}:{item.first_line}: {item.name}: {problem}"
            for item in items
            if changed is None or changed.intersection(range(item.first_line, item.last_line + 1))
            for problem in check(item)]


def git(root: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["git", *args], cwd=root, capture_output=True, text=True, env=git_env())


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--all-comments", action="store_true",
                        help="check every comment, not only the changed ones")
    parser.add_argument("headers", nargs="+", type=Path)
    args = parser.parse_args(argv)
    top = git(Path.cwd(), "rev-parse", "--show-toplevel")
    if top.returncode:
        print("gen_api_docs: not in a git worktree", file=sys.stderr)
        return 2
    root = Path(top.stdout.strip()).resolve()
    diff = repo_diff(root) if has_head(root) else None
    problems: list[str] = []
    for header in args.headers:
        rel = header.resolve().relative_to(root).as_posix()
        tracked = git(root, "ls-files", "--error-unmatch", rel).returncode == 0
        whole = args.all_comments or diff is None or not tracked
        problems += generate(root, rel, None if whole else added_lines(diff, rel))
        print(f"gen_api_docs: {OUTPUT}/{rel}.md")
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
