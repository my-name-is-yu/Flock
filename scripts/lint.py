#!/usr/bin/env python3
"""Lints the lines this branch changes, so the codebase meets the rules as it is rewritten.

Runs clang-tidy (.clang-tidy), ESLint (eslint.config.mjs), tsc on // @ts-check scripts (web/jsconfig.json),
and the repository rules below. A finding counts when it lands on a changed line, or when it is about a
function whose lines include one. A function that already broke a size or complexity limit at the base may
be touched as long as it does not get bigger or more complex. Usage:

    scripts/lint.py [--base REF] [--build DIR] [--all]

--base defaults to the merge base with origin/main; --build is a CMake build with compile_commands.json
(defaults to build/dev); --all lints every line and prints counts, to measure progress.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CXX = (".cpp", ".hpp")
JS = (".js", ".mjs")
CODE_DIRS = ("src/", "include/", "app/", "t3/", "web/", "tests/")
MAX_FILE_LINES = 400
ALL = None  # marker: every line counts as changed
# Where lines were only deleted, per file: the new-side lines around each deletion. They touch the function they are in.
DELETIONS: dict[str, set[int]] = {}
# Rules about a whole function: a change anywhere in its body brings it under the rule.
# ESLint reports max-depth on the nested statement; it counts for the function around that statement.
FUNCTION_RULES = ("readability-function-", "complexity]", "max-lines-per-function]", "max-params]", "max-nested-callbacks]",
                  "max-depth]")
# Rules ESLint may report on an unchanged line of a function another line changed: they count when the file has more of them.
FILE_COUNT_RULES = ("consistent-return]",)

# Repository rules, checked on added lines. Each names the shape to use instead.
LINE_RULES = [
    (re.compile(r"\b\w*(kind|type|name|status|state|action|op)\w*\s*[!=]=\s*\"|\"\s*[!=]=\s*\w*(kind|type|name|status|state|action|op)\b", re.I),
     CXX, "lint: decoder",
     "compares a kind/type/name string; decode it once into an enum or std::variant and std::visit it"),
    (re.compile(r"\bcatch\s*\(\s*\.\.\.\s*\)"), CXX, "lint: catch-all",
     "catch (...) hides failures; catch the exception type you can handle"),
    (re.compile(r"\bJson\b"), (".hpp",), "lint: json-boundary",
     "Json in a header; pass a typed struct or std::variant and keep Json at the model/HTTP/T3/database boundary"),
]


@dataclass(frozen=True)
class Finding:
    path: str
    line: int
    message: str
    detail: str = field(default="", compare=False)  # notes that carry a function rule's measurements

    def __str__(self) -> str:
        return f"{self.path}:{self.line}: {self.message}"


def git(*args: str) -> str:
    return subprocess.run(["git", *args], cwd=ROOT, check=True, capture_output=True, text=True).stdout


def changed_lines(base: str, all_lines: bool) -> dict[str, set[int] | None]:
    files = [f for f in git("diff", "--name-only", "--diff-filter=ACMR", base).splitlines()]
    if all_lines:
        files = git("ls-files").splitlines()
    files = [f for f in files if f.startswith(CODE_DIRS) and f.endswith(CXX + JS) and "/vendor/" not in f
             and (ROOT / f).is_file()]
    if all_lines:
        return {f: ALL for f in files}
    result: dict[str, set[int] | None] = {}
    for f in files:
        lines: set[int] = set()
        for m in re.finditer(r"^@@ -\S+ \+(\d+)(?:,(\d+))? @@", git("diff", "-U0", base, "--", f), re.M):
            start, count = int(m.group(1)), int(m.group(2) or "1")
            lines.update(range(start, start + count))
            if count == 0:
                DELETIONS.setdefault(f, set()).update((start, start + 1))
        result[f] = lines
    return result


def scan_block(text: list[str], line: int) -> tuple[int, int]:
    """The line closing the first {...} block that opens at or after `line`, and the deepest nesting of statement blocks
    inside it (braces that open an initializer list do not count): the body of a reported function. Skips comments,
    strings, template literals and C++ raw strings."""
    source = "\n".join(text[line - 1:]) + "\n"
    depth = deepest = 0
    blocks: list[bool] = []  # per open brace: whether it opens a statement block
    initializer = False  # the open top-level brace initializes a constructor's member, before its body
    number, i, end = line, 0, None  # end: what closes the comment or literal being skipped
    while i < len(source):
        c = source[i]
        if c == "\n":
            number += 1
            if end in ("\n", '"', "'"):
                end = None  # a line comment ends, and a broken ordinary string literal does not run on
            i += 1
            continue
        if end:
            if source.startswith(end, i):
                i, end = i + len(end), None
            else:
                i += 2 if c == "\\" and end in "\"'`" else 1
            continue
        raw = re.match(r'R"([^(\s]{0,16})\(', source[i:i + 20]) if c == "R" and not (source[i - 1:i].isalnum() or source[i - 1:i] == "_") else None
        if raw:
            i, end = i + raw.end(), f'){raw.group(1)}"'
            continue
        two = source[i:i + 2]
        if two in ("//", "/*"):
            i, end = i + 2, "\n" if two == "//" else "*/"
            continue
        if c == "/" and re.search(r"(^|[(,=:\[!&|?{};]|\breturn)\s*$", source[max(0, i - 20):i]):
            regex = re.match(r"/(?:\\.|\[(?:\\.|[^\]\\\n])*\]|[^/\\\n\[])+/", source[i:])  # a JavaScript regular expression literal
            if regex:
                i += regex.end()
                continue
        if c == "'" and re.match(r"[0-9A-Fa-f]'[0-9A-Fa-f]", source[i - 1:i + 2]) and re.search(r"\b0?[xXbB]?[0-9A-Fa-f']+$", source[:i]):
            pass  # a C++ digit separator, as in 1'000
        elif c in "\"'`":
            end = c
        elif c == "{":
            # A member initializer (": n{") or a default argument ("= {}") at the top level is not the body.
            initializer = initializer or (depth == 0 and bool(re.search(r"[:,]\s*[\w:<>]+\s*$|[=(,]\s*$", source[max(0, i - 80):i])))
            depth += 1
            before = re.search(r"([)\];{}]|\b(?:else|do|try|const|mutable|noexcept|override|final))\s*$", source[max(0, i - 40):i])
            body = depth == 1 and not initializer  # the function's own body
            blocks.append(body or bool(before) and (before.group(1) != "{" or not blocks or blocks[-1]))
            deepest = max(deepest, blocks.count(True))
        elif c == "}":
            depth -= 1
            if blocks:
                blocks.pop()
            if depth < 0:
                return line, 0  # the reported line was not followed by its own block
            if depth == 0 and initializer:
                initializer = deepest = 0
            elif depth == 0:
                return number, deepest
        i += 1
    return line, 0


def block_end(path: str, line: int) -> int:
    return scan_block((ROOT / path).read_text(encoding="utf-8").splitlines(), line)[0]


def touches(lines: set[int] | None, first: int, last: int) -> bool:
    return lines is ALL or any(first <= n <= last for n in lines)


def touches_function(path: str, lines: set[int] | None, first: int, last: int) -> bool:
    return touches(lines, first, last) or touches(DELETIONS.get(path, set()), first, last)


def line_rules(changed: dict[str, set[int] | None]) -> list[Finding]:
    found = []
    for path, lines in changed.items():
        text = (ROOT / path).read_text(encoding="utf-8").splitlines()
        for number, line in enumerate(text, 1):
            if not touches(lines, number, number):
                continue
            for pattern, suffixes, allow, message in LINE_RULES:
                if path.endswith(suffixes) and pattern.search(line) and allow not in line:
                    found.append(Finding(path, number, f"{message} (or mark the line `// {allow}: why`)"))
        if path.endswith(JS) and path.startswith("web/assets/") and lines is not ALL and lines and not text[:1] == ["// @ts-check"]:
            if not git("ls-tree", BASE, "--", path).strip():
                found.append(Finding(path, 1, "new Web scripts start with `// @ts-check`"))
        if len(text) > MAX_FILE_LINES and lines is not ALL and lines:
            before = git("show", f"{BASE}:{path}").count("\n") if git("ls-tree", BASE, "--", path).strip() else 0
            if len(text) > before:
                found.append(Finding(path, 1, f"{len(text)} lines (was {before}); files over {MAX_FILE_LINES} lines may only shrink"))
    return found


def require(tool: str, hint: str) -> str:
    path = shutil.which(tool)
    if not path:
        sys.exit(f"lint: {tool} not found; {hint}")
    return path


def translation_units(changed: dict[str, set[int] | None], build: Path) -> list[str]:
    db = build / "compile_commands.json"
    if not db.is_file():
        sys.exit(f"lint: {db} not found; configure with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON (the dev preset does) or pass --build")
    sources = {str(Path(e["file"]).resolve()) for e in json.loads(db.read_text())}
    missing = [f for f in changed if f.endswith(".cpp") and str(ROOT / f) not in sources]
    if missing:
        sys.exit(f"lint: {', '.join(missing)} not in {db}; enable the target that builds it (live tests: -DFLOCK_LIVE_TESTS=ON)")
    units = {str(ROOT / f) for f in changed if f.endswith(".cpp")}
    files = [ROOT / f for f in git("ls-files").splitlines() if f.endswith(CXX) and (ROOT / f).is_file()]
    roots = [ROOT / d for d in ("include", "src", "app", "t3", "web", "tests", "")]

    def resolve(source: Path, name: str) -> set[Path]:
        return {p.resolve() for p in [source.parent / name, *(r / name for r in roots)] if p.is_file()}

    includes = {f: set().union(*(resolve(f, n) for n in re.findall(r'#include "([^"]+)"', f.read_text(errors="ignore"))))
                for f in files}
    for header in (f for f in changed if f.endswith(".hpp")):
        # Follow includes through other headers until a compiled source includes the header.
        pending, seen, user = [(ROOT / header).resolve()], set(), None
        while pending and not user:
            target = pending.pop(0)
            seen.add(target)
            users = sorted(f for f, included in includes.items() if target in included)
            user = next((str(f) for f in users if str(f) in sources), None)
            pending += [f.resolve() for f in users if f.suffix == ".hpp" and f.resolve() not in seen]
        if not user:
            sys.exit(f"lint: no compiled source includes {header}; clang-tidy cannot check it")
        units.add(user)
    return sorted(units)


DIAGNOSTIC = re.compile(r"^(/[^:]+):(\d+):\d+: (warning|error|note): (.*)$")


def clang_tidy(changed: dict[str, set[int] | None], build: Path) -> list[Finding]:
    if not any(f.endswith(CXX) for f in changed):
        return []
    tidy = require("clang-tidy", "install clang-tidy 18+ (LLVM)")
    units = translation_units(changed, build)

    def run(unit: str) -> str:
        r = subprocess.run([tidy, "-p", str(build), "--quiet", unit], capture_output=True, text=True)
        # Findings also fail the run; a failure without any finding means clang-tidy did not analyze the file.
        # A compiler error (no check name, or clang-diagnostic-error) means the file was not fully analyzed.
        compile_error = any((m := DIAGNOSTIC.match(line)) and m.group(3) == "error" and
                            (not re.search(r"\[[\w.-]+(,-warnings-as-errors)?\]$", m.group(4)) or "clang-diagnostic-error" in m.group(4))
                            for line in r.stdout.splitlines())
        if compile_error or r.returncode != 0 and not any(DIAGNOSTIC.match(line) for line in r.stdout.splitlines()):
            sys.exit(f"lint: clang-tidy could not analyze {unit}\n{r.stdout}{r.stderr}")
        return r.stdout

    found: set[Finding] = set()
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 2) as pool:
        for output in pool.map(run, units):
            group: list[tuple[str, int, str]] = []
            for line in output.splitlines() + ["/end:0:0: warning: end"]:
                m = DIAGNOSTIC.match(line)
                if not m:
                    continue
                path, number, level, message = m.group(1), int(m.group(2)), m.group(3), m.group(4)
                if level != "note" and group:
                    found.update(keep_group(group, changed))
                    group = []
                group.append((path, number, message))
    return sorted(found, key=lambda f: (f.path, f.line))


def keep_group(group: list[tuple[str, int, str]], changed: dict[str, set[int] | None]) -> list[Finding]:
    path, line, message = group[0]
    relative = os.path.relpath(path, ROOT)
    if relative not in changed:
        return []
    numbers = [n for p, n, _ in group if p == path]
    if any(rule in message for rule in FUNCTION_RULES):
        numbers.append(block_end(relative, line))
    touched = touches_function if any(rule in message for rule in FUNCTION_RULES) else lambda _, *rest: touches(*rest)
    keep = touched(relative, changed[relative], min(numbers), max(numbers))
    detail = " ".join(note for _, _, note in group[1:])
    return [Finding(relative, line, message.replace(",-warnings-as-errors", ""), detail)] if keep else []


def node_tool(tool: str, package: str) -> list[str]:
    path = shutil.which(tool)
    return [path] if path else [require("npx", "install Node.js 20+"), "--yes", "-p", package, tool]


def counted_lines(message: str) -> int:
    """The length ESLint's max-lines counted (without blank and comment lines), from its message."""
    return int(re.search(r"\((\d+)\)", message).group(1))


def grew(path: str, counted: int) -> bool:
    """Whether a Web script over max-lines is longer than at the base, counted the way ESLint counts."""
    if not git("ls-tree", BASE, "--", path).strip():
        return True
    before = [counted_lines(f.message) for f in base_findings(path) if f.message.endswith("[max-lines]")]
    return counted > (before[0] if before else 0)


def eslint(changed: dict[str, set[int] | None]) -> list[Finding]:
    files = [f for f in changed if f.endswith(JS) and f.startswith("web/assets/")]
    if not files:
        return []
    r = subprocess.run([*node_tool("eslint", "eslint@10"), "--format", "json", *files], cwd=ROOT, capture_output=True, text=True)
    if r.returncode not in (0, 1):
        sys.exit(f"lint: eslint failed\n{r.stderr}")
    # ESLint's own function ranges: with a zero line limit, max-lines-per-function spans every function.
    spans = subprocess.run([*node_tool("eslint", "eslint@10"), "--format", "json", "--rule", "max-lines-per-function: [error, {max: 0}]",
                            *files], cwd=ROOT, capture_output=True, text=True)
    ranges = {os.path.relpath(report["filePath"], ROOT): [(m["line"], m.get("endLine", m["line"])) for m in report["messages"]
                                                          if m.get("ruleId") == "max-lines-per-function"]
              for report in json.loads(spans.stdout or "[]")}

    def function_range(path: str, line: int) -> tuple[int, int]:
        """The innermost function that starts on, or else contains, the reported line."""
        around = [r for r in ranges.get(path, []) if r[0] == line] or [r for r in ranges.get(path, []) if r[0] <= line <= r[1]]
        return min(around, key=lambda r: r[1] - r[0]) if around else (line, line)

    found = []
    for report in json.loads(r.stdout):
        path = os.path.relpath(report["filePath"], ROOT)
        for m in report["messages"]:
            line, rule = m.get("line", 1), f"{m.get('ruleId')}]"
            if rule == "max-lines]":
                if grew(path, counted_lines(m["message"])):  # reported near the end of the file, wherever the file grew
                    found.append(Finding(path, line, f"{m['message']} [{m.get('ruleId')}]"))
                continue  # an old long file may stay long while it does not grow
            if rule in FILE_COUNT_RULES:
                found.append(Finding(path, line, f"{m['message']} [{m.get('ruleId')}]"))
                continue
            function = rule in FUNCTION_RULES
            first, last = function_range(path, line) if function else (line, m.get("endLine", line))
            last = max(last, m.get("endLine", line))
            if touches_function(path, changed[path], first, last) if function else touches(changed[path], first, last):
                # The function's first line names it for the comparison with the base.
                found.append(Finding(path, line, f"{m['message']} [{m.get('ruleId')}]", f"function:{first}"))
    return found


def typescript(changed: dict[str, set[int] | None]) -> list[Finding]:
    if not any(f.endswith(JS) for f in changed):
        return []
    r = subprocess.run([*node_tool("tsc", "typescript@5"), "-p", "web/jsconfig.json", "--pretty", "false"],
                       cwd=ROOT, capture_output=True, text=True)
    found = []
    for line in r.stdout.splitlines():
        m = re.match(r"^(.+?)\((\d+),\d+\): error (.*)$", line)
        if m:
            found.append(Finding(m.group(1), int(m.group(2)), m.group(3)))
    if r.returncode != 0 and not found:
        sys.exit(f"lint: tsc failed\n{r.stdout}{r.stderr}")
    return found


BASE = "origin/main"


def measure(finding: Finding, source: list[str]) -> dict[str, int]:
    """A function rule's measurements, such as {'complexity': 47, 'lines': 120}; for ESLint, the message's numbers.
    clang-tidy names only the nesting level that crosses the threshold, so the deepest nesting is counted here."""
    if finding.path.endswith(JS):
        return {str(i): int(n) for i, n in enumerate(re.findall(r"\d+", finding.message))}
    text = f"{finding.message} {finding.detail}"
    found = {m.group(2): int(m.group(1)) for m in re.finditer(r"(\d+) (lines|statements|branches|parameters|variables)", text)}
    if re.search(r"nesting level \d+ starts here", text):
        found["nesting"] = scan_block(source, finding.line)[1]
        found["nested blocks"] = text.count("nesting level")
    found |= {"complexity": int(m.group(1)) for m in re.finditer(r"complexity of (\d+)", text)}
    return found


def base_findings(path: str, rules: list[str] = ()) -> list[Finding]:
    """ESLint findings in the base version of one Web script, with `rules` overriding the configuration."""
    overrides = [arg for rule in rules for arg in ("--rule", rule)]
    r = subprocess.run([*node_tool("eslint", "eslint@10"), "--format", "json", *overrides, "--stdin", "--stdin-filename", path],
                       cwd=ROOT, input=git("show", f"{BASE}:{path}"), capture_output=True, text=True)
    return [Finding(path, m.get("line", 1), f"{m['message']} [{m.get('ruleId')}]")
            for report in json.loads(r.stdout or "[]") for m in report["messages"]]


ZERO_JS_LIMITS = ["complexity: [error, 0]", "max-params: [error, 0]", "max-nested-callbacks: [error, 0]",
                  "max-lines-per-function: [error, {max: 0, skipBlankLines: true, skipComments: true}]"]


def js_metrics(path: str, base: bool) -> dict[str, dict[str, int]]:
    """Every function's measures in one Web script, keyed by the line it starts on, with all limits at zero. ESLint reports
    max-depth on each nested statement; the deepest one counts for the innermost function around it."""
    overrides = [arg for rule in ZERO_JS_LIMITS + ["max-depth: [error, 0]"] for arg in ("--rule", rule)]
    source = git("show", f"{BASE}:{path}") if base else (ROOT / path).read_text(encoding="utf-8")
    r = subprocess.run([*node_tool("eslint", "eslint@10"), "--format", "json", *overrides, "--stdin", "--stdin-filename", path],
                       cwd=ROOT, input=source, capture_output=True, text=True)
    messages = [m for report in json.loads(r.stdout or "[]") for m in report["messages"]]
    lines = source.splitlines()
    functions = [(m["line"], m.get("endLine", m["line"])) for m in messages if m.get("ruleId") == "max-lines-per-function"]
    metrics: dict[str, dict[str, int]] = {}
    for m in messages:
        rule, line = m.get("ruleId") or "", m.get("line", 1)
        # The measure follows the function's name: "complexity of N" or "(N)".
        number = re.search(r"(?:complexity of |\()(\d+)", m["message"].split("'")[-1])
        if not number or line > len(lines) or f"{rule}]" not in FUNCTION_RULES:
            continue
        if rule == "max-depth":
            around = [f for f in functions if f[0] <= line <= f[1]]
            if not around:
                continue
            line = min(around, key=lambda f: f[1] - f[0])[0]
        measures = metrics.setdefault(function_key(lines, line), {})
        measures[rule] = max(measures.get(rule, 0), int(number.group(1)))
    return metrics


ZERO_THRESHOLDS = json.dumps({
    "Checks": "-*,readability-function-cognitive-complexity,readability-function-size",
    "CheckOptions": {f"readability-function-{k}": 0 for k in (
        "cognitive-complexity.Threshold", "size.LineThreshold", "size.StatementThreshold", "size.BranchThreshold",
        "size.ParameterThreshold", "size.NestingThreshold", "size.VariableThreshold")}})


def function_key(source: list[str], line: int) -> str:
    """Names a function by the stripped line it starts on and how many identical lines come before it."""
    text = source[line - 1].strip() if line <= len(source) else ""
    return f"{text}#{sum(earlier.strip() == text for earlier in source[:line - 1])}"


def function_metrics(path: str, build: Path, base: bool) -> dict[str, dict[str, int]]:
    """Every function's size and complexity in one C++ file, keyed by the stripped line its signature starts on (so overloads
    stay apart), measured with all thresholds at zero so metrics under a limit count too. The base version is linted as if
    it were the file in the tree, through a virtual file system overlay; a header is linted through a source that includes it."""
    target = ROOT / path
    source = git("show", f"{BASE}:{path}") if base else target.read_text(encoding="utf-8")
    unit = str(target) if path.endswith(".cpp") else translation_units({path: set()}, build)[0]
    with tempfile.TemporaryDirectory() as scratch:
        base_file, overlay = Path(scratch) / target.name, Path(scratch) / "overlay.yaml"
        base_file.write_text(source, encoding="utf-8")
        roots = [{"type": "file", "name": str(target), "external-contents": str(base_file)}]
        overlay.write_text(json.dumps({"version": 0, "use-external-names": False, "roots": roots}))
        r = subprocess.run([require("clang-tidy", ""), "-p", str(build), "--quiet", f"--config={ZERO_THRESHOLDS}",
                            f"--vfsoverlay={overlay}", f"--header-filter={re.escape(str(target))}", unit], capture_output=True, text=True)
    lines, metrics, group = source.splitlines(), {}, []
    for line in r.stdout.splitlines() + ["/end:0:0: warning: end"]:
        m = DIAGNOSTIC.match(line)
        if not m:
            continue
        if m.group(3) != "note" and group:
            if group[0][0] == str(target) and group[0][1] <= len(lines):
                finding = Finding(path, group[0][1], group[0][2], " ".join(note for *_, note in group[1:]))
                metrics.setdefault(function_key(lines, group[0][1]), {}).update(measure(finding, lines))
            group = []
        group.append((m.group(1), int(m.group(2)), m.group(4)))
    return metrics


def not_worse_than_base(findings: list[Finding], build: Path) -> list[Finding]:
    """Drops function-rule findings on functions that were at least as big and complex at the base, by every measure, and
    file-count findings in files that had at least as many at the base."""
    ratcheted = [f for f in findings if any(rule in f.message for rule in FUNCTION_RULES + FILE_COUNT_RULES)]
    paths = sorted({f.path for f in ratcheted if git("ls-tree", BASE, "--", f.path).strip()})
    if not paths:
        return findings

    def measure_file(path: str):
        if path.endswith(JS):
            return base_findings(path), (js_metrics(path, True), js_metrics(path, False))
        return function_metrics(path, build, True), function_metrics(path, build, False)

    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 2) as pool:
        base = dict(zip(paths, pool.map(measure_file, paths)))
    kept = []
    for f in findings:
        if f in ratcheted and f.path in base:
            now = (ROOT / f.path).read_text(encoding="utf-8").splitlines()
            before, after = base[f.path]
            if f.path.endswith(JS) and any(rule in f.message for rule in FILE_COUNT_RULES):
                rule = re.sub(r"\d+", "N", f.message)
                if sum(re.sub(r"\d+", "N", g.message) == rule for g in findings if g.path == f.path) <= \
                        sum(re.sub(r"\d+", "N", b.message) == rule for b in before):
                    continue
            else:
                start = re.match(r"function:(\d+)", f.detail)
                key = function_key(now, int(start.group(1)) if start else f.line)
                metrics_before, metrics_after = after if f.path.endswith(JS) else (before, after)
                was, current = metrics_before.get(key), metrics_after.get(key, measure(f, now))
                if was is not None and all(v <= was.get(k, 0) for k, v in current.items()):
                    continue
        kept.append(f)
    return kept


def merge_base() -> str:
    for ref in ("origin/main", "main"):
        r = subprocess.run(["git", "merge-base", "HEAD", ref], cwd=ROOT, capture_output=True, text=True)
        if r.returncode == 0:
            return r.stdout.strip()
    sys.exit("lint: no origin/main or main to compare with; pass --base REF")


def main() -> int:
    global BASE
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--base")
    parser.add_argument("--build", type=Path, default=ROOT / "build" / "dev")
    parser.add_argument("--all", action="store_true")
    args = parser.parse_args()
    BASE = args.base or merge_base()
    changed = changed_lines(BASE, args.all)
    findings = line_rules(changed) + clang_tidy(changed, args.build.resolve()) + eslint(changed) + typescript(changed)
    if not args.all:
        findings = not_worse_than_base(findings, args.build.resolve())
    for f in findings:
        print(f)
    if args.all:
        counts: dict[str, int] = {}
        for f in findings:
            rule = re.search(r"\[([\w.-]+)[,\]]", f.message)
            key = rule.group(1) if rule else f.message.split(";")[0][:60]
            counts[key] = counts.get(key, 0) + 1
        for key, n in sorted(counts.items(), key=lambda kv: -kv[1]):
            print(f"{n:6} {key}")
    print(f"lint: {len(findings)} finding(s) in {len(changed)} changed file(s)", file=sys.stderr)
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
