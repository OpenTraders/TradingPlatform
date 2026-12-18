"""PR-size gate: counts changed lines (additions + deletions) excluding generated/lock/config files.

Reads `git diff --numstat -z --no-renames` output on stdin. Thresholds (ADR-0002):
    total <= 300        pass
    300 < total <= 500  pass with a warning ("ideally <= 300")
    total > 500         fail (hard cap, no override)
"""

import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

SOFT_LIMIT = 300
HARD_LIMIT = 500


def _glob_to_regex(glob: str) -> str:
    out: list[str] = []
    i = 0
    while i < len(glob):
        if glob.startswith("**/", i):
            out.append("(?:.*/)?")
            i += 3
        elif glob.startswith("**", i):
            out.append(".*")
            i += 2
        elif glob[i] == "*":
            out.append("[^/]*")
            i += 1
        elif glob[i] == "?":
            out.append("[^/]")
            i += 1
        else:
            out.append(re.escape(glob[i]))
            i += 1
    return "".join(out)


@dataclass(frozen=True)
class Pattern:
    regex: re.Pattern[str]
    directory: bool
    anchored: bool

    @classmethod
    def parse(cls, raw: str) -> Pattern:
        directory = raw.endswith("/")
        body = raw.strip("/") if directory else raw.lstrip("/")
        anchored = "/" in raw.rstrip("/")
        return cls(re.compile(_glob_to_regex(body) + r"\Z"), directory, anchored)

    def matches(self, path: str) -> bool:
        parts = path.split("/")
        if self.directory:
            # Any ancestor directory of the file.
            candidates = ["/".join(parts[: n + 1]) for n in range(len(parts) - 1)]
            if not self.anchored:
                candidates = parts[:-1]
        elif self.anchored:
            candidates = [path]
        else:
            # A bare name matches the file name or any directory name.
            candidates = parts
        return any(self.regex.match(c) for c in candidates)


def load_patterns(text: str) -> list[Pattern]:
    lines = (line.strip() for line in text.splitlines())
    return [Pattern.parse(line) for line in lines if line and not line.startswith("#")]


def is_excluded(path: str, patterns: list[Pattern]) -> bool:
    return any(p.matches(path) for p in patterns)


@dataclass
class Report:
    included: list[tuple[str, int]] = field(default_factory=list)
    excluded: list[tuple[str, int]] = field(default_factory=list)
    binary: list[str] = field(default_factory=list)

    @property
    def total(self) -> int:
        return sum(n for _, n in self.included)


def parse_numstat(raw: str) -> list[tuple[str, int | None]]:
    """Parse `git diff --numstat -z --no-renames`; binary files have None lines."""
    entries: list[tuple[str, int | None]] = []
    for record in raw.split("\0"):
        if not record.strip():
            continue
        added, deleted, path = record.lstrip("\n").split("\t", 2)
        if added == "-" or deleted == "-":
            entries.append((path, None))
        else:
            entries.append((path, int(added) + int(deleted)))
    return entries


def build_report(entries: list[tuple[str, int | None]], patterns: list[Pattern]) -> Report:
    report = Report()
    for path, lines in entries:
        if lines is None:
            report.binary.append(path)
        elif is_excluded(path, patterns):
            report.excluded.append((path, lines))
        else:
            report.included.append((path, lines))
    return report


def verdict(total: int) -> str:
    if total > HARD_LIMIT:
        return "fail"
    if total > SOFT_LIMIT:
        return "warn"
    return "pass"


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print("usage: pr_size.py <exclude-file> < numstat", file=sys.stderr)
        return 2
    patterns = load_patterns(Path(argv[1]).read_text(encoding="utf-8"))
    report = build_report(parse_numstat(sys.stdin.read()), patterns)

    print(f"Counted files ({len(report.included)}):")
    for path, n in report.included:
        print(f"  {n:6d}  {path}")
    print(f"Excluded files ({len(report.excluded)}):")
    for path, n in report.excluded:
        print(f"  {n:6d}  {path}")
    if report.binary:
        print(f"Binary files, counted as 0 ({len(report.binary)}):")
        for path in report.binary:
            print(f"       -  {path}")

    total = report.total
    result = verdict(total)
    print(f"Changed lines counted: {total} (soft limit {SOFT_LIMIT}, hard cap {HARD_LIMIT})")
    if result == "fail":
        print(
            f"::error title=PR too large::{total} changed lines exceeds the hard cap of "
            f"{HARD_LIMIT}. Split this PR (ideally <= {SOFT_LIMIT} lines)."
        )
        return 1
    if result == "warn":
        print(
            f"::warning title=PR size::{total} changed lines; ideally <= {SOFT_LIMIT} "
            f"(hard cap {HARD_LIMIT})."
        )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
