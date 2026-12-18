"""Every generated tp.v1 module imports from inside the SDK package."""

import importlib
import pathlib

import pytest

SCHEMAS = pathlib.Path(__file__).resolve().parents[3] / "schemas" / "tp" / "v1"
MODULES = sorted(p.stem for p in SCHEMAS.glob("*.proto"))


def test_schemas_found() -> None:
    assert MODULES


@pytest.mark.parametrize("name", MODULES)
def test_tp_v1_module_imports(name: str) -> None:
    importlib.import_module(f"tradingplatform._proto.tp.v1.{name}_pb2")
