# 0001. Toolchain baseline

- **Status:** Accepted (provisional; revisit before general packaging, per spec §18)
- **Date:** 2026-10-22

## Context

The specification (§2, §18, §18.1) leaves the Ubuntu LTS, C++ standard and compilers, Python
version and Electron dependency versions open "before general packaging". Phase 1 needs one
pinned toolchain so that the dev container, local runs and CI build the same thing. Every pin
below was checked against its primary source on 2026-10-22 (execution day). The machine-readable
copy is [`packaging/dev/versions.env`](../../packaging/dev/versions.env); this table and that file
must agree.

## Decision

| Item | Pin | Why | Source | Revisit trigger |
| --- | --- | --- | --- | --- |
| Ubuntu LTS (build image, CI, customer runtime) | **Ubuntu 26.04 LTS**, image `ubuntu:26.04` pinned by index digest `sha256:6a06111c…f4d3c` (updated 2026-11-03, Dependabot PR #4); CI `runs-on: ubuntu-26.04` (never `ubuntu-latest`) | Released 2026-04-23; first point release 26.04.1 shipped 2026-08-27; standard support to 2031-05. The `ubuntu-26.04` GitHub runner is GA and `ubuntu-latest` is migrating to it during Oct–Nov 2026. 24.04 would mean GCC 13 / Python 3.12 on an LTS already 2.5 years old at launch | https://ubuntu.com/about/release-cycle · https://hub.docker.com/_/ubuntu · https://github.com/actions/runner-images/blob/main/images/ubuntu/Ubuntu2604-Readme.md · https://github.com/actions/runner-images/issues/14747 | Dependabot digest PR; Ubuntu 28.04 |
| C++ standard | **C++23** (`CMAKE_CXX_STANDARD 23`, extensions off) | `std::expected`, `std::to_underlying`, `std::unreachable`. Rule: use only features that compile on **both** GCC 15 and Clang 21 (CI builds both). Fallback to C++20 if a needed feature misbehaves | https://gcc.gnu.org/projects/cxx-status.html#cxx23 · https://clang.llvm.org/cxx_status.html#cxx23 · https://gcc.gnu.org/onlinedocs/libstdc++/manual/status.html#status.iso.2023 | Compiler bug blocking a needed feature |
| Primary compiler | **GCC 15** (Ubuntu 26.04 default `g++ 4:15.2.0`, gcc-defaults 1.230ubuntu1) | Distro default = what customer images get; security-maintained by Ubuntu | https://launchpad.net/ubuntu/resolute/+source/gcc-defaults | Ubuntu default changes |
| Second compiler, sanitizers, format, tidy | **Clang 21** (21.1.6, llvm-defaults 0.71) + clang-format 21 + clang-tidy 21 | Distro default LLVM; ASan+UBSan job uses Clang; formatter and tidy output differs between majors, so the same major runs locally and in CI | https://launchpad.net/ubuntu/resolute/+source/llvm-defaults · https://releases.llvm.org/ | Ubuntu default changes |
| CMake / Ninja | **CMake 4.2** (apt 4.2.3-2ubuntu2), `cmake_minimum_required(VERSION 3.28...4.2)`; Ninja 1.13.2 | Distro package avoids a second installer; presets v6 supported | https://launchpad.net/ubuntu/resolute/+source/cmake · https://launchpad.net/ubuntu/resolute/+source/ninja-build · https://github.com/Kitware/CMake/releases | Need for a 4.3+ feature |
| Python (SDK, strategy worker) | **Python 3.14** (system `python3 3.14.3`), `requires-python >=3.14,<3.15` | Matches the target OS interpreter. PyPI on 2026-10-22: numpy, pandas, scikit-learn, scipy, pyarrow, torch 2.14.1 and onnxruntime 1.31.0 all ship cp314 manylinux wheels; torch and onnxruntime have **no cp315 wheels**, so 3.15 (2026-10-09) is rejected for now | https://www.python.org/downloads/ · https://peps.python.org/pep-0745/ · https://launchpad.net/ubuntu/resolute/+source/python3-defaults · https://pypi.org/project/torch/#files · https://pypi.org/project/onnxruntime/#files | cp315 wheels for torch/onnxruntime |
| Python tooling | **uv 0.13.5**, ruff 0.17.1, mypy 2.4.0 (strict), pytest 9.1.1, hatchling 1.32.4 | Reproducible `uv.lock`; tools pinned exactly in the dev dependency group | https://github.com/astral-sh/uv/releases/tag/0.13.5 · https://pypi.org/project/ruff/ · https://pypi.org/project/mypy/ · https://pypi.org/project/pytest/ | Dependabot |
| Node (desktop tooling) | **Node 24.22.1 LTS** (official tarball, SHA256 from SHASUMS256.txt) | Electron 41–45 embed Node 24, so tooling and `@types/node@24` match the runtime; maintenance LTS to 2028-04-30. Ubuntu apt nodejs is 22.x and is not used | https://nodejs.org/dist/v24.22.1/ · https://github.com/nodejs/release#release-schedule | Electron moves to Node 26 |
| Electron | **Electron 44.10.2** (exact) | Supported majors are 45/44/43; 45.0.0 is two days old (x.0.0). 44 is mature, EOL 2027-03-02. **Rule: move to the newest stable major at the start of Phase 5** | https://www.electronjs.org/docs/latest/tutorial/electron-timelines · https://releases.electronjs.org/ | Phase 5 start; security advisory |
| TypeScript / lint / test | **TypeScript 6.0.3**, ESLint 10.13.0, typescript-eslint 8.72.0, Vitest 5.0.5, @types/node 24.19.2 | TypeScript 7.0.2 is `latest`, but typescript-eslint 8.72.0's peer range is `typescript >=4.8.4 <6.1.0`, so TS stays on 6.0.x | https://www.npmjs.com/package/typescript · https://www.npmjs.com/package/typescript-eslint · https://www.npmjs.com/package/eslint · https://www.npmjs.com/package/vitest | typescript-eslint supports TS ≥6.1 |
| React | Not installed in Phase 1 (no UI). Intended line: React 19.x (19.3.1 current) | No meaningless stubs | https://www.npmjs.com/package/react | Phase 5 |
| Protobuf (C++ runtime, protoc) | **Protobuf v36.2**, built from source in the image, with **Abseil LTS 20250512.2**; both built as C++23 (`ABSL_PROPAGATE_CXX_STD=ON`) | Ubuntu 26.04 apt ships protobuf 3.21.12 (2022), far behind the Python runtime. v37.0 is rc only. Building Abseil and protobuf with the project's C++ standard avoids Abseil ABI mismatches. **Deviation from plan:** protobuf v36.2's `cmake/dependencies.cmake` names Abseil 20250512.1; we take patch 20250512.2 of the same LTS branch (published 2026-02-11; polyfill aliasing and small additions, no ABI break within the LTS) per the "take the newest patch" rule | https://github.com/protocolbuffers/protobuf/releases/tag/v36.2 · https://github.com/protocolbuffers/protobuf/blob/v36.2/cmake/dependencies.cmake · https://github.com/abseil/abseil-cpp/releases/tag/20250512.2 · https://launchpad.net/ubuntu/resolute/+source/protobuf | Protobuf 37 GA |
| Protobuf (Python runtime) | **protobuf 7.36.2** (PyPI) | Same release train as protoc 36.2, so gencode never exceeds the runtime (cross-version policy) | https://pypi.org/project/protobuf/7.36.2/ · https://protobuf.dev/support/cross-version-runtime-guarantee/ | With protoc |
| C++ tests | **GoogleTest 1.18.0** (built into the image) | Widely used; CTest integration via `gtest_discover_tests` | https://github.com/google/googletest/releases/tag/v1.18.0 | Dependabot / new release |
| SQLite (decision only; vendored in Phase 2) | **SQLite 3.54.1** amalgamation, SHA3-256 `92281c86…28e30` | The engine ships its own binary, so vendoring fixes compile options (WAL, synchronous) independent of host SQLite 3.46.1 | https://sqlite.org/download.html · https://launchpad.net/ubuntu/resolute/+source/sqlite3 | Phase 2 vendoring |
| Secret scanning | **gitleaks 8.30.1** (checksum-verified binary in the image + CI job) | GitHub secret scanning is unavailable for private repos owned by a personal account | https://github.com/gitleaks/gitleaks/releases/tag/v8.30.1 · https://docs.github.com/en/code-security/secret-scanning/introduction/about-secret-scanning | Plan change |

Every downloaded artifact (Node, uv, gitleaks, Abseil, protobuf, GoogleTest) is verified by SHA-256
in the Dockerfile. The SHA-256 values were computed from the downloaded artifacts on 2026-10-22 and
cross-checked against the publisher's checksum file (Node `SHASUMS256.txt`, uv `.sha256`, gitleaks
`checksums.txt`) or, where none is published, against the GitHub release asset digest.

## Consequences

- Exact patch versions of apt packages (GCC, Clang, CMake, Python) float within the pinned base
  digest when the image is rebuilt after `apt-get update`. `scripts/ci/toolchain-report.sh` prints
  installed versions in every CI run and fails if a pinned major (or major.minor) drifts.
- Dependency updates are checked by hand under this ADR (amended 2026-11-08, owner: Dependabot
  version updates are removed, since GitHub Actions is no longer used and all CI runs locally).
  TypeScript ≥6.1 and Electron majors still need a manual decision under this ADR.
- No compatibility or performance claim is made beyond "builds and tests pass on these pins".
- Secondary cross-reference only (not a source of truth): https://endoflife.date/

## Sources

Listed per row above. Secondary: https://endoflife.date/api/ubuntu.json,
https://endoflife.date/api/python.json, https://endoflife.date/api/nodejs.json,
https://endoflife.date/api/electron.json.
