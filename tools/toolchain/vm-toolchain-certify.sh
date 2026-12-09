#!/bin/sh
# Host-side driver: certify the cap M0 toolchain pipeline inside the Debian
# 13 QEMU/KVM qualification VM against a signed archive (the archive dir
# holds catalog.toml, catalog.toml.minisig and the bundle, as produced by
# make-m0-bundle.sh / build-gcc-bundle.sh).
#
# Requires: the VM tooling in .bootstrap/vm (vm-run.sh/vm-stop.sh, seeded
# SSH) and .bootstrap/bin/m0-driver (make toolchain-m0-driver).
#
# NOTE: the VM's /tmp is a 2G tmpfs — the store root defaults to
# /home/debian (disk-backed); a real bundle's install needs ~2.5GB.
#
# Usage: vm-toolchain-certify.sh <archive-dir> [vm-store-root]
set -eu
DIR=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$DIR/../.." && pwd)
VM="$REPO/.bootstrap/vm"
ARCHIVE=${1:?usage: vm-toolchain-certify.sh <archive-dir> [vm-store-root]}
STORE=${2:-/home/debian/m0-store-real}
ARCHIVE=$(cd "$ARCHIVE" && pwd)

SSH="ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=5 -p 10022 debian@127.0.0.1"
SCP="scp -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P 10022"

# --- ensure the VM is up ---
if [ ! -f "$VM/qemu.pid" ] || ! kill -0 "$(cat "$VM/qemu.pid")" 2>/dev/null; then
  echo "booting qualification VM..."
  sh "$VM/vm-run.sh"
fi
up=0
for _ in $(seq 1 60); do
  if $SSH 'true' >/dev/null 2>&1; then up=1; break; fi
  sleep 5
done
[ "$up" -eq 1 ] || { echo "ERROR: VM ssh never came up" >&2; exit 1; }
echo "vm up"

# --- ship the driver, anchor and archive ---
BUNDLE=$(ls "$ARCHIVE"/*.tar.zst)
BUNDLE_NAME=$(basename "$BUNDLE")
BUNDLE_SIZE=$(stat -c %s "$BUNDLE")
$SCP "$REPO/.bootstrap/bin/m0-driver" \
     "$REPO/.bootstrap/toolchain-keys/anchor.pub" \
     "$ARCHIVE/catalog.toml" "$ARCHIVE/catalog.toml.minisig" \
     "$BUNDLE" debian@127.0.0.1:/tmp/
# Verify every arrival (size-checked for the bundle) before running anything.
$SSH "test -x /tmp/m0-driver && test -f /tmp/anchor.pub && \
      test -f /tmp/catalog.toml && test -f /tmp/catalog.toml.minisig && \
      test \$(stat -c %s /tmp/$BUNDLE_NAME) -eq $BUNDLE_SIZE" \
  || { echo "ERROR: VM arrival verification failed" >&2; exit 1; }
echo "artifacts verified in VM"

# --- run the pipeline in the VM (disk-backed store root) ---
# Capture the exit status explicitly: a `| grep` pipeline would mask it.
vm_out=$($SSH "rm -rf '$STORE' /tmp/m0-archive-real; mkdir -p /tmp/m0-archive-real; \
      mv /tmp/catalog.toml /tmp/catalog.toml.minisig /tmp/$BUNDLE_NAME /tmp/m0-archive-real/; \
      chmod +x /tmp/m0-driver; \
      /tmp/m0-driver /tmp/m0-archive-real '$STORE' \
        \"\$(command -v tar)\" \"\$(command -v zstd)\" /tmp/anchor.pub --probe" 2>&1)
vm_rc=$?
printf '%s\n' "$vm_out" | grep -v '^Warning:' || true
[ "$vm_rc" -eq 0 ] || { echo "ERROR: in-VM pipeline failed (rc=$vm_rc)" >&2; exit "$vm_rc"; }
echo "VM toolchain certification: COMPLETE (vm-stop.sh when done)"
