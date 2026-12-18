from collections.abc import Callable
from decimal import Decimal
from pathlib import Path

import pytest
from tsv_vectors import load_tsv

from tradingplatform import (
    DecimalError,
    add_decimal,
    format_decimal,
    is_multiple_of,
    mul_decimal,
    parse_decimal,
    sub_decimal,
)

ROWS = load_tsv("decimal.tsv", ["op", "a", "b", "result"])


def _evaluate(op: str, a: str, b: str) -> str:
    if op == "multiple_of":
        return str(is_multiple_of(parse_decimal(a), parse_decimal(b))).lower()
    try:
        if op == "parse":
            return format_decimal(parse_decimal(a))
        if op == "mul":
            return format_decimal(mul_decimal(parse_decimal(a), int(b)))
        binary = {"add": add_decimal, "sub": sub_decimal}[op]
        return format_decimal(binary(parse_decimal(a), parse_decimal(b)))
    except DecimalError as error:
        return f"error:{error.kind}"


def test_decimal_vectors_present() -> None:
    assert len(ROWS) >= 30


@pytest.mark.parametrize("row", ROWS, ids=[f"{r['op']}({r['a']!r},{r['b']!r})" for r in ROWS])
def test_decimal_shared_vector(row: dict[str, str]) -> None:
    assert _evaluate(row["op"], row["a"], row["b"]) == row["result"]


def test_parse_returns_canonical_decimal() -> None:
    price = parse_decimal("100.0500")
    assert price == Decimal("100.05")
    assert str(price) == "100.05"
    assert parse_decimal("0" * 5000 + "1") == Decimal("1")


@pytest.mark.parametrize(
    ("value", "text"),
    [(Decimal("100.0500"), "100.05"), (Decimal("1E+2"), "100"), (Decimal("-0.00"), "0")],
)
def test_format_decimal(value: Decimal, text: str) -> None:
    assert format_decimal(value) == text


@pytest.mark.parametrize(
    ("value", "kind"),
    [
        (Decimal("1.00005"), "syntax"),
        (Decimal("NaN"), "syntax"),
        (Decimal("1E-999999999999999999"), "syntax"),
        (Decimal("1E+15"), "overflow"),
        (Decimal("1E+5000"), "overflow"),
        (Decimal("1E+999999999999999999"), "overflow"),
    ],
)
def test_format_decimal_rejects(value: Decimal, kind: str) -> None:
    with pytest.raises(DecimalError) as caught:
        format_decimal(value)
    assert caught.value.kind == kind


def test_parse_long_text() -> None:
    assert _evaluate("parse", "9" * 5000, "") == "error:overflow"
    assert _evaluate("parse", "0" * 100_000 + "x", "") == "error:syntax"


@pytest.mark.parametrize(
    "call",
    [
        lambda: format_decimal(0.1 + 0.2),  # type: ignore[arg-type]
        lambda: add_decimal("1", Decimal(1)),  # type: ignore[arg-type]
        lambda: mul_decimal(Decimal(1), True),
    ],
)
def test_wrong_types_raise_type_error(call: Callable[[], object]) -> None:
    with pytest.raises(TypeError):
        call()


def test_tsv_header_must_match(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="header"):
        load_tsv("decimal.tsv", ["op", "a", "b"])
    (empty := tmp_path / "empty.tsv").write_text("# comment only\n")
    with pytest.raises(ValueError, match="no header row"):
        load_tsv(empty, ["op"])
