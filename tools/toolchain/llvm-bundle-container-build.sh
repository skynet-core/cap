#!/usr/bin/env bash
# In-container build for the cap LLVM/Clang bundle (runs inside
# debian:13-slim via podman; glibc 2.41 target so the result runs on the
# build host AND the qualified VMs). Builds clang + libc++ + libc++abi from
# the upstream stable release source, single-stage: the container's system
# compiler is the bootstrap — the ONLY place a system toolchain is used
# (ADR-0028 §6, the same rule the GCC bundle follows).
#
# Env: JOBS (parallelism), WORK (mounted work dir with src/ + install/).
set -euo pipefail

LLVM_VERSION=23.1.7
JOBS="${JOBS:-16}"
WORK=/work
INSTALL="$WORK/install"

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq cmake ninja-build >/dev/null

gcc --version | head -1
echo "=== container build start: $(date -u +%FT%TZ) ==="

# --- clang + libc++ + libc++abi (x86_64-only, mirroring the GCC bundle's
#     --disable-multilib scope) ---
if [ -x "$INSTALL/bin/clang" ]; then
  echo "=== clang already installed — skipping ==="
else
  rm -rf "$WORK/build-llvm"
  mkdir -p "$WORK/build-llvm"
  cd "$WORK/build-llvm"
  cmake -G Ninja \
    -S "$WORK/src/llvm-project-${LLVM_VERSION}.src/llvm" \
    -B . \
    -DCMAKE_BUILD_TYPE=Release \
    -DLLVM_ENABLE_PROJECTS="clang;libcxx;libcxxabi" \
    -DLLVM_TARGETS_TO_BUILD=X86 \
    -DCMAKE_INSTALL_PREFIX="$INSTALL" \
    -DLLVM_INCLUDE_TESTS=OFF \
    -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DLLVM_INCLUDE_BENCHMARKS=OFF \
    -DLLVM_ENABLE_ASSERTIONS=OFF \
    -DLIBCXX_INCLUDE_TESTS=OFF \
    -DLIBCXXABI_INCLUDE_TESTS=OFF
  cmake --build . -j"$JOBS"
  cmake --install .
fi

echo "=== container build done: $(date -u +%FT%TZ) ==="
"$INSTALL/bin/clang" --version | head -1
"$INSTALL/bin/clang++" --version | head -1
"$INSTALL/bin/llvm-ar" --version | head -1