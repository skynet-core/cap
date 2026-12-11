#!/usr/bin/env bash
# Build the cap LLVM/Clang toolchain bundle: upstream stable LLVM (clang +
# libc++ + libc++abi) compiled from source inside a debian:13-slim container
# (glibc 2.41 target — the result runs on the build host AND the qualified
# VMs), assembled into the frozen T01 bundle layout, then packed + signed by
# make-m0-bundle.sh.
#
# Provenance (ADR-0028 owner decision: upstream tarball + commit pin,
# stable releases only):
#   llvm-project-23.1.7  https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.7/llvm-project-23.1.7.src.tar.xz
#                        sha256 dad1251bcc0b96000c6dc68097b571b7de9794cb77c30c0adbd35d297de6923c
#                        release tag llvmorg-23.1.7 commit
#                        93e9f48a188da98f9a6d28aeed459da11f8a7c3f
#
# Bundle assembly (argv[0] correctness): clang's driver picks C vs C++
# behaviour from its basename, and the frozen layout forbids symlinks and
# extra bin/ entries — so bin/{cc,cxx,ar} are small sh wrappers exec'ing
# ../lib/bin/{clang,clang++,llvm-ar} (correct argv[0]), and the full install
# tree lives under lib/ (clang's resource-dir resolution walks up from the
# executable, so it finds the bundle root from either location).
#
# The declared target is cap's normalized Linux triple (the same vocabulary
# the GCC bundle uses); clang itself reports the equivalent
# x86_64-pc-linux-gnu, which the catalog whitelist also accepts.
#
# NOTE: the first real run of this script is a qualification step (the
# LLVM build takes hours). Until it completes end-to-end (bundle -> store ->
# cap build), treat the LLVM bundle as UNQUALIFIED — see
# docs/TOOLCHAIN-BUILDS.md.
#
# Usage: build-llvm-bundle.sh --keys DIR --out DIR [--jobs N] [--work DIR]
set -euo pipefail

LLVM_VERSION=23.1.7
LLVM_SHA256=dad1251bcc0b96000c6dc68097b571b7de9794cb77c30c0adbd35d297de6923c
LLVM_COMMIT=93e9f48a188da98f9a6d28aeed459da11f8a7c3f
LLVM_URL="https://github.com/llvm/llvm-project/releases/download/llvmorg-${LLVM_VERSION}/llvm-project-${LLVM_VERSION}.src.tar.xz"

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
  echo "usage: build-llvm-bundle.sh --keys DIR --out DIR [--jobs N] [--work DIR]" >&2
  exit 2
}
[ -n "$WORK" ] || WORK="$REPO/.bootstrap/llvm-build"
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

# The release tarball extracts to llvm-project-<ver>.src/ (the .src is part
# of the directory name, not just the file name).
fetch "$LLVM_URL" "$LLVM_SHA256" \
  "$WORK/src/llvm-project-${LLVM_VERSION}.src.tar.xz"

# Extract once.
if [ ! -d "$WORK/src/llvm-project-${LLVM_VERSION}.src" ]; then
  tar -xJf "$WORK/src/llvm-project-${LLVM_VERSION}.src.tar.xz" -C "$WORK/src"
fi

# Container build (debian:13-slim => glibc 2.41 target). The install dir is
# preserved across runs: the container script skips components that are
# already installed (a failed clang build must not discard earlier work).
mkdir -p "$WORK/install"
cp "$REPO/tools/toolchain/llvm-bundle-container-build.sh" "$WORK/inside-build.sh"
chmod +x "$WORK/inside-build.sh"
echo "=== container build starting (jobs=$JOBS); log: $WORK/container-build.log ==="
podman run --rm -e JOBS="$JOBS" -v "$WORK":/work \
  docker.io/library/debian:13-slim \
  bash /work/inside-build.sh 2>&1 | tee "$WORK/container-build.log"

# Assemble the bundle tree.
TREE="$WORK/tree"
rm -rf "$TREE"
mkdir -p "$TREE/bin" "$TREE/lib" "$TREE/include"
for pair in "cc clang" "cxx clang++" "ar llvm-ar"; do
  set -- $pair
  cat >"$TREE/bin/$1" <<WRAP
#!/bin/sh
# cap LLVM bundle tool wrapper — execs the real tool with a correct argv[0]
# (clang's driver selects C/C++ behaviour from its basename).
exec "\$(dirname "\$0")/../lib/bin/$2" "\$@"
WRAP
  chmod 0755 "$TREE/bin/$1"
done
cp -a "$WORK/install/." "$TREE/lib/"

# Sanity: the built drivers run on this host (glibc 2.41 build).
"$TREE/lib/bin/clang" --version | head -1
"$TREE/lib/bin/clang++" --version | head -1
"$TREE/lib/bin/llvm-ar" --version | head -1
"$TREE/bin/cc" -dumpmachine
"$TREE/bin/cxx" -dumpmachine

# Pack + sign via the frozen pipeline.
sh "$REPO/tools/toolchain/make-m0-bundle.sh" \
  --keys "$KEYS" --out "$OUT" \
  --family clang --version "$LLVM_VERSION" --target x86_64-linux-gnu \
  --tree "$TREE" \
  --upstream-url "$LLVM_URL" --upstream-commit "$LLVM_COMMIT"

# Provenance record beside the archive.
{
  echo "llvm tarball:        $LLVM_URL"
  echo "llvm tarball sha256: $LLVM_SHA256"
  echo "llvm release commit: $LLVM_COMMIT (llvmorg-$LLVM_VERSION, llvm/llvm-project)"
  echo "build container:     docker.io/library/debian:13-slim (glibc 2.41)"
  echo "built:               $(date -u +%FT%TZ)"
} >"$OUT/PROVENANCE"
echo "provenance: $OUT/PROVENANCE"