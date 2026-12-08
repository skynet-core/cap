# Contracts — cap-cache

## Public boundary
Responsibility: Content-addressed source and artifact cache. Define narrow request/result interfaces in `include/cap/cache/`. Interfaces are specifications, not compiled headers yet.

## Required contract fields
- Request: typed input identity, configuration, target/host context as applicable, cancellation token, provenance.
- Result: typed value or structured diagnostic with code, location, causal chain, remediation.
- Determinism: stable ordering and canonical encoding for persisted/hashed output.
- Ownership: caller owns request; returned artifacts immutable or move-owned; no dangling filesystem or string views.
- IO: injected adapter for filesystem/process/network; no hidden global mutable state.
- Errors: invalid input, missing resource, unsupported capability, integrity failure, cancellation, transient IO.
- Compatibility: version all serialized protocols and files; migrations require ADR and golden fixtures.

## Module-specific invariant
Digest includes toolchain/flags/env/inputs; atomic writes; cache cannot change semantics; pin active artifacts.

## Contract tests
Cache hit/miss, corruption, race, GC during build, env invalidation, module cache isolation.

## Acceptance
Every public API has documented pre/postconditions, unit and integration tests, benchmark for hot paths and explicit failure behavior before implementation is considered complete.

## Exhaustive planned type inventory
See [API.md](API.md). Every type there requires a public contract and verification before merge.

## v1.4 normative additions
All fingerprints include isolation policy and complete toolchain/SDK identities; remote-cache reuse requires strict-mode conformance. Publish verified outputs atomically, reject corrupt hits, explain misses with stable reason codes. Never upload secrets or trust unverified remote results.

## Frozen G3 slice — local store port (M2 D04A/D04B) (2026-12-08)

Ported 2026-12-08 from the M2 reference (`amp.cache.local_store` on
`work/stage2-sdk-review-candidate`) into `cap.cache.local_store`
(local_store.cppm), re-verified against the M2 D04A/D04B contract and
adapted to this tree (cap-core diagnostic/digest/filesystem seams; no
behavior change). Pure synchronous functions over the injected
`IFileSystem`: no process, no network, no synchronization primitives
(ADR-0027 trivially satisfied — nothing async to adapt).

- Blobs (D04A): `store_blob(root, data, fs)` hashes the exact bytes
  (SHA-256 `core::Digest`), writes them atomically at
  `<root>/sha256-<64 lowercase hex>` and returns the digest.
  `load_blob(root, key, fs)` returns owned bytes only after
  recomputing and matching the digest; blob `missing_resource` is an
  empty optional (non-hit), root canonicalization and non-miss read
  errors propagate, and digest or successfully-resolved-alias
  mismatches are `integrity_failure`. Roots must be canonical,
  absolute, non-root, NUL-free, trailing-slash-free; a resolving alias
  is `invalid_input`. Same-key concurrent writers publish identical
  bytes because the key derives from the payload. This is not a
  sandbox: hostile-mutation races, GC, crash durability (parent
  fsync), streaming, size limits, root creation, indexes and cache-hit
  policy are out of scope.
- Action records (D04B): `CachedOutput{bytes, executable}`;
  `store_action_result(root, action_key, outputs, fs)` stores the
  ordered output blobs first, then atomically publishes the v1 record
  at `<root>/action-v1-<lowercase key hex>`; `load_action_result(root,
  action_key, expected_output_count, fs)` validates the record and
  every referenced blob before returning (a missing referenced blob is
  a miss, not corruption). Output counts are 1..4096; invalid counts
  are `invalid_input` (rejected before any filesystem canonicalization).
- Record format v1: 18-byte magic + NUL, big-endian u64 version `1`,
  32 raw key bytes, big-endian u64 output count, per output one
  executable flag byte + 32 digest bytes, then a trailing SHA-256
  checksum over all preceding bytes. The magic is `cap.action-result`
  — renamed from the M2 `amp.action-result` per the ADR-0023 product
  rename; no deployed consumer exists, the layout/version/checksum
  rule are unchanged, and the byte-exact golden in
  tests/action_store_test.cpp is regenerated for the new magic (the M2
  golden was reproduced exactly before the rename, verifying the port).
  The M2 ADR-0013 port must reference this constant.
- Failed publication leaves the prior record untouched (blob writes
  precede the atomic record publish; an injected blob or record write
  failure propagates `transient_io` with the old record intact).
- Deferred (stays proposed inventory): action fingerprints, SQLite
  metadata, GC/leases, cache-hit policy, build integration. The
  fetchers' staging roots hand off to this store in the follow-up G3
  slice (cache-aware fetch + plan wiring, Fixture 2).
