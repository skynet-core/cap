#!/bin/sh
# Generate a DEVELOPMENT PKI + signing key for the cap toolchain-server.
#
# Two distinct trust materials (do not conflate them):
#   1. X.509 PKI (ECDSA P-256) for TRANSPORT security:
#        - ca.crt/ca.key        root CA (trust anchor for TLS + mTLS)
#        - server.crt/server.key  the server's TLS cert (SAN: localhost,
#                                 127.0.0.1), used for HTTPS
#        - client.crt/client.key  a TRUSTED CLIENT cert for mTLS upload
#                                 authentication (extendedKeyUsage clientAuth)
#   2. ed25519 for ARCHIVE SIGNING (what cap validates):
#        - signing.pem / signing.pub  the catalog-signing keypair
#        - anchor.pub                  32-byte-hex ed25519 public key, the
#                                      value cap embeds as its trust anchor
#                                      (CAP_TOOLCHAIN_ANCHOR_HEX) to verify
#                                      catalog.toml.minisig signatures
#
# This is DEV material only (self-signed CA, short-lived). Production PKI is
# owner infrastructure; the server reads these paths from config/env.
#
# usage: gen-pki.sh [OUT_DIR]   (default: ./certs next to this script)
set -eu

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-"$SCRIPT_DIR/certs"}
mkdir -p "$OUT"
cd "$OUT"

# Wipe any prior material so a re-run is clean and deterministic in shape.
rm -f ca.key ca.crt ca.srl server.key server.csr server.crt server.ext \
      client.key client.csr client.crt client.ext \
      signing.pem signing.pub signing.der anchor.pub

echo "=== X.509 PKI (ECDSA P-256) for TLS + mTLS ==="
# Root CA.
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:prime256v1 -out ca.key
openssl req -x509 -key ca.key -sha256 -days 3650 \
    -subj "/CN=cap-toolchain-dev-CA/O=cap/OU=toolchain-server" -out ca.crt

# Server TLS cert (SAN localhost + 127.0.0.1 so curl/clients verify by name).
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:prime256v1 -out server.key
openssl req -new -key server.key -subj "/CN=localhost/O=cap" -out server.csr
printf 'subjectAltName=DNS:localhost,IP:127.0.0.1\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n' >server.ext
openssl x509 -req -in server.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
    -days 825 -sha256 -extfile server.ext -out server.crt

# Trusted-client cert for mTLS upload authentication.
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:prime256v1 -out client.key
openssl req -new -key client.key -subj "/CN=cap-trusted-client/O=cap" -out client.csr
printf 'keyUsage=critical,digitalSignature\nextendedKeyUsage=clientAuth\n' >client.ext
openssl x509 -req -in client.csr -CA ca.crt -CAkey ca.key \
    -days 825 -sha256 -extfile client.ext -out client.crt

echo "=== ed25519 ARCHIVE-SIGNING key (cap validates against this) ==="
openssl genpkey -algorithm ED25519 -out signing.pem
# Raw 32-byte ed25519 public key = the last 32 bytes of the SPKI DER.
openssl pkey -in signing.pem -pubout -outform DER -out signing.der
tail -c 32 signing.der >signing.pub
od -An -tx1 -v signing.pub | tr -d ' \n' >anchor.pub
rm -f signing.der server.csr client.csr server.ext client.ext

# A bundle-verification helper the upload path can reuse: sha256 of a file.
echo "=== generated in $OUT ==="
ls -1 "$OUT"
echo "--- anchor.pub (cap CAP_TOOLCHAIN_ANCHOR_HEX) ---"
cat anchor.pub; echo
echo "--- verify the chain ---"
openssl verify -CAfile ca.crt server.crt client.crt