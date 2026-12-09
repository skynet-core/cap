#!/usr/bin/env bash
# In-container build for the cap M0 GCC bundle (runs inside debian:13-slim
# via podman; glibc 2.41 target so the result runs on the host AND the
# qualified VMs). Builds binutils then GCC from the upstream stable
# tarballs, single-stage (--disable-bootstrap): the container's system
# compiler is the bootstrap — the ONLY place a system toolchain is used
# (ADR-0028 §6).
#
# Env: JOBS (parallelism), WORK (mounted work dir with src/ + install/).
set -euo pipefail

GCC_VERSION=16.2.0
BINUTILS_VERSION=2.47
JOBS="${JOBS:-16}"
WORK=/work
INSTALL="$WORK/install"

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq build-essential libgmp-dev libmpfr-dev libmpc-dev >/dev/null

gcc --version | head -1
echo "=== container build start: $(date -u +%FT%TZ) ==="

# --- binutils (provides ar for the bundle) ---
if [ -x "$INSTALL/bin/ar" ]; then
  echo "=== binutils already installed — skipping ==="
else
  mkdir -p "$WORK/build-binutils"
  cd "$WORK/build-binutils"
  "$WORK/src/binutils-$BINUTILS_VERSION/configure" \
    --prefix="$INSTALL" --disable-nls --disable-werror --disable-doc
  make -j"$JOBS"
  make install
fi

# --- GCC (c,c++ only; single-stage bootstrap by the container compiler) ---
# --disable-multilib: x86_64-only (the 32-bit dev libraries the default
# multilib probe needs are absent in the slim image and unneeded here).
if [ -x "$INSTALL/bin/gcc" ]; then
  echo "=== gcc already installed — skipping ==="
else
  rm -rf "$WORK/build-gcc"
  mkdir -p "$WORK/build-gcc"
  cd "$WORK/build-gcc"
  "$WORK/src/gcc-$GCC_VERSION/configure" \
    --prefix="$INSTALL" \
    --enable-languages=c,c++ \
    --disable-bootstrap \
    --disable-multilib \
    --disable-nls --disable-doc \
    --with-pkgversion="cap-M0-bundle-78d4ac73"
  make -j"$JOBS"
  make install
fi

echo "=== container build done: $(date -u +%FT%TZ) ==="
"$INSTALL/bin/gcc" --version | head -1
"$INSTALL/bin/g++" --version | head -1
"$INSTALL/bin/ar" --version | head -1
