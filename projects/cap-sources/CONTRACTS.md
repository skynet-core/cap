# Contracts — cap-sources

## Public boundary
Responsibility: Dependency source adapters. Define narrow request/result interfaces in `include/cap/sources/`. Interfaces are specifications, not compiled headers yet.

## Required contract fields
- Request: typed input identity, configuration, target/host context as applicable, cancellation token, provenance.
- Result: typed value or structured diagnostic with code, location, causal chain, remediation.
- Determinism: stable ordering and canonical encoding for persisted/hashed output.
- Ownership: caller owns request; returned artifacts immutable or move-owned; no dangling filesystem or string views.
- IO: injected adapter for filesystem/process/network; no hidden global mutable state.
- Errors: invalid input, missing resource, unsupported capability, integrity failure, cancellation, transient IO.
- Compatibility: version all serialized protocols and files; migrations require ADR and golden fixtures.

## Module-specific invariant
Source identities immutable after resolution; credentials external; path deps never published as unresolved references.

## Contract tests
Git branch pin, private SSH, checksum mismatch, offline fetch, source alias collisions.

## Acceptance
Every public API has documented pre/postconditions, unit and integration tests, benchmark for hot paths and explicit failure behavior before implementation is considered complete.

## Exhaustive planned type inventory
See [API.md](API.md). Every type there requires a public contract and verification before merge.

## Frozen G2 slice — source adapters and fetch pipeline (2026-12-08)

The G2 fetch slice acquires resolved dependencies over the awaitable
process contract (cap.core.process, ADR-0027). Frozen here before
implementation:

- `ISourceFetcher` (injected interface): fetches one resolved dependency
  into the content-addressed local store (the G3 cache integration point)
  and returns the verified digest. Refined 2026-12-08 before the git
  slice: the interface exposes `fetch_async(request, stop)` returning a
  coroutine awaitable yielding `Result<FetchResult>` (ADR-0027 async I/O
  boundary); the path implementation completes eagerly (bounded local
  file I/O), process-based implementations suspend on the process
  waiter. Callers that are not coroutines may poll `await_ready()` and
  take the result with `await_resume()`; the awaitable owner must not
  destroy the operation while an underlying detached waiter might still
  be unwinding — the G3 executor owns that quiescence, and G2 tests
  retain awaitables until exit. A completed process-backed operation
  retains a session↔driver-frame reference cycle by design: the frame
  keeps the session alive across the completion notify→resume→destroy
  cascade (the resuming thread must never trigger destruction of the
  frame it is resuming). The G3 executor must break the cycle at a
  quiescent point (an explicit release arrives with the store). No
  hidden globals; adapters are constructed per runner instance and
  injected (DIP).
- Tree digest v1 (`tree_digest`): canonical content digest of a
  directory tree — the bytes are the concatenation, over all regular
  files in unsigned bytewise lexicographic order of workspace-relative
  path, of an 8-byte little-endian path-length, the UTF-8 path bytes,
  an 8-byte little-endian content-length and the content bytes; the
  digest is SHA-256 of that buffer. Empty directories contribute
  nothing; an empty tree digests as SHA-256 of the empty buffer. A
  top-level entry named `.git` is excluded: VCS metadata (reflogs,
  config, object packing) differs between clones of the same commit,
  so content addressing covers the checkout, not the metadata
  directory; nested entries named `.git` are treated as content (the
  G2 fetcher does not materialize submodules). The whole-tree buffer
  is a G2 simplification (fixture-scale trees); a streaming revision
  arrives with the G3 store. Directory traversal reads through the
  injected filesystem; non-regular entries fail with the filesystem
  diagnostic (fail closed). Callers guarantee the root's containment;
  nested alias audits are the G3 projector's job.
- Path source: canonicalize the declared workspace-relative path, reject
  any escape from the workspace root (containment per the ADR-0020 suffix
  grammar), and hash the exact member manifest and tree bytes per the
  lock/checksum rules.
- Git source: invoke the pinned git CLI as a direct-argv process through
  `run_async` (never a shell, per the cap-core process contract); resolve
  the declared rev (commit/tag/branch) to an immutable full commit SHA —
  FEATURE-CATALOG's "resolved to immutable revision"; checkout into the
  fetch store; an unresolvable rev is `missing_resource`. Each operation
  clones into its own staging root (`mkdtemp`); the resolved SHA is
  validated as a plain 40/64-hex commit identifier before checkout
  (malformed output is `integrity_failure`); the checked-out tree is
  verified via tree digest v1 (`.git` excluded) and published as
  `FetchResult::tree_digest`. The staging root is removed on failure and
  kept on success until the G3 store takes over artifact placement.
- Registry source (read-only): HTTP(S) GET against a registry base URL,
  exercised against a local fixture server only (no real registry, no
  production credentials); artifacts are verified against declared
  digests; transport failures are `transient_io`; digest mismatch is
  `integrity_failure`; no plaintext fallback. Frozen 2026-12-08 for the
  client slice: `SourcePin` carries the optional declared artifact
  `digest` (required by the registry fetcher — absent is
  `invalid_input`); the artifact URL is
  `<registry>/<name>/<version>/artifact` with the curl CLI fetched as a
  direct-argv process through `run_async` (`--fail --silent
  --show-error --output <staging>/artifact`); the downloaded bytes are
  read through the injected filesystem, hashed and compared with the
  declared digest; the verified outcome publishes `artifact_path` (the
  pid-scoped staging file, kept until the G3 store takes over) and
  `artifact_digest`. curl nonzero exit or timeout is `transient_io`
  (stderr is not embedded); a malformed digest never falls back to
  trust.
- Every fetch verifies its digest before the artifact counts as available
  (goal acceptance fixture); `StopToken` cancellation terminates in-flight
  processes and closes transfers; partial downloads are never published.
- Determinism: store layout and artifact naming are versioned and
  canonical; repeated fetches of identical inputs produce byte-identical
  store entries.
- Out of scope for this slice: authentication beyond fixture patterns,
  registry publishing, plugin-mediated library imports (ADR-0010), cache
  garbage collection (G3).

## Frozen G3 slice — fetch orchestration (2026-12-08)

The first G3 increment composes the G2 fetchers into one pipeline stage:
the `cap.sources.coordinator` module (coordinator.cppm) exposes
`fetch_all(requests, dispatch, stop) -> FetchAllAwaitable` yielding
`Result<std::vector<FetchOutcome>>`. Frozen here before implementation:

- Input: one `FetchRequest` per EXTERNAL dependency (pin kind Path, Git
  or Registry). Workspace-kind dependencies are in-tree members and
  never reach `fetch_all` — the lock projector (cap.lock.project) covers
  members; the caller (future CLI/plan wiring) filters them out of
  resolved-dependency lists. The request list is copied into the driver
  frame (the caller's span need not outlive the operation); the stop
  token must outlive it (the fetcher rules).
- Registry verification input: the caller fills `SourcePin.digest` (from
  the registry index or a lock side-table); the coordinator passes pins
  through verbatim and never invents or default digests.
- Dispatch: `FetchDispatch` injects one borrowed `ISourceFetcher` per
  kind; all must outlive every operation started with the dispatch. A
  requested kind without a fetcher is `invalid_input` naming the
  dependency.
- Semantics: sequential, in request order (the parallel DAG arrives
  with the M2 scheduler port — fixture 7); fail-fast: the first failed
  fetch publishes its diagnostic verbatim and the operation yields
  `unexpected` (no partial success — the fixture 6 negative-suite
  rule); an empty request list succeeds with zero outcomes. Cancellation
  is observed at the first fetcher entry (each fetcher checks the stop
  token), yielding `cancellation`.
- Composition: the driver is a coroutine that co_awaits each fetcher's
  awaitable in turn (ADR-0027 async I/O boundaries); `FetchAllAwaitable`
  is single-use, polls without a coroutine frame and parks through the
  same lock-free EventFlag protocol. The owner-destroy quiescence rule
  and the completed-operation session↔driver-frame cycle rule are
  exactly those of the G2 fetchers: the G3 executor owns quiescence and
  breaks the cycle at a quiescent point.
- `FetchOutcome`: `{name, pin kind, verified FetchResult}`; output order
  equals request order. No fetcher state is shared between requests;
  each fetch's staging lifecycle belongs to its fetcher.

### fetch_cached refinement (2026-12-08, G3 slice 3)

`cap.sources.coordinator` additionally exposes
`fetch_cached(store_root, requests, dispatch, fs, stop) ->
FetchAllAwaitable`: cache-aware orchestration over the same sequential
fail-fast rules, caching registry artifacts in the CAS
(`cap.cache.local_store`; module dependency cap-sources → cap.cache
declared here). Frozen before implementation:

- Registry pins only: the CAS key is the pin's declared artifact
  `digest`; a registry pin without one is `invalid_input` (the same
  rule as the registry fetcher, checked before any cache access).
- Cache hit: `load_blob` returns the verified bytes (digest recomputed
  by the store); no fetch runs; the outcome publishes
  `artifact_digest` = the key and `artifact_path` = the CAS blob path
  (`<store_root>/sha256-<hex>`). A corrupted entry yields the store's
  `integrity_failure` verbatim and fails the operation before any
  artifact is reported (Fixture 2 rule: corrupted cache fails loudly,
  never silently re-fetches).
- Cache miss: the registry fetcher runs (staged artifact, verified
  digest); the staged bytes are read through the injected filesystem
  and published with `store_blob`; on success the staging root is
  removed (the store takes over placement) and the outcome repoints
  `artifact_path` at the CAS blob. A store failure publishes
  `transient_io` verbatim and keeps the staging root for inspection.
- Path and Git pins pass through uncached (path sources are in-tree
  bounded local I/O; the git identity→tree cache needs the tree
  materialization contract that arrives with the plan-wiring slice —
  deferred with this rationale, not waived).
- Empty request lists succeed with zero outcomes; stop cancellation is
  observed at the first fetcher entry; the owner-destroy quiescence and
  session↔frame cycle rules are exactly `fetch_all`'s.
