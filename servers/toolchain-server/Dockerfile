# syntax=docker/dockerfile:1
# cap toolchain-server — multi-stage build.
#
# Builder: rust:1.100 (bookworm). The ring crypto backend is pure Rust, so
# there is NO OpenSSL build/runtime dependency (unlike a native-tls server).
# Runtime: debian:13-slim (glibc 2.41, the repo's qualified target) + libgcc-s1
# (the only extra shared lib a Rust release binary needs beyond glibc).
#
# SECURITY: certs/keys and the archive storage are mounted at RUNTIME, never
# baked into the image (.dockerignore excludes pki/certs and target/).

# ---- Build stage ----
FROM rust:1.100 AS build
WORKDIR /build
# Manifests + source; --locked builds exactly the committed Cargo.lock.
COPY Cargo.toml Cargo.lock ./
COPY src ./src
RUN cargo build --release --locked

# ---- Runtime stage ----
FROM debian:13-slim
RUN apt-get update \
    && apt-get install -y --no-install-recommends libgcc-s1 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /build/target/release/toolchain-server /usr/local/bin/toolchain-server

# Config via env (dev defaults; override + mount certs/storage at runtime):
#   TOOLCHAIN_STORAGE       archive dir (mounted, writable)
#   TOOLCHAIN_SERVER_CERT   TLS cert PEM (mounted)
#   TOOLCHAIN_SERVER_KEY    TLS key PEM (mounted)
#   TOOLCHAIN_CLIENT_CA     mTLS client CA PEM (mounted)
#   TOOLCHAIN_SIGNING_KEY   ed25519 catalog-sign key PEM (mounted)
ENV TOOLCHAIN_STORAGE=/srv/toolchain-archive \
    TOOLCHAIN_SERVER_CERT=/etc/toolchain-server/server.crt \
    TOOLCHAIN_SERVER_KEY=/etc/toolchain-server/server.key \
    TOOLCHAIN_CLIENT_CA=/etc/toolchain-server/ca.crt \
    TOOLCHAIN_SIGNING_KEY=/etc/toolchain-server/signing.pem \
    TOOLCHAIN_LISTEN=0.0.0.0:8443 \
    TOOLCHAIN_UPLOAD_LISTEN=0.0.0.0:8444
EXPOSE 8443 8444
# Bind to >1024 ports, so an unprivileged user suffices.
USER 65534:65534
ENTRYPOINT ["/usr/local/bin/toolchain-server"]