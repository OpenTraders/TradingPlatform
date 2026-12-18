#!/usr/bin/env bash
# CI job "python": generated bindings, locked env, ruff, mypy (strict), pytest; also the
# Python CI helpers in scripts/ci (PR-size gate).
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
require_in_container
load_versions
cd "${TP_ROOT}/sdk/python"

rm -rf src/tradingplatform/_proto
"${TP_ROOT}/scripts/gen-proto.sh" python src/tradingplatform/_proto

uv sync --locked --python "python${PYTHON_MINOR}"
uv run --locked ruff check .
uv run --locked ruff format --check .
uv run --locked mypy
uv run --locked pytest

# CI helper scripts written in Python (PR-size gate): same lint/type/test bar.
ci_py="${TP_ROOT}/scripts/ci"
uv run --locked ruff check --config pyproject.toml "${ci_py}"
uv run --locked ruff format --check --config pyproject.toml "${ci_py}"
uv run --locked mypy "${ci_py}"
uv run --locked pytest -p no:cacheprovider "${ci_py}/tests"
