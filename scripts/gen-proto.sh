#!/usr/bin/env bash
# Generate code from schemas/ with the pinned protoc.
#   scripts/gen-proto.sh cpp <outdir>      -> *.pb.h / *.pb.cc
#   scripts/gen-proto.sh python <outdir>   -> *_pb2.py / *_pb2.pyi (+ __init__.py files)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
lang="${1:-}"
out="${2:-}"
[[ -n "${lang}" && -n "${out}" ]] || { echo "usage: $0 cpp|python <outdir>" >&2; exit 2; }

mapfile -t protos < <(cd "${ROOT}/schemas" && find . -name '*.proto' | sed 's#^\./##' | sort)
[[ ${#protos[@]} -gt 0 ]] || { echo "no .proto files under schemas/" >&2; exit 1; }

mkdir -p "${out}"
case "${lang}" in
  cpp) protoc --fatal_warnings -I "${ROOT}/schemas" --cpp_out="${out}" "${protos[@]}" ;;
  python)
    protoc --fatal_warnings -I "${ROOT}/schemas" --python_out="${out}" --pyi_out="${out}" "${protos[@]}"
    # protoc writes absolute imports (from tp.v1 import x_pb2). Make same-package ones relative so the
    # bindings also import inside the SDK package (tradingplatform._proto.tp.v1).
    # Cross-version imports (tp.v2 importing tp.v1) are not rewritten and would need handling.
    for dir in "${out}"/tp/v*/; do
      v="$(basename "${dir}")"
      sed -i -E "s/^from tp\.${v} import /from . import /" "${dir}"*_pb2.py "${dir}"*_pb2.pyi
    done
    # Make every generated directory an importable package.
    find "${out}" -type d -exec sh -c 'touch "$1/__init__.py"' _ {} \;
    ;;
  *) echo "unknown language: ${lang}" >&2; exit 2 ;;
esac
