#!/usr/bin/env bash
# CI job "schemas": compile every .proto (C++ + Python), import/round-trip the Python output with
# the pinned runtime, refuse committed generated code, validate shared test vectors.
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
require_in_container
load_versions
cd "${TP_ROOT}"

tmp="$(mktemp -d)"
trap 'rm -rf "${tmp}"' EXIT

log "1/4 protoc --fatal_warnings (C++ and Python)"
scripts/gen-proto.sh cpp "${tmp}/cpp"
scripts/gen-proto.sh python "${tmp}/py"
ls -R "${tmp}/cpp" "${tmp}/py" | sed 's/^/    /'

log "2/4 import + round-trip with protobuf==${PROTOBUF_PY_VERSION}"
uv venv --quiet "${tmp}/venv" --python "python${PYTHON_MINOR}"
uv pip install --quiet --python "${tmp}/venv/bin/python" "protobuf==${PROTOBUF_PY_VERSION}"
PYTHONPATH="${tmp}/py" "${tmp}/venv/bin/python" - <<'PY'
from tp.v1 import common_pb2 as c
from tp.v1 import orders_pb2 as o
from tp.v1 import protocol_version_pb2 as pv

msg = pv.ProtocolVersion(major=1, minor=2)
back = pv.ProtocolVersion.FromString(msg.SerializeToString())
assert back == msg and back.major == 1 and back.minor == 2, back

# Explicit presence: quantity 0 stays present, an omitted quantity or price stays absent.
for sub in (
    o.SubmitOrder(request_key="k1", quantity=0, price=c.Decimal(value="100.05")),
    o.SubmitOrder(request_key="k1"),
):
    back = o.SubmitOrder.FromString(sub.SerializeToString())
    assert back == sub and not back.HasField("trigger_price"), back
    assert back.HasField("quantity") == sub.HasField("quantity"), back
print("    round-trip ok")
PY

log "3/4 no generated code tracked by git"
tracked="$(git ls-files | grep -E '(\.pb\.(h|cc)|_pb2\.pyi?)$' || true)"
if [[ -n "${tracked}" ]]; then
  err "generated protobuf files are committed (remove them; they are built from schemas/):"
  printf '    %s\n' ${tracked} >&2
  exit 1
fi

log "4/4 test vectors well-formed"
expected_compat=$'local_major\tlocal_minor\tpeer_major\tpeer_minor\tcompatible\treason'
shopt -s nullglob
for f in tests/vectors/*.tsv; do
  header="$(awk '!/^#/ {print; exit}' "$f")"
  [[ -n "${header}" ]] || die "$f: missing header line"
  if [[ "$(basename "$f")" == protocol_compat.tsv && "${header}" != "${expected_compat}" ]]; then
    die "$f: unexpected header: ${header}"
  fi
  cols="$(awk -F'\t' '{print NF}' <<<"${header}")"
  awk -F'\t' -v want="${cols}" -v file="$f" \
    '/^#/ || NF == 0 {next} NF != want {printf "%s:%d: %d columns, expected %d\n", file, NR, NF, want; bad=1} END {exit bad}' "$f" ||
    die "$f: malformed rows"
  log "    $f ok (${cols} columns)"
done
log "schemas OK"
