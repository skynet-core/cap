# ADR-0028 — Managed toolchain bundles (cargo + rustup style)

Status: **proposed** — owner-directed 2026-12-09 on `milestone/linux-pm`.
Extends the frozen ROADMAP decision "Managed downloadable toolchains;
versioned catalog and immutable verified installs" and the `cap-toolchain`
DESIGN/GOALS/ROADMAP (M0–M3, unimplemented: T01–T09 open; only
`cap.toolchain.host` exists). This ADR freezes the architecture; the
`cap-toolchain` API/error-contract freeze (T01) and golden fixtures follow
before implementation (T02+). Supersedes the current "caller supplies the
system toolchain" model for user projects.

## Context

`cap` today requires a caller-supplied system toolchain (`--cc/--cxx/--ar`)
and `cap.toolchain.host` only *probes* those supplied paths (its contract
forbids PATH lookup, download, install or filesystem mutation). The product
owner decided (2026-12-09) that:

- cap must manage **its own toolchain**; the system toolchain is used **only
  to bootstrap** (build cap's managed toolchain) in dev environments, never
  to build user projects;
- the experience must be **cargo-like** (project scaffolding, ergonomic
  project-local commands) plus **rustup-like** (a managed, versioned,
  verified toolchain lifecycle);
- for **dev**, the pipeline must build a toolchain **from source**, pack it,
  sign everything, and emulate download from a **local folder** while running
  the **full** security verification; the same bundles are later published to
  cap's trusted remote toolchain archive.

Verification is deliberately **source-independent**: the client runs an
identical pipeline whether the catalog/bundles come from a local folder now
or the remote archive later, so the whole security path is exercised in dev
before remote infra exists.

## Decision

### 1. Toolchain identity; multiple toolchains (rustup-style)

A toolchain is a compiler distribution identified by
`(family, version, target-triple)` — e.g. `(gcc, 16.2.1, x86_64-linux-gnu)`.
Multiple toolchains coexist. Selection order for a project: an explicit
per-project pin (config/manifest) → the configured default → an error if
neither resolves. A requested toolchain that is not installed is
**auto-provisioned** (installed on demand), matching rustup ergonomics.

### 2. Bundle format

A bundle is a deterministic archive (`.tar.zst`) with a fixed layout:

```
bin/cc  bin/cxx  bin/ar      # the tool executables (bootstrap of a build)
lib/  include/               # runtime + headers the toolchain needs
manifest.toml                # family, version, target, component digests,
                             # source provenance (compiler version, source id)
```

The bundle is content-addressed by the SHA-256 of the archive. Extraction is
**atomic** (stage then rename) and **zip-slip safe** (every entry must
resolve inside the install root; absolute paths, `..` and symlinks escaping
the root are rejected).

### 3. Signed catalog

The catalog is a versioned TOML document listing bundles:

```toml
[[toolchain]]
id = "gcc-16.2.1-x86_64-linux-gnu"
family = "gcc"
version = "16.2.1"
target = "x86_64-linux-gnu"
sha256 = "<bundle digest>"
size = <bytes>
path = "gcc-16.2.1-x86_64-linux-gnu.tar.zst"   # or url for remote
```

The catalog itself is **signed with ed25519** (minisign-style); cap's public
key(s) are the trust anchor. Verification order is strict: **catalog
signature → bundle digest → safe extraction**. A bundle whose digest does not
match the signed catalog entry is rejected (integrity failure). The catalog
and every bundle are versioned; format migrations require an ADR + golden
fixture (per `cap-toolchain/CONTRACTS.md`).

### 4. Immutable content-addressed store

Verified bundles install to an immutable, content-addressed store
(`~/.cap/toolchains/<digest>/`, location configurable). Installs are atomic
and de-duplicated by digest. There is **no PATH fallback**: cap uses a
toolchain only if it is installed and verified in the store. Uninstall removes
a toolchain by digest.

### 5. Source: local folder (dev) → remote archive (future)

In dev the catalog and bundles live in a **local folder**, referenced by a
`file://` URL or plain path (config or flag). The client runs the identical
verification pipeline. Later the same format is served from cap's trusted
remote toolchain archive (signed catalog over HTTPS) with **no client
change**. Offline behavior is explicit: a missing local/remote resource or
unreachable archive yields a structured `transient-io`/`missing-resource`
diagnostic, never a silent fallthrough to the system toolchain.

### 6. Source-build pipeline (dev; produces M0 bundles)

To create a bundle, the dev pipeline: fetches compiler **source** →
configures → **builds from source** (bootstrapped by the system toolchain —
the only place the system toolchain is used) → assembles the bundle layout →
packs (deterministic) → signs → places the catalog + bundle in the local
archive. Building a compiler from source is a large, slow build (hours; large
intermediate artifacts); M0 delivers **one** working bootstrap toolchain end
to end (build → pack → sign → local-fetch → verify → immutable install →
probe). The system toolchain is never used to build user projects.

### 7. Lifecycle API (contract shape)

Narrow, dependency-injected C++26 interfaces (pure domain operations separate
from filesystem/network/process adapters, per `cap-toolchain/DESIGN.md`):
catalog fetch/parse/verify; toolchain install/verify/uninstall; selection and
auto-provision; capability probe reusing `cap.toolchain.host` on the
**installed** tools. Every request carries identity, target/host context, a
cancellation token and provenance; results are a typed value or a structured
diagnostic (code, location, causal chain, remediation). Error classes:
invalid input, missing resource, unsupported capability, integrity failure,
cancellation, transient IO. No hidden global mutable state; IO via injected
adapters.

### 8. Security fixtures (mandatory, from DESIGN/CONTRACTS)

Tampered archive (digest/signature mismatch); zip-slip (path traversal);
interrupted download (resume + atomicity); unsupported sanitizer/target;
offline install (missing cache → explicit failure); concurrent installs
(atomicity, no partial state). These are golden fixtures required before the
lifecycle is considered complete.

## Milestones (cap-toolchain ROADMAP)

- **M0 — bootstrap bundle:** source-build + pack + sign one toolchain; local
  folder source; full verification; immutable install; probe via
  `cap.toolchain.host`. Proves the pipeline end to end.
- **M1 — catalog:** signed catalog schema, fetch, signature/digest verify,
  selection, default + pin.
- **M2 — install lifecycle:** full install/verify/uninstall, multiple
  toolchains, per-project pin, auto-provision, concurrent-install safety.
- **M3 — target capabilities:** compiler capability probes, SDK/system
  library resolution against the selected toolchain.

## Consequences

- cap provisions and uses **its own** toolchain for user projects; the system
  toolchain is bootstrap-only. This removes the required `--cc/--cxx/--ar`
  flags (resolved from the selected/installed toolchain; see the CLI config
  seam tracked separately).
- This is a **large, security-critical** feature (supply-chain trust). It is
  multi-milestone; the negative/security fixtures are gating, not optional.
- **Packaging:** the default toolchain is expected to be fetched on demand
  from the archive (rustup model), **not** bundled inside the `.deb/.rpm`
  (which would be large and implicate GCC's GPL-3 directly in the package
  payload). README/packaging must be updated to match. (Open question 3.)
- The frozen 1.0.0 release (which requires a system toolchain) remains the
  verified fallback; this work is the **next** milestone, not a 1.0.0 change.

## Open questions (M0 blockers — owner decisions)

1. **Compiler family for M0:** GCC (what cap builds with today and
   `host.cppm` probes) vs clang/LLVM (the roadmap's "LLVM bundle") vs both?
   "Multiple toolchains, compile from source" does not yet name the family.
2. **Source provenance:** where the compiler source comes from (official
   upstream tarball + pinned commit, or a cap mirror) and the exact
   version/target of the first bootstrap bundle.
3. **Default distribution:** on-demand download (recommended) vs bundling a
   default toolchain in the release package.
4. **Signing key management:** where the ed25519 signing key lives, how the
   public trust anchor is distributed/verified, and rotation.

### Decisions (2026-12-09, owner)

1. **Resolved — GCC first** for M0; clang/LLVM is a later milestone.
2. **Resolved — upstream GCC tarball + commit pin.** Bundles are built from
   official upstream release tarballs (stable releases only) with the exact
   source commit recorded in the bundle manifest; no cap mirror.
3. *Still open* (affects release packaging, not the M0 local-folder
   pipeline); the distribution model above (on-demand download from the
   owner's archive, rustup model) stands unless the owner changes it.
4. **Resolved — dev: local keypair.** For development, a local ed25519
   keypair is generated and its public key embedded in cap; bundles are
   signed locally and downloaded from a local folder through the full
   verification path. **Before the first public release**, the private key
   moves to GitHub CI secrets and signing happens in CI. Rotation policy
   (backup trust anchor / dual-signed transition catalogs) is deferred with
   the CI migration.