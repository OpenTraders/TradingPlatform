# ruff: noqa: S101  (pytest asserts; the sdk/python per-file ignore does not reach this path)
import importlib.util
import io
import sys
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parents[3]
_spec = importlib.util.spec_from_file_location("pr_size", _ROOT / "scripts" / "ci" / "pr_size.py")
assert _spec is not None and _spec.loader is not None
pr_size = importlib.util.module_from_spec(_spec)
sys.modules["pr_size"] = pr_size
_spec.loader.exec_module(pr_size)

PATTERNS = pr_size.load_patterns(
    (_ROOT / ".github" / "pr-size-exclude.txt").read_text(encoding="utf-8")
)


def numstat(*rows: tuple[str, str, str]) -> str:
    return "".join(f"{a}\t{d}\t{p}\0" for a, d, p in rows)


@pytest.mark.parametrize(
    ("total", "expected"),
    [(0, "pass"), (300, "pass"), (301, "warn"), (500, "warn"), (501, "fail")],
)
def test_thresholds(total: int, expected: str) -> None:
    assert pr_size.verdict(total) == expected


@pytest.mark.parametrize(
    ("added", "deleted", "code", "warning"),
    [
        ("200", "100", 0, False),
        ("201", "100", 0, True),
        ("400", "100", 0, True),
        ("401", "100", 1, False),
    ],
)
def test_main_exit_codes_and_annotations(
    added: str,
    deleted: str,
    code: int,
    warning: bool,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
    tmp_path: Path,
) -> None:
    exclude = tmp_path / "exclude.txt"
    exclude.write_text("uv.lock\n", encoding="utf-8")
    raw = numstat((added, deleted, "native/domain/src/x.cpp"), ("5000", "0", "sdk/python/uv.lock"))
    monkeypatch.setattr(sys, "stdin", io.StringIO(raw))
    assert pr_size.main(["pr_size.py", str(exclude)]) == code
    out = capsys.readouterr().out
    assert ("::warning" in out) is warning
    assert ("::error" in out) is (code == 1)


def test_excluded_lockfile_is_ignored() -> None:
    raw = numstat(("5000", "10", "apps/desktop/package-lock.json"), ("12", "3", "README.md"))
    report = pr_size.build_report(pr_size.parse_numstat(raw), PATTERNS)
    assert report.total == 15
    assert report.excluded == [("apps/desktop/package-lock.json", 5010)]


def test_binary_files_count_zero_but_are_listed() -> None:
    raw = numstat(("-", "-", "docs/logo.png"), ("1", "1", "README.md"))
    report = pr_size.build_report(pr_size.parse_numstat(raw), PATTERNS)
    assert report.total == 2
    assert report.binary == ["docs/logo.png"]


@pytest.mark.parametrize(
    "path",
    [
        "sdk/python/uv.lock",
        "apps/desktop/package-lock.json",
        "requirements-dev.lock",
        "build/gen/tp/v1/protocol_version.pb.h",
        "sdk/python/src/tradingplatform/_proto/tp/v1/protocol_version_pb2.pyi",
        "apps/desktop/src/generated/api.ts",
        "apps/desktop/src/types.d.ts",
        "third_party/sqlite/sqlite3.c",
        "tests/fixtures/kite/orders.json",
        "native/adapters/zerodha/testdata/ticks.bin",
        "tests/vectors/protocol_compat.tsv",
        "apps/desktop/tsconfig.json",
        "apps/desktop/tsconfig.build.json",
        "apps/desktop/eslint.config.mjs",
        "apps/desktop/vitest.config.ts",
        ".editorconfig",
        ".gitignore",
        ".clang-tidy",
        "CMakePresets.json",
        ".github/pull_request_template.md",
        ".github/ISSUE_TEMPLATE/bug.md",
        ".github/CODEOWNERS",
        ".github/dependabot.yml",
    ],
)
def test_excluded_paths(path: str) -> None:
    assert pr_size.is_excluded(path, PATTERNS)


@pytest.mark.parametrize(
    "path",
    [
        ".github/workflows/ci.yml",
        ".github/pr-size-exclude.txt",
        "scripts/ci/pr-size.sh",
        "sdk/python/pyproject.toml",
        "sdk/python/src/tradingplatform/protocol.py",
        "apps/desktop/src/main/main.ts",
        "native/domain/src/protocol_compat.cpp",
        "native/CMakeLists.txt",
        "cmake/TpWarnings.cmake",
        "schemas/tp/v1/protocol_version.proto",
        "README.md",
        "apps/desktop/package.json",
    ],
)
def test_counted_paths(path: str) -> None:
    assert not pr_size.is_excluded(path, PATTERNS)
