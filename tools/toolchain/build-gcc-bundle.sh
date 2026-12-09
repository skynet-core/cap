#!/usr/bin/env bash
# Build the cap M0 REAL toolchain bundle: upstream stable GCC (+ binutils
# for ar) compiled from source inside a debian:13-slim container (glibc
# 2.41 target — the result runs on the build host AND the qualified VMs),
# assembled into the frozen T01 bundle layout, then packed + signed by
# make-m0-bundle.sh.
#
# Provenance (ADR-0028 owner decision 2026-12-09: upstream tarball +
# commit pin, stable releases only):
#   gcc-16.2.0      https://ftp.gnu.org/gnu/gcc/gcc-16.2.0/gcc-16.2.0.tar.xz
#                   sha256 e6738e29597f733270731aa90600f37ffdc045079dfc27ec7e8192cc81085c3e
#                   release tag releases/gcc-16.2.0 (gcc-mirror/gcc) commit
#                   78d4ac73dd391005b895a6148cd9831e28e1208b (2026-08-07)
#   binutils-2.47   https://ftp.gnu.org/gnu/binutils/binutils-2.47.tar.xz
#                   sha256 154ab23b60070e8f27013c22977f1129425d67d1e8acd6e13010e617811e4cff
#
# Bundle assembly (argv[0] correctness): GCC's driver picks C vs C++
# behaviour from its basename, and the frozen layout forbids symlinks and
# extra bin/ entries — so bin/{cc,cxx,ar} are small sh wrappers exec'ing
# ../lib/bin/{gcc,g++,ar} (correct argv[0]), and the full install tree
# lives under lib/ (the driver's exec-prefix resolves to the bundle root
# from either location).
#
# Usage: build-gcc-bundle.sh --keys DIR --out DIR [--jobs N] [--work DIR]
set -euo pipefail

GCC_VERSION=16.2.0
BINUTILS_VERSION=2.47
GCC_SHA256=e6738e29597f733270731aa90600f37ffdc045079dfc27ec7e8192cc81085c3e
BINUTILS_SHA256=154ab23b60070e8f27013c22977f1129425d67d1e8acd6e13010e617811e4cff
GCC_COMMIT=78d4ac73dd391005b895a6148cd9831e28e1208b
GCC_URL="https://ftp.gnu.org/gnu/gcc/gcc-${GCC_VERSION}/gcc-${GCC_VERSION}.tar.xz"
BINUTILS_URL="https://ftp.gnu.org/gnu/binutils/binutils-${BINUTILS_VERSION}.tar.xz"

REPO=$(cd "$(dirname "$0")/../.." && pwd)
KEYS=""
OUT=""
JOBS=16
WORK=""

while [ $# -gt 0 ]; do
  case "$1" in
    --keys) KEYS="${2:?}"; shift 2 ;;
    --out) OUT="${2:?}"; shift 2 ;;
    --jobs) JOBS="${2:?}"; shift 2 ;;
    --work) WORK="${2:?}"; shift 2 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
[ -n "$KEYS" ] && [ -n "$OUT" ] || {
  echo "usage: build-gcc-bundle.sh --keys DIR --out DIR [--jobs N] [--work DIR]" >&2
  exit 2
}
[ -n "$WORK" ] || WORK="$REPO/.bootstrap/gcc-build"
mkdir -p "$WORK/src" "$OUT"

fetch() { # fetch <url> <sha256> <dest>
  local url=$1 want=$2 dest=$3
  if [ ! -f "$dest" ]; then
    echo "downloading $url"
    curl -sSfL -o "$dest.part" "$url"
    mv "$dest.part" "$dest"
  fi
  local got
  got=$(sha256sum "$dest" | cut -d' ' -f1)
  [ "$got" = "$want" ] || {
    echo "SHA256 MISMATCH for $dest: want $want got $got" >&2
    exit 1
  }
  echo "sha256 verified: $(basename "$dest")"
}

fetch "$GCC_URL" "$GCC_SHA256" "$WORK/src/gcc-${GCC_VERSION}.tar.xz"
fetch "$BINUTILS_URL" "$BINUTILS_SHA256" "$WORK/src/binutils-${BINUTILS_VERSION}.tar.xz"

# Extract once.
if [ ! -d "$WORK/src/gcc-${GCC_VERSION}" ]; then
  tar -xJf "$WORK/src/gcc-${GCC_VERSION}.tar.xz" -C "$WORK/src"
fi
if [ ! -d "$WORK/src/binutils-${BINUTILS_VERSION}" ]; then
  tar -xJf "$WORK/src/binutils-${BINUTILS_VERSION}.tar.xz" -C "$WORK/src"
fi

# Container build (debian:13-slim => glibc 2.41 target). The install dir
# is preserved across runs: the container script skips components that are
# already installed (a failed GCC configure must not discard binutils work).
mkdir -p "$WORK/install"
cp "$REPO/tools/toolchain/gcc-bundle-container-build.sh" "$WORK/inside-build.sh"
chmod +x "$WORK/inside-build.sh"
echo "=== container build starting (jobs=$JOBS); log: $WORK/container-build.log ==="
podman run --rm -e JOBS="$JOBS" -v "$WORK":/work \
  docker.io/library/debian:13-slim \
  bash /work/inside-build.sh 2>&1 | tee "$WORK/container-build.log"

# Assemble the bundle tree.
TREE="$WORK/tree"
rm -rf "$TREE"
mkdir -p "$TREE/bin" "$TREE/lib" "$TREE/include"
for pair in "cc gcc" "cxx g++" "ar ar"; do
  set -- $pair
  cat >"$TREE/bin/$1" <<WRAP
#!/bin/sh
# cap M0 bundle tool wrapper — execs the real tool with a correct argv[0]
# (GCC's driver selects C/C++ behaviour from its basename).
exec "\$(dirname "\$0")/../lib/bin/$2" "\$@"
WRAP
  chmod 0755 "$TREE/bin/$1"
done
cp -a "$WORK/install/." "$TREE/lib/"

# Sanity: the built drivers run on this host (glibc 2.41 build).
"$TREE/lib/bin/gcc" --version | head -1
"$TREE/lib/bin/g++" --version | head -1
"$TREE/lib/bin/ar" --version | head -1
"$TREE/bin/cc" -dumpmachine
"$TREE/bin/cxx" -dumpmachine

# Pack + sign via the frozen pipeline.
sh "$REPO/tools/toolchain/make-m0-bundle.sh" \
  --keys "$KEYS" --out "$OUT" \
  --family gcc --version "$GCC_VERSION" --target x86_64-linux-gnu \
  --tree "$TREE" \
  --upstream-url "$GCC_URL" --upstream-commit "$GCC_COMMIT"

# Provenance record beside the archive.
{
  echo "gcc tarball:        $GCC_URL"
  echo "gcc tarball sha256: $GCC_SHA256"
  echo "gcc release commit: $GCC_COMMIT (releases/gcc-16.2.0, gcc-mirror/gcc)"
  echo "binutils tarball:   $BINUTILS_URL"
  echo "binutils sha256:    $BINUTILS_SHA256"
  echo "build container:    docker.io/library/debian:13-slim (glibc 2.41)"
  echo "built:              $(date -u +%FT%TZ)"
} >"$OUT/PROVENANCE"
echo "provenance: $OUT/PROVENANCE"
