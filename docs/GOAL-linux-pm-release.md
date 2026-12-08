# Goal: first working package-manager release on Linux

Status: **frozen 2026-12-08** on branch `milestone/linux-pm` (base: CAP public
lineage tip `9facef1`). This document is the frozen request and acceptance
criteria for the release milestone; task dispatch must not exceed this scope
without an explicit amendment approved by a human.

## Mission

Ship the first release of CAP that works as a **package manager** — not only a
build engine — on **Linux x86-64**: it resolves and fetches declared
dependencies, freezes them in a verified lockfile, builds native targets from
the frozen graph, runs consumer tests, and installs artifacts. Packaging, CI
and the prerelease pipeline already exist (see `RELEASE-PACKAGING.md`); this
goal fills the product gap and passes the quality gates below on the exact
candidate commit.

Platform scope follows [ADR-0025](ADR/0025-native-platform-support.md): Linux
x86-64 only for this release. Linux arm64 and FreeBSD remain the next
qualification targets; macOS/Windows stay design targets.

## Frozen scope

### In scope

- **Resolution and sources** (`cap-resolver`, `cap-sources`): SemVer
  resolution over git, local path, workspace and read-only registry sources.
  Registry support is client-side only, tested against a local fixture
  registry server; no real registry, no credentials handling beyond fixture
  auth patterns already specified.
- **Deterministic lockfile** (`cap-lock`): workspace-wide TOML lock with exact
  resolved versions, source identities and digests. The writer contract is
  ported from the private lineage (`docs/ADR/0020-workspace-lock-v1.md` on
  `work/m3-local-lock`) and re-frozen on this lineage before implementation.
- **Verified fetch and cache**: digest-verified download/extraction, local
  content-addressed cache of fetched sources and build results. The M2
  reference implementation (`work/stage2-sdk-review-candidate`: CAS blobs,
  action records, action keys, depfile scanning, DAG freeze/validate,
  scheduling) is the porting source, but must be re-verified and adapted to
  [ADR-0027](ADR/0027-lock-free-coroutine-concurrency.md) before merge; code
  from that lineage is unreviewed and is not trusted as-is.
- **Native build** (existing M1 behavior preserved): standalone, multi-bin,
  static library, workspace, target selection, named modules, system
  libraries, exact `compile_commands.json` export.
- **`cap install`**: standalone/system installation per
  [ADR-0008](ADR/0008-system-linkage-and-standalone-install.md).
- **`cap test`** (`cap-test`): discovery and execution of `*_test.cpp`
  targets including platform/architecture-suffixed sources, per-target
  reporting, non-zero exit on failure, workspace-wide selection.
- **Quality gates below**, packaging for Linux x86-64 (`.deb`, `.rpm`,
  `.tar.gz`), develop prerelease, and stable release through the existing
  approval flow.

### Out of scope (deferred, not waived)

- Registry server implementation and authenticated publishing (M5).
- Library import plugins, `cap-plugin`/`cap-plugin-sdk`, Lua build scripts.
- VS Code extension, remote execution, `ampd`/daemon, web trace viewer.
- Stage-2 self-hosting (`make self-host` stays an explicit failure until a
  later milestone); the release checklist item covering it is deferred by
  this goal with recorded rationale, not silently dropped.
- Linux arm64, FreeBSD, macOS, Windows qualification.
- Shared/dylib library modes, header-only modes, workspace `install` of
  dependencies into user projects.

## Non-negotiable quality requirements (release gates)

These four requirements are frozen by the product owner on 2026-12-08 and
bind every module in the release, on the exact candidate commit:

1. **C++20 coroutines at asynchronous boundaries.** Every async I/O operation
   (process spawn/wait, fetch/download, filesystem work on build/fetch paths,
   scheduler admission/completion) is exposed as a coroutine awaitable per
   [ADR-0027](ADR/0027-lock-free-coroutine-concurrency.md). No blocking waits
   on scheduler or worker threads.
2. **Absolute lock-free synchronization.** No `std::mutex`,
   `std::shared_mutex`, `std::recursive_mutex`, `std::condition_variable`,
   `std::call_once`, `std::promise`/`std::future`, or equivalent blocking
   synchronization in production sources. All shared state is synchronized
   with `std::atomics`, each with documented memory ordering. Tests and
   fixtures are exempt. Enforcement: banned-symbol static check, TSan stress,
   contention/cancellation stress, and profile evidence (no futex contention
   on hot paths).
3. **Coverage ≥95% line and ≥95% branch** for every production module on the
   candidate (amended policy in `QUALITY.md`). Waivers only by explicit
   human approval recorded before candidate freeze; `cap-core` must be raised
   from its current 84.5% line / 71.7% branch to the gate.
4. **Benchmark and profile budgets with no degradation or spikes.** Named
   benchmarks with recorded baselines on the pinned host/toolchain; release
   gate: no sustained median slowdown >3%, no p99 tail-latency spike >10%, no
   memory growth >5% versus baseline. Profiler output (before/after) archived
   with the release evidence.

## Acceptance fixtures (end-to-end proof)

All fixtures run on Linux x86-64 with the pinned GCC toolchain and source-built
pinned Boost, in temporary build roots, without network except where a fixture
explicitly uses the local fixture registry server or a local git fixture
repository.

| # | Fixture | Observable result |
| --- | --- | --- |
| 1 | Consumer package with git, path, workspace and registry (fixture) dependencies | `cap build` resolves SemVer, fetches with digest verification, writes the lockfile, builds all targets; artifacts run and print expected output |
| 2 | Frozen rebuild | Second build with the committed lockfile and empty build cache reproduces from the verified cache; with network disabled it still succeeds; a corrupted cache entry fails with digest-mismatch diagnostics before any artifact is reported |
| 3 | Selection | `--package`/`--bin` builds only the selected target and its dependency prerequisites |
| 4 | `cap test` | Runs the consumer's `*_test.cpp` targets (including `_linux`-suffixed sources), reports per-target pass/fail, exits non-zero on any failure; works workspace-wide |
| 5 | `cap install` | Installs built artifacts per ADR-0008; the installed executable runs and is byte-identical to the built one |
| 6 | Negative suite | Bad SemVer range, unsatisfiable dependency, dependency cycle, missing source, digest mismatch, lockfile drift (manifest edited after lock), network failure, compiler failure: each fails with structured diagnostics and never reports success |
| 7 | Concurrency stress | A generated multi-package graph (≥50 members) resolved, fetched and built with parallel workers under TSan: no data races, no deadlocks, clean mid-operation cancellation (process trees terminated), scheduler latency within the p99 budget |
| 8 | Gate evidence | Coverage, benchmark and profile results recorded on the exact candidate SHA per `QUALITY.md` |

## Milestones and exits

Sequence is dependency-based, not calendar promises. Each milestone is
verified locally on its exact SHA under `QUALITY.md`, reviewed independently,
and merged through the normal PR flow (task PR → `milestone/linux-pm` →
`develop`).

| Milestone | Content | Exit criteria |
| --- | --- | --- |
| **G0 — Goal freeze** | This goal document, ADR-0027, `QUALITY.md`/`RELEASE-CHECKLIST.md`/`ROADMAP.md` amendments | Bundle reviewed on `milestone/linux-pm`; no code claimed |
| **G1 — Concurrency foundation** | Lock-free primitive library in `cap-core` (atomic ring/queue, atomic state machines, documented reclamation); awaitable process/filesystem contracts; banned-symbol static check wired into the local `make check` runner and pre-review (GitHub CI disabled 2026-12-08 by owner direction); TSan + contention stress suites; raise `cap-core` to 95/95 | All `cap-core` suites green under ASan/UBSan/TSan; gate tooling enforced on a real change; coverage gate met on the candidate |
| **G2 — Dependencies and lockfile** | Port and re-freeze the ADR-0020 lock contract; `cap-resolver` (SemVer), `cap-sources` (git/path/workspace/registry client), `cap-lock` (deterministic TOML); coroutine-based fetch with digest verification | Fixtures 1, 3 (partial) and 6 green with new modules at 95/95 |
| **G3 — Cache and build integration** | Port/re-verify/adapt M2 reference (CAS, action records, depfile scans, DAG, scheduling) to ADR-0027; wire verified fetch + lockfile into the native plan; incremental rebuild invalidates only affected nodes | Fixture 2 green; scheduler benchmarks recorded; touched modules at 95/95 |
| **G4 — Consumer workflow** | `cap-test` runner; `cap install` per ADR-0008 | Fixtures 4, 5 and the full 1–7 suite green end-to-end |
| **G5 — Release hardening** | Sanitizer matrix, benchmark baseline + budget verification, profile archive, release checklist execution with evidence, prerelease through the develop flow, human approval, stable tag and packages | `RELEASE-CHECKLIST.md` complete for this scope (deferred items recorded); first stable Linux x86-64 release published |

## Process, review and approval

- Follow `CONTRIBUTING.md`: clean topic branches, task PRs into
  `milestone/linux-pm`, milestone PR into `develop` with `## Changelog` and
  `## Manual verification` sections, human merge.
- Independent milestone review and final audit per
  `LOCAL-AGENT-OPERATIONS.md`; production publication requires human approval
  of the exact commit, artifact digests and target.
- Private AMP lineage history is never pushed (CONTRIBUTING); ported M2
  material lands as reviewed, adapted commits on this lineage.

## Known risks

- **Absolute lock-free is the highest-risk requirement**: ABA hazards, memory
  reclamation and ordering bugs are subtle; it demands TSan/stress from the
  first commit and forbids convenient building blocks (Boost.Asio,
  `std::async`). Mitigation: small reviewed primitive library, ADR-0027
  patterns, enforcement tooling in G1 before feature work.
- **95/95 branch coverage** on error paths is a large test effort, including
  raising existing `cap-core` (84.5/71.7).
- **M2 port cost**: the reference engine is unreviewed; re-verification plus
  ADR-0027 adaptation may rework more than it reuses.
- **Single verified host**: everything is verified on Linux x86-64 with one
  compiler; arm64/FreeBSD qualification (ADR-0025) follows after this release.

## References

- `docs/ADR/0027-lock-free-coroutine-concurrency.md` (concurrency rules)
- `docs/ADR/0025-native-platform-support.md`, `docs/ADR/0026-posix-process-portability.md`
- `docs/ADR/0008-system-linkage-and-standalone-install.md` (install design)
- `docs/QUALITY.md` (amended coverage, benchmark and concurrency gates)
- `docs/RELEASE-CHECKLIST.md`, `docs/RELEASE-PACKAGING.md`, `CONTRIBUTING.md`
- `docs/LOCAL-DELIVERY-PLAN.md` (earlier delivery acceptance; superseded in
  ordering by this goal)
- Module specs: `projects/cap-resolver/`, `projects/cap-sources/`,
  `projects/cap-lock/`, `projects/cap-cache/`, `projects/cap-test/`
- Private-lineage references (porting sources, not trusted as-is):
  `work/m3-local-lock` (ADR-0020 lock contract),
  `work/stage2-sdk-review-candidate` (M2 engine reference)