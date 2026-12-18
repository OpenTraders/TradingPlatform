# syntax=docker/dockerfile:1
#
# TradingPlatform dev/CI image. Every pin comes from packaging/dev/versions.env
# (see docs/decisions/0001-toolchain-baseline.md). Build with scripts/dev.sh build.
# The repository is bind-mounted at /work at run time; it is never copied in.

# ---------------------------------------------------------------------------
# base: distro toolchain (GCC, Clang/LLVM, CMake, Ninja, Python)
# ---------------------------------------------------------------------------
# Literal (not an ARG) so Dependabot can propose digest updates. Must equal UBUNTU_IMAGE in
# versions.env; scripts/ci/toolchain-report.sh fails if they differ.
FROM ubuntu:26.04@sha256:6a06111c3b0a8600feadb270aec771dc239bf407b25625f93f44ab00e11f4d3c AS base
SHELL ["/bin/bash", "-o", "pipefail", "-c"]
ENV DEBIAN_FRONTEND=noninteractive
COPY packaging/dev/versions.env /opt/tp-versions.env
RUN set -eux; . /opt/tp-versions.env; \
    apt-get update; \
    apt-get install -y --no-install-recommends \
      build-essential "g++-${GCC_MAJOR}" \
      "clang-${LLVM_MAJOR}" "clang-format-${LLVM_MAJOR}" "clang-tidy-${LLVM_MAJOR}" \
      "lld-${LLVM_MAJOR}" "libclang-rt-${LLVM_MAJOR}-dev" "llvm-${LLVM_MAJOR}" \
      cmake ninja-build \
      "python${PYTHON_MINOR}" "python${PYTHON_MINOR}-venv" "python${PYTHON_MINOR}-dev" \
      git curl ca-certificates xz-utils pkg-config zlib1g-dev; \
    rm -rf /var/lib/apt/lists/*; \
    for t in clang clang++ clang-format clang-tidy run-clang-tidy llvm-symbolizer; do \
      update-alternatives --install "/usr/bin/${t}" "${t}" "/usr/bin/${t}-${LLVM_MAJOR}" 100; \
    done

# ---------------------------------------------------------------------------
# sources: Abseil, Protobuf, GoogleTest tarballs, SHA-256 verified (fetched once)
# ---------------------------------------------------------------------------
FROM base AS sources
RUN set -eux; . /opt/tp-versions.env; \
    fetch() { curl -fsSL --retry 5 --retry-all-errors --connect-timeout 30 -o "$1" "$2"; \
              echo "$3  $1" | sha256sum -c -; }; \
    mkdir -p /src; cd /src; \
    fetch absl.tgz "https://github.com/abseil/abseil-cpp/releases/download/${ABSEIL_VERSION}/abseil-cpp-${ABSEIL_VERSION}.tar.gz" "${ABSEIL_SHA256}"; \
    fetch protobuf.tgz "https://github.com/protocolbuffers/protobuf/releases/download/v${PROTOBUF_VERSION}/protobuf-${PROTOBUF_VERSION}.tar.gz" "${PROTOBUF_SHA256}"; \
    fetch gtest.tgz "https://github.com/google/googletest/releases/download/v${GTEST_VERSION}/googletest-${GTEST_VERSION}.tar.gz" "${GTEST_SHA256}"

# ---------------------------------------------------------------------------
# deps: C++23 builds of those sources. Depends only on versions.env, build-deps.sh and
# this file, so source edits in the repo keep it cached.
# deps-asan: the same, instrumented with ASan+UBSan (Clang) for the cpp-sanitizers job.
# ---------------------------------------------------------------------------
FROM base AS deps
COPY packaging/dev/build-deps.sh /usr/local/sbin/tp-build-deps
RUN --mount=type=bind,from=sources,source=/src,target=/src \
    . /opt/tp-versions.env && tp-build-deps /opt/tp-deps "gcc-${GCC_MAJOR}" "g++-${GCC_MAJOR}"

FROM base AS deps-asan
COPY packaging/dev/build-deps.sh /usr/local/sbin/tp-build-deps
RUN --mount=type=bind,from=sources,source=/src,target=/src \
    . /opt/tp-versions.env && \
    tp-build-deps /opt/tp-deps-asan "clang-${LLVM_MAJOR}" "clang++-${LLVM_MAJOR}" asan-ubsan

# ---------------------------------------------------------------------------
# tools: Node, uv, gitleaks (official binaries, SHA-256 verified, per arch)
# ---------------------------------------------------------------------------
FROM base AS tools
ARG TARGETARCH
RUN set -eux; . /opt/tp-versions.env; \
    case "${TARGETARCH}" in \
      amd64) node_arch=x64;   uv_arch=x86_64;  gl_arch=x64;   node_sha="${NODE_SHA256_X64}";   uv_sha="${UV_SHA256_X64}";   gl_sha="${GITLEAKS_SHA256_X64}" ;; \
      arm64) node_arch=arm64; uv_arch=aarch64; gl_arch=arm64; node_sha="${NODE_SHA256_ARM64}"; uv_sha="${UV_SHA256_ARM64}"; gl_sha="${GITLEAKS_SHA256_ARM64}" ;; \
      *) echo "unsupported TARGETARCH=${TARGETARCH}"; exit 1 ;; \
    esac; \
    fetch() { curl -fsSL --retry 5 --retry-all-errors --connect-timeout 30 -o "$1" "$2"; \
              echo "$3  $1" | sha256sum -c -; }; \
    cd /tmp; \
    fetch node.txz "https://nodejs.org/dist/v${NODE_VERSION}/node-v${NODE_VERSION}-linux-${node_arch}.tar.xz" "${node_sha}"; \
    mkdir -p /opt/node; tar -xJf node.txz -C /opt/node --strip-components=1; \
    fetch uv.tgz "https://github.com/astral-sh/uv/releases/download/${UV_VERSION}/uv-${uv_arch}-unknown-linux-gnu.tar.gz" "${uv_sha}"; \
    mkdir -p /opt/tools/bin; tar -xzf uv.tgz -C /opt/tools/bin --strip-components=1; \
    fetch gl.tgz "https://github.com/gitleaks/gitleaks/releases/download/v${GITLEAKS_VERSION}/gitleaks_${GITLEAKS_VERSION}_linux_${gl_arch}.tar.gz" "${gl_sha}"; \
    tar -xzf gl.tgz -C /opt/tools/bin gitleaks; \
    rm -f /tmp/*.tgz /tmp/*.txz

# ---------------------------------------------------------------------------
# dev: final image
# ---------------------------------------------------------------------------
FROM base AS dev
ARG USER_UID=1000
ARG USER_GID=1000
COPY --from=deps /opt/tp-deps /opt/tp-deps
COPY --from=deps-asan /opt/tp-deps-asan /opt/tp-deps-asan
COPY --from=tools /opt/node /opt/node
COPY --from=tools /opt/tools/bin/ /usr/local/bin/
ENV PATH=/opt/node/bin:/opt/tp-deps/bin:${PATH} \
    CMAKE_PREFIX_PATH=/opt/tp-deps \
    UV_PYTHON=python3.14 \
    UV_PYTHON_DOWNLOADS=never \
    UV_LINK_MODE=copy \
    UV_CACHE_DIR=/home/dev/.cache/uv \
    npm_config_cache=/home/dev/.npm \
    npm_config_update_notifier=false \
    HOME=/home/dev
# Remove the stock 'ubuntu' user (it owns UID/GID 1000) and create 'dev'.
# HOME and cache dirs are world-writable (sticky) so `docker run --user <host uid>` works too.
RUN set -eux; \
    if id ubuntu >/dev/null 2>&1; then userdel -r ubuntu; fi; \
    if getent group "${USER_GID}" >/dev/null; then groupdel "$(getent group "${USER_GID}" | cut -d: -f1)"; fi; \
    groupadd -g "${USER_GID}" dev; \
    useradd -m -u "${USER_UID}" -g "${USER_GID}" -s /bin/bash dev; \
    mkdir -p /home/dev/.cache/uv /home/dev/.npm /work; \
    chmod 1777 /home/dev /home/dev/.cache /home/dev/.cache/uv /home/dev/.npm; \
    git config --system --add safe.directory '*'; \
    . /opt/tp-versions.env; \
    { echo "# Installed toolchain (generated at image build)"; \
      echo "gcc: $(g++-${GCC_MAJOR} -dumpfullversion)"; \
      echo "clang: $(clang --version | head -1)"; \
      echo "clang-format: $(clang-format --version)"; \
      echo "clang-tidy: $(clang-tidy --version | grep -m1 'LLVM version')"; \
      echo "cmake: $(cmake --version | head -1)"; \
      echo "ninja: $(ninja --version)"; \
      echo "python: $(python${PYTHON_MINOR} --version)"; \
      echo "uv: $(uv --version)"; \
      echo "node: $(node --version)"; \
      echo "npm: $(npm --version)"; \
      echo "protoc: $(protoc --version)"; \
      echo "gitleaks: $(gitleaks version)"; } > /opt/tp-toolchain.txt; \
    cat /opt/tp-toolchain.txt; \
    rm -rf /home/dev/.npm/_logs /home/dev/.npm/_update-notifier-last-checked; \
    find /home/dev -mindepth 1 -type d -exec chmod 1777 {} +
USER dev
WORKDIR /work
CMD ["bash"]
