#!/usr/bin/env bash
# Vendor the SQLite amalgamation pinned in packaging/dev/versions.env into third_party/sqlite/.
# Downloads the release zip, checks its SHA3-256 against SQLITE_AMALGAMATION_SHA3_256, extracts
# sqlite3.c and sqlite3.h into a temp dir and only then moves them into place. Hashing and
# unzipping use python3 (hashlib, zipfile), which the dev image and macOS both ship.
#   SQLITE_YEAR   release-year directory on sqlite.org (default 2026; see download.html)
source "$(dirname "${BASH_SOURCE[0]}")/ci/common.sh"
load_versions
[[ -n "${SQLITE_VERSION:-}" && -n "${SQLITE_AMALGAMATION_SHA3_256:-}" ]] || die "SQLite pins missing"
year="${SQLITE_YEAR:-2026}"
[[ "${year}" =~ ^[0-9]{4}$ ]] || die "SQLITE_YEAR must be four digits, got '${year}'"

# 3.54.1 -> 3540100 (https://sqlite.org/download.html, "Build Product Names").
IFS=. read -r major minor patch <<<"${SQLITE_VERSION}"
stem="sqlite-amalgamation-$(printf '%d%02d%02d00' "${major}" "${minor}" "${patch}")"
url="https://sqlite.org/${year}/${stem}.zip"

tmp="$(mktemp -d)"
trap 'rm -rf "${tmp}"' EXIT
log "downloading ${url}"
curl -fsSL --retry 3 -o "${tmp}/${stem}.zip" "${url}"

actual="$(python3 -I -c 'import hashlib, sys
print(hashlib.sha3_256(open(sys.argv[1], "rb").read()).hexdigest())' "${tmp}/${stem}.zip")"
log "SHA3-256 ${actual}"
[[ "${actual}" == "${SQLITE_AMALGAMATION_SHA3_256}" ]] ||
  die "HASH MISMATCH, expected ${SQLITE_AMALGAMATION_SHA3_256}; nothing extracted"

mkdir "${tmp}/out"
python3 -I -c 'import sys, zipfile
zip_path, prefix, out = sys.argv[1:]
with zipfile.ZipFile(zip_path) as z:
    for name in ("sqlite3.c", "sqlite3.h"):
        with open(f"{out}/{name}", "wb") as f:
            f.write(z.read(f"{prefix}/{name}"))' "${tmp}/${stem}.zip" "${stem}" "${tmp}/out"
dest="${TP_ROOT}/third_party/sqlite"
mkdir -p "${dest}"
mv "${tmp}/out/sqlite3.c" "${tmp}/out/sqlite3.h" "${dest}/"
log "wrote sqlite3.c and sqlite3.h for SQLite ${SQLITE_VERSION} to third_party/sqlite/"
