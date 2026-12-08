# Contracts — cap-lock

## Public boundary
Responsibility: TOML lockfiles and frozen mode. Define narrow request/result interfaces in `include/cap/lock/`. Interfaces are specifications, not compiled headers yet.

## Required contract fields
- Request: typed input identity, configuration, target/host context as applicable, cancellation token, provenance.
- Result: typed value or structured diagnostic with code, location, causal chain, remediation.
- Determinism: stable ordering and canonical encoding for persisted/hashed output.
- Ownership: caller owns request; returned artifacts immutable or move-owned; no dangling filesystem or string views.
- IO: injected adapter for filesystem/process/network; no hidden global mutable state.
- Errors: invalid input, missing resource, unsupported capability, integrity failure, cancellation, transient IO.
- Compatibility: version all serialized protocols and files; migrations require ADR and golden fixtures.

## Module-specific invariant
Stable ordering; atomic rewrite; --locked rejects edits; --frozen forbids network; toolchain separate lock.

## Frozen writer slice (ADR-0020 ported 2026-12-08, goal G2)
The first implemented slice is the pure named module `cap.lock.local`
(C++20 named modules compiled in C++26 mode): a canonical workspace-local
`cap.lock` v1 writer with no filesystem, process, network, reader,
resolution, CLI, install, toolchain/plugin-lock or bootstrap
responsibilities. Its exported surface is `cap::lock::LocalLockPackage`
and `cap::lock::render_local_lock(workspace_manifest_digest,
mixed_root_name, packages)`: inputs are borrowed synchronously and must
remain unchanged until return; the result is owned canonical TOML or
`invalid_input`; only `std::bad_alloc` and `std::length_error` may escape;
independent calls run concurrently with no shared state. The exact schema
wording, identity spelling, byte rules, validation limits and negative
cases are normatively specified by
[ADR-0020](../../docs/ADR/0020-workspace-lock-v1.md); this module
implements exactly that slice. Reader, projector, resolver and CLI
consumers remain specification until their own frozen slices.


## Contract tests
Round trip, lock merge, concurrent writes, source replacement, frozen missing cache.

## Acceptance
Every public API has documented pre/postconditions, unit and integration tests, benchmark for hot paths and explicit failure behavior before implementation is considered complete.

## Exhaustive planned type inventory
See [API.md](API.md). Every type there requires a public contract and verification before merge.

## Projector refinement — external dependencies are not v1 edges (2026-12-08, G3)

`project_workspace_lock` records only workspace-member edges: a declared
dependency whose name matches a member's `[package].name` becomes a lock
`dependencies` edge; a name that matches no member (an external git /
registry / non-member path declaration) never enters the v1 lock —
consistent with ADR-0020's "external sources ... out of the v1 subset"
and with the resolver's shadowing rule (an external declaration named
like a member fails resolution before projection). Self/duplicate/cycle
validation of the remaining member edges is unchanged; the ADR-pinned
golden fixture is unaffected (its only edge is a member edge), and the
projector test's former non-member-name rejection pin is replaced by
the filtering pin in the same slice. External
version pinning in the lock (rebuild reproducibility beyond a
deterministic fixture index) is a future ADR amendment, not a G3
fixture requirement.
