#!/usr/bin/env bash
# M0 dev pipeline (ADR-0028 §6, T01 contracts): build a synthetic toolchain
# bundle, pack it deterministically, sign a catalog with the dev ed25519 key
# and place catalog + signature + bundle into an archive directory.
#
# Usage:
#   make-m0-bundle.sh --keys DIR --out DIR [--family gcc] [--version 16.2.1]
#                     [--target x86_64-linux-gnu]
#                     [--tree DIR --upstream-url URL --upstream-commit HEX40]
#
#   --keys DIR   holds signing.pem (openssl ED25519 private key; generated
#                on first run — DEV-ONLY keypair, production keys move to
#                GitHub CI secrets before the first public release per
#                ADR-0028) and anchor.pub (32-byte-hex public key, written
#                on generation).
#   --out DIR    archive directory receiving catalog.toml,
#                catalog.toml.minisig and <id>.tar.zst.
#   --tree DIR   use a pre-built toolchain tree (bin/{cc,cxx,ar} +
#                manifest content supplied by the caller) instead of the
#                synthetic stubs — the real source-built GCC path; requires
#                --upstream-url + --upstream-commit for the manifest
#                [source] provenance.
#
# Without --tree the M0 bundle carries probe-capable stub tools (a shell
# script answering -dumpmachine/--version) proving the pipeline end to end.
#
# Determinism: fixed mtime/owner/group, sorted entries, fixed zstd level —
# reproducible on one host (the catalog records the actual bytes' digest,
# so cross-host byte equality is not required for correctness).
set -euo pipefail

KEYS=""
OUT=""
FAMILY="gcc"
VERSION="16.2.1"
TARGET="x86_64-linux-gnu"
TREE=""
UPSTREAM_URL=""
UPSTREAM_COMMIT=""

while [ $# -gt 0 ]; do
  case "$1" in
    --keys) KEYS="${2:?}"; shift 2 ;;
    --out) OUT="${2:?}"; shift 2 ;;
    --family) FAMILY="${2:?}"; shift 2 ;;
    --version) VERSION="${2:?}"; shift 2 ;;
    --target) TARGET="${2:?}"; shift 2 ;;
    --tree) TREE="${2:?}"; shift 2 ;;
    --upstream-url) UPSTREAM_URL="${2:?}"; shift 2 ;;
    --upstream-commit) UPSTREAM_COMMIT="${2:?}"; shift 2 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
[ -n "$KEYS" ] && [ -n "$OUT" ] || {
  echo "usage: make-m0-bundle.sh --keys DIR --out DIR [--family F] [--version V] [--target T] [--tree DIR --upstream-url URL --upstream-commit HEX40]" >&2
  exit 2
}
if [ -n "$TREE" ]; then
  [ -n "$UPSTREAM_URL" ] && [ -n "$UPSTREAM_COMMIT" ] || {
    echo "--tree requires --upstream-url and --upstream-commit" >&2
    exit 2
  }
  case "$UPSTREAM_COMMIT" in
    *[!0-9a-f]*|"") echo "--upstream-commit must be 40-char lowercase hex" >&2; exit 2 ;;
  esac
  [ ${#UPSTREAM_COMMIT} -eq 40 ] || { echo "--upstream-commit must be 40 chars" >&2; exit 2; }
  [ -x "$TREE/bin/cc" ] && [ -x "$TREE/bin/cxx" ] && [ -x "$TREE/bin/ar" ] || {
    echo "--tree must contain executable bin/cc, bin/cxx, bin/ar" >&2
    exit 2
  }
fi
mkdir -p "$KEYS" "$OUT"

# --- 1. dev keypair (generated once; DEV ONLY) ---
if [ ! -f "$KEYS/signing.pem" ]; then
  openssl genpkey -algorithm ED25519 -out "$KEYS/signing.pem"
  openssl pkey -in "$KEYS/signing.pem" -pubout -outform DER >"$KEYS/pub.der"
  tail -c 32 "$KEYS/pub.der" >"$KEYS/pub.raw"
  od -An -tx1 -v "$KEYS/pub.raw" | tr -d ' \n' >"$KEYS/anchor.pub"
  rm -f "$KEYS/pub.der" "$KEYS/pub.raw"
  echo "generated dev keypair in $KEYS (DEV ONLY — see ADR-0028)"
fi
[ -f "$KEYS/signing.pem" ] && [ -f "$KEYS/anchor.pub" ] || {
  echo "keys dir must contain signing.pem + anchor.pub" >&2
  exit 1
}
ANCHOR_HEX=$(cat "$KEYS/anchor.pub")
[ ${#ANCHOR_HEX} -eq 64 ] || { echo "anchor.pub must be 64 hex chars" >&2; exit 1; }

# --- 2. toolchain tree (synthetic stubs, or the caller's --tree) ---
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
if [ -z "$TREE" ]; then
  TREE="$WORK/tree"
  mkdir -p "$TREE/bin" "$TREE/lib" "$TREE/include"
  for tool in cc cxx; do
    cat >"$TREE/bin/$tool" <<'STUB'
#!/bin/sh
# M0 synthetic toolchain stub — pipeline proof, not a compiler.
case "$1" in
  -dumpmachine) echo "x86_64-linux-gnu" ;;
  *) echo "m0-synthetic $0 stub version 0.0.0" ;;
esac
STUB
    chmod 0755 "$TREE/bin/$tool"
  done
  cat >"$TREE/bin/ar" <<'STUB'
#!/bin/sh
echo "GNU ar stub (M0 synthetic) 2.0"
STUB
  chmod 0755 "$TREE/bin/ar"
  # Synthetic bundles have no real source; the placeholder commit is all
  # zeros (grammar-valid, provenance-false BY DESIGN — never ship one).
  UPSTREAM_URL="https://ftp.gnu.org/gnu/gcc/gcc-$VERSION/gcc-$VERSION.tar.xz"
  UPSTREAM_COMMIT="0000000000000000000000000000000000000000"
fi

CC_HEX=$(sha256sum "$TREE/bin/cc" | cut -d' ' -f1)
CXX_HEX=$(sha256sum "$TREE/bin/cxx" | cut -d' ' -f1)
AR_HEX=$(sha256sum "$TREE/bin/ar" | cut -d' ' -f1)
cat >"$TREE/manifest.toml" <<EOF
manifest-version = 1

[toolchain]
family = "$FAMILY"
version = "$VERSION"
target = "$TARGET"

[source]
upstream-url = "$UPSTREAM_URL"
upstream-commit = "$UPSTREAM_COMMIT"

[components]
cc = "$CC_HEX"
cxx = "$CXX_HEX"
ar = "$AR_HEX"
EOF

# --- 3. deterministic pack ---
# -h dereferences symlinks: real toolchain trees contain them (libstdc++
# .so chains); the frozen layout forbids symlink entries, so they become
# content copies. Broken symlinks make tar fail loudly (set -e).
ID="$FAMILY-$VERSION-$TARGET"
ARCHIVE="$OUT/$ID.tar.zst"
tar -h --sort=name --format=gnu --mtime='UTC 2026-01-01' \
    --owner=0 --group=0 --numeric-owner \
    -cf "$WORK/bundle.tar" -C "$TREE" manifest.toml bin lib include
zstd -q -f -19 -o "$ARCHIVE" "$WORK/bundle.tar"

# --- 4. catalog + digests ---
SHA=$(sha256sum "$ARCHIVE" | cut -d' ' -f1)
SIZE=$(stat -c %s "$ARCHIVE")
cat >"$OUT/catalog.toml" <<EOF
catalog-version = 1

[[toolchain]]
id      = "$ID"
family  = "$FAMILY"
version = "$VERSION"
target  = "$TARGET"
sha256  = "$SHA"
size    = $SIZE
path    = "$ID.tar.zst"
EOF

# --- 5. sign (openssl raw ed25519) + minisig file ---
# Key id convention (M0, recorded in cap.toolchain.catalog): the first 8
# bytes of SHA-512(public key).
openssl pkeyutl -sign -inkey "$KEYS/signing.pem" -rawin \
  -in "$OUT/catalog.toml" -out "$WORK/sig.bin"
openssl pkey -in "$KEYS/signing.pem" -pubout -outform DER \
  | tail -c 32 >"$WORK/pub.raw"
KEYID_HEX=$(sha512sum "$WORK/pub.raw" | cut -d' ' -f1 | cut -c1-16)
python3 - "$WORK/sig.bin" "$KEYID_HEX" "$WORK/payload.b64" <<'PY'
import base64, sys
sig = open(sys.argv[1], 'rb').read()
keyid = bytes.fromhex(sys.argv[2])
assert len(sig) == 64 and len(keyid) == 8
open(sys.argv[3], 'w').write(base64.b64encode(sig + keyid).decode() + '\n')
PY
{
  echo "untrusted comment: cap M0 dev catalog signature"
  cat "$WORK/payload.b64"
} >"$OUT/catalog.toml.minisig"

echo "bundle:  $ARCHIVE"
echo "sha256:  $SHA"
echo "size:    $SIZE"
echo "catalog: $OUT/catalog.toml (+ .minisig, anchor $KEYS/anchor.pub)"
