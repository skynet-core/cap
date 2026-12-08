# API and class design — cap-resolver

**Purpose:** Version/feature solving and override precedence.

**Status:** proposed interfaces, except the frozen G2 slice (`cap.resolver`:
SemVer + source-pinned resolution, see CONTRACTS.md "Frozen G2 slice"). No
signatures below should be considered an implemented or ABI-stable API.

## Component and class inventory

| Type | Kind | Planned methods / fields |
|---|---|---|
| `Version` | value (frozen G2) | SemVer 2.7.0: `parse()`, `to_string()`, precedence operators (build metadata ignored for precedence) |
| `Requirement` | value (frozen G2) | `parse()`, `matches(Version)`; frozen token subset `* = ^ ~ > >= < <=` + conjunctions |
| `SourceKind` | enum (frozen G2) | `Workspace, Path, Git, Registry` |
| `Dependency` | value (frozen G2) | `name, kind, requirement, path, git_url, git_rev, registry` |
| `Candidate` | value (frozen G2) | `name, version` — injected candidate index entries |
| `ResolvedDependency` | value (frozen G2) | `name, version (optional), kind, path, git_url, git_rev, registry` — input-order output entries |
| `resolve` | function (frozen G2) | `(dependencies, workspace_members, candidates) -> Result<vector<ResolvedDependency>>`; pure, concurrent-safe |
| `VersionRequirement` | value | `parse(), matches(version)` |
| `PackageResolver` | service | `resolve(request,source_index)->Result<Resolution>` |
| `FeatureResolver` | service | `unify(package_graph,requested)->FeatureGraph` |
| `OverrideResolver` | service | `effective(cli,local,workspace,registry)->Overrides` |
| `ConflictExplainer` | service | `explain(incompatibility)->Diagnostic` |
| `Resolution` | value | `resolved package ids, features, dependency edges` |

## Interface and lifecycle contract

- Public request values are immutable or owned; avoid borrowed views that outlive a call.
- Fallible methods return `std::expected<T, Diagnostic>` or a documented error domain.
- Inject filesystem, process, clock, network and store dependencies through narrow interfaces (DIP).
- Interfaces represent one responsibility; concrete adapters implement platform-specific behavior (SRP/ISP).
- No implicit shell commands or untracked mutable process-global state.
- Cancellation, timeouts, resource cleanup, and concurrency safety must be specified for I/O APIs.
- Serialization formats and persisted identifiers are versioned; deterministic ordering is mandatory.

## Invariants

Overrides precede normal resolution; local overrides do not mutate committed lock.

## Verification requirements

- **Unit / property tests:** diamond graph, cycles, conflict explanation, optional/dev feature scopes, override precedence.
- **Benchmarks:** large dependency graph resolution.
- **Coverage:** >=85% line, >=75% branch where available; >=95% line for critical algorithms.
- **Profiling:** capture baseline, flamegraph or equivalent sample evidence, and regression comparison for hot paths.
- **Sanitizers:** ASan/UBSan, TSan for concurrency, MSan on supported instrumented toolchain; document unsupported combinations.
- **SOLID review:** explain each new public type responsibility, interface segregation, and substitution tests.

## Definition of done

Every public type has an implementation, compile-time API test, negative-path tests, ownership and thread-safety documentation, a contract fixture, and performance evidence where relevant. An inventory entry is not evidence that code exists.
