# API and class design — cap-lock

**Purpose:** Deterministic TOML dependency/toolchain/plugin locks.

**Status:** proposed interfaces, except the G2 writer slice (`cap.lock.local`:
`LocalLockPackage`, `render_local_lock`) frozen by the ported
[ADR-0020](../../docs/ADR/0020-workspace-lock-v1.md). No signatures below
should be considered an implemented or ABI-stable API.

## Component and class inventory

| Type | Kind | Planned methods / fields |
|---|---|---|
| `LocalLockPackage` | value (frozen G2 writer slice) | `name, version, workspace_relative_path, manifest_digest, dependencies` — one row per validated workspace member; see ADR-0020 |
| `render_local_lock` | function (frozen G2 writer slice) | canonical workspace-local `cap.lock` v1 TOML writer; pure, borrow-in/owned-out, concurrent-safe; see ADR-0020 |
| `LockModel` | value | `schema_version, packages, edges, checksums` |
| `LockReader` | service | `read(path)->Result<LockModel>` |
| `LockWriter` | service | `write_atomic(lock,path)` |
| `LockValidator` | service | `validate(manifest,resolution,lock)` |
| `LocalResolutionState` | value | `overrides, source fingerprints, effective resolution` |

## Interface and lifecycle contract

- Public request values are immutable or owned; avoid borrowed views that outlive a call.
- Fallible methods return `std::expected<T, Diagnostic>` or a documented error domain.
- Inject filesystem, process, clock, network and store dependencies through narrow interfaces (DIP).
- Interfaces represent one responsibility; concrete adapters implement platform-specific behavior (SRP/ISP).
- No implicit shell commands or untracked mutable process-global state.
- Cancellation, timeouts, resource cleanup, and concurrency safety must be specified for I/O APIs.
- Serialization formats and persisted identifiers are versioned; deterministic ordering is mandatory.

## Invariants

Stable order; --locked forbids changes; --frozen forbids network; local state separate.

## Verification requirements

- **Unit / property tests:** golden TOML, round-trip, collision, schema version, concurrent update.
- **Benchmarks:** large lockfile parse/serialize.
- **Coverage:** >=85% line, >=75% branch where available; >=95% line for critical algorithms.
- **Profiling:** capture baseline, flamegraph or equivalent sample evidence, and regression comparison for hot paths.
- **Sanitizers:** ASan/UBSan, TSan for concurrency, MSan on supported instrumented toolchain; document unsupported combinations.
- **SOLID review:** explain each new public type responsibility, interface segregation, and substitution tests.

## Definition of done

Every public type has an implementation, compile-time API test, negative-path tests, ownership and thread-safety documentation, a contract fixture, and performance evidence where relevant. An inventory entry is not evidence that code exists.
