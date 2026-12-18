"""Reader for the shared tests/vectors/*.tsv files (also read by native/domain/tests/tsv.hpp)."""

from pathlib import Path

VECTORS = Path(__file__).resolve().parents[3] / "tests" / "vectors"


def load_tsv(name: str | Path, columns: list[str]) -> list[dict[str, str]]:
    """Skips blank and # lines; the header must equal columns. Fields are never trimmed."""
    header: list[str] | None = None
    rows: list[dict[str, str]] = []
    for line in (VECTORS / name).read_text(encoding="utf-8").split("\n"):
        if not line or line.startswith("#"):
            continue
        fields = line.split("\t")
        if header is None:
            header = fields
            if header != columns:
                raise ValueError(f"{name}: header {header}, expected {columns}")
        elif len(fields) != len(columns):
            raise ValueError(f"{name}: expected {len(columns)} columns in {fields}")
        else:
            rows.append(dict(zip(columns, fields, strict=True)))
    if header is None:
        raise ValueError(f"{name}: no header row")
    return rows
