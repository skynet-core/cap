# API and class design — cap-sources

**Purpose:** Registry/Git/path/workspace source acquisition.

**Status:** proposed interfaces, except the frozen G2 slice below (see
CONTRACTS.md "Frozen G2 slice"). No signatures below should be considered an
implemented or ABI-stable API.

## Component and class inventory

| Type | Kind | Planned methods / fields |
|---|---|---|
| `SourcePinKind` | enum (frozen G2) | `Path, Git, Registry` — workspace members live in-tree and are not fetched |
| `SourcePin` | value (frozen G2) | `kind, path, git_url, git_rev, registry, version, digest` (optional declared artifact digest — registry verification input) |
| `FetchRequest` | value (frozen G2) | `name, pin` |
| `FetchResult` | value (frozen G2) | `manifest_digest` (optional) — SHA-256 of the exact member manifest bytes (ADR-0020 checksum input); `tree_digest` (optional) — canonical tree digest v1 of checked-out content (git fetches); `artifact_path` + `artifact_digest` (optional) — verified staging artifact and its content digest (registry fetches) |
| `FetchAwaitable` | awaitable (frozen G2) | `await_ready(), await_suspend(), await_resume()` — single-use; polls without a coroutine frame; owner-destroy quiescence owned by the G3 executor |
| `ISourceFetcher` | interface (frozen G2) | `fetch_async(request, stop) -> FetchAwaitable` — awaitable-first per ADR-0027 |
| `PathSourceFetcher` | adapter (frozen G2) | containment-validated path fetch, eager completion; Git/Registry pins unsupported in this fetcher |
| `GitSourceFetcher` | adapter (frozen G2) | clone → `rev-parse --verify <rev>^{commit}` → checkout → tree-digest verification over `run_async` (direct-argv git CLI); per-operation pid-scoped staging root; non-git pins unsupported |
| `RegistrySourceFetcher` | adapter (frozen G2) | curl GET `<registry>/<name>/<version>/artifact` over `run_async` (direct-argv, fixture-registry tested); sha256 verification against the pin's declared digest; transport failure `transient_io`, mismatch `integrity_failure`; pid-scoped staging file |
| `tree_digest` | function (frozen G2) | canonical tree digest v1 (length-framed sorted records, SHA-256); top-level `.git` excluded (VCS metadata is not content); alias/dangling/non-regular entries fail closed |
| `IPackageSource` | interface | `resolve(request), fetch(identity)->SourceTree` |
| `RegistrySource` | adapter | `metadata(), download_verified()` |
| `GitSource` | adapter | `resolve_ref(), fetch_commit()` |
| `PathSource` | adapter | `snapshot(path)` |
| `WorkspaceSource` | adapter | `resolve_member(name)` |
| `SourceManager` | service | superseded by the frozen G3 slice below (`fetch_all` free function + `FetchDispatch`) |
| `fetch_all` | service (frozen G3) | `fetch_all(requests, dispatch, stop) -> FetchAllAwaitable` — sequential fail-fast fetch of external deps over the G2 fetchers; workspace members never arrive; see CONTRACTS.md "Frozen G3 slice" |
| `fetch_cached` | service (frozen G3) | `fetch_cached(store_root, requests, dispatch, fs, stop) -> FetchAllAwaitable` — cache-aware fetch: registry artifacts in the CAS keyed by the declared digest (hit = verified blob, no fetch; miss = fetch → verify → store → staging handoff; corrupted entry = `integrity_failure` before any artifact); path/git pass through uncached; see CONTRACTS.md "fetch_cached refinement" |
| `FetchDispatch` | value (frozen G3) | `path, git, registry` — borrowed per-kind fetcher pointers |
| `FetchOutcome` | value (frozen G3) | `name, kind, result` — verified fetch outcome in request order |
| `FetchAllAwaitable` | awaitable (frozen G3) | single-use, frame-free polling, EventFlag park; G2 ownership rules apply |

## Interface and lifecycle contract

- Public request values are immutable or owned; avoid borrowed views that outlive a call.
- Fallible methods return `std::expected<T, Diagnostic>` or a documented error domain.
- Inject filesystem, process, clock, network and store dependencies through narrow interfaces (DIP).
- Interfaces represent one responsibility; concrete adapters implement platform-specific behavior (SRP/ISP).
- No implicit shell commands or untracked mutable process-global state.
- Cancellation, timeouts, resource cleanup, and concurrency safety must be specified for I/O APIs.
- Serialization formats and persisted identifiers are versioned; deterministic ordering is mandatory.

## Invariants

Git revisions immutable; credentials never serialized; path traversal blocked.

## Verification requirements

- **Unit / property tests:** private git, offline cache, commit pin, source checksum, malicious archive.
- **Benchmarks:** parallel fetch and checkout latency.
- **Coverage:** >=85% line, >=75% branch where available; >=95% line for critical algorithms.
- **Profiling:** capture baseline, flamegraph or equivalent sample evidence, and regression comparison for hot paths.
- **Sanitizers:** ASan/UBSan, TSan for concurrency, MSan on supported instrumented toolchain; document unsupported combinations.
- **SOLID review:** explain each new public type responsibility, interface segregation, and substitution tests.

## Definition of done

Every public type has an implementation, compile-time API test, negative-path tests, ownership and thread-safety documentation, a contract fixture, and performance evidence where relevant. An inventory entry is not evidence that code exists.
