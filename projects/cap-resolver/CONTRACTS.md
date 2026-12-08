# Contracts — cap-resolver

## Public boundary
Responsibility: Dependency and feature solving. Define narrow request/result interfaces in `include/cap/resolver/`. Interfaces are specifications, not compiled headers yet.

## Required contract fields
- Request: typed input identity, configuration, target/host context as applicable, cancellation token, provenance.
- Result: typed value or structured diagnostic with code, location, causal chain, remediation.
- Determinism: stable ordering and canonical encoding for persisted/hashed output.
- Ownership: caller owns request; returned artifacts immutable or move-owned; no dangling filesystem or string views.
- IO: injected adapter for filesystem/process/network; no hidden global mutable state.
- Errors: invalid input, missing resource, unsupported capability, integrity failure, cancellation, transient IO.
- Compatibility: version all serialized protocols and files; migrations require ADR and golden fixtures.

## Module-specific invariant
Overrides resolved before graph; explicit precedence; no secret leakage; no silently committed local override.

## Contract tests
Conflicts, diamond deps, optional feature activation, dev-only isolation, overrides of multiple sources.

## Acceptance
Every public API has documented pre/postconditions, unit and integration tests, benchmark for hot paths and explicit failure behavior before implementation is considered complete.

## Exhaustive planned type inventory
See [API.md](API.md). Every type there requires a public contract and verification before merge.

## Frozen G2 slice — SemVer and source-pinned resolution (2026-12-08)

The first implemented slice is the pure named module `cap.resolver`
(C++20 named modules compiled in C++26 mode): SemVer parsing/comparison,
requirement matching and per-dependency resolution. No filesystem,
process, network or registry access: candidate versions and workspace
membership are injected by the caller (DIP). Feature unification,
cross-dependency constraint propagation and override precedence remain
specification until their own frozen slices; this slice resolves each
dependency independently, in declaration order.

### SemVer (`cap::resolver::Version`)

- `Version::parse` accepts SemVer 2.7.0: `MAJOR.MINOR.PATCH`, optional
  `-PRERELEASE` and `+BUILD`. Numeric identifiers have no leading zeros
  (a leading zero is `invalid_input`); pre-release identifiers are
  nonempty, dot-separated, alphanumeric-or-hyphen; build identifiers the
  same. Anything else is `invalid_input` with a stable reason; the raw
  input never appears in diagnostics.
- Precedence per SemVer 2.7.0 §11: numeric comparison; pre-release ranks
  below the associated release; dot-separated identifiers compare
  numerically when both are numeric, otherwise by ASCII; a shorter
  pre-release set ranks lower when all shared identifiers are equal;
  build metadata is ignored for precedence. `to_string` renders the
  canonical encoding including the original build metadata.
- Comparison operators (`==`, `<=>`, `!=`, `>`, `<=`, `>=`) implement
  precedence; they never throw.

### Requirement subset (`cap::resolver::Requirement`)

Frozen grammar (the repository had no pinned syntax; this is the minimal
deterministic subset for the release fixture):

- Tokens: `*` (any version); `=X.Y.Z`, `^X.Y.Z`, `~X.Y.Z`; and the
  comparisons `>X.Y.Z`, `>=X.Y.Z`, `<X.Y.Z`, `<=X.Y.Z` where each
  `X.Y.Z` is a full SemVer core (pre-release optional).
- A requirement is one token or a comma-separated conjunction of tokens
  (AND semantics, any order). Whitespace around tokens and commas is
  ignored; interior whitespace is `invalid_input`.
- Caret follows Cargo semantics: `^1.2.3` is `>=1.2.3, <2.0.0`;
  `^0.2.3` is `>=0.2.3, <0.3.0`; `^0.0.3` is `>=0.0.3, <0.0.4`.
- Tilde: `~X.Y.Z` is `>=X.Y.Z, <X.(Y+1).0`.
- Pre-release matching: a version with a pre-release matches only if the
  requirement contains an explicit pre-release token whose comparison
  includes it; otherwise pre-release versions never match (Cargo
  semantics). `*` matches release versions only.
- `Requirement::parse` returns `invalid_input` with a stable reason for
  any other input; `matches` never throws.

### Resolution inputs and outputs

- `SourceKind`: `Workspace` (member name), `Path` (declared relative
  path), `Git` (url + declared rev; immutable revision resolution is the
  fetch layer's job, not the resolver's), `Registry` (registry name +
  SemVer requirement resolved against injected candidates).
- `Dependency`: name, `SourceKind`, and the source fields plus the
  requirement text (registry and workspace dependencies carry a SemVer
  requirement; path and git dependencies pin directly and carry no
  version requirement in this slice — a version on a path/git dependency
  is `invalid_input`).
- `resolve(dependencies, workspace_members, candidates)`:
  - Workspace dependencies must name a member (else `missing_resource`);
    the resolution carries the member name; a dependency shadowing a
    member name from an external source is `integrity_failure`
    (workspace members are authoritative).
  - Path dependencies pass the declared path through verbatim (the
    writer/fetch layers validate containment).
  - Git dependencies pass url + declared rev through verbatim.
  - A dependency name appearing more than once is `invalid_input` (all
    source kinds).
  - Registry dependencies select the highest candidate version matching
    the requirement for that name; no match is `missing_resource`;
    duplicate `(name, version)` candidates are `invalid_input`; an empty
    candidate set for a needed name is `missing_resource`.
  - Output preserves input declaration order exactly; each entry carries
    the resolved version (registry), the source pin and the name. The
    function is pure: identical inputs produce byte-identical output, and
    independent calls may run concurrently with no shared state.
  - Diagnostics: `invalid_input`, `missing_resource` or
    `integrity_failure` with `severity=error`, a stable reason naming the
    dependency name and requirement text (declared identities are part of
    actionable diagnostics), and a one-line remedy. Only
    `std::bad_alloc`/`std::length_error` may escape.
