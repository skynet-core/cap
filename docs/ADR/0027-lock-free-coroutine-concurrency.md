# ADR-0027 — Lock-free synchronization and coroutine I/O

Status: accepted for the Linux PM release goal, frozen 2026-12-08 on
`milestone/linux-pm` (see [GOAL-linux-pm-release.md](../GOAL-linux-pm-release.md)).
Product-owner decision. Module `CONTRACTS.md` documents for each affected
module must be updated before that module's implementation tasks are
dispatched.

## Context

The first working package-manager release resolves, fetches, caches, builds
and tests concurrently. The product owner froze four requirements for the
release, two of which are architectural:

- C++20 coroutines must be used for asynchronous work.
- Synchronization must be lock-free, implemented through proper use of
  `std::atomics`.

Prior engine work on the private lineage (resource scheduling, admission,
process readiness) predates this decision. It is a porting reference only and
must be adapted to these rules before merge. Existing guidance in
`QUALITY.md` ("Prefer Boost.Asio/Process/Graph/JSON when appropriate")
conflicts with the lock-free requirement, because Asio introduces hidden
locking; this ADR amends that guidance for production paths.

## Decision

### 1. Lock-free synchronization is absolute in production sources

Production CAP code (all `projects/cap-*` modules and `bootstrap/`) must not
use blocking synchronization. Banned in production sources:

- `std::mutex`, `std::shared_mutex`, `std::recursive_mutex`,
  `std::timed_mutex`, `std::shared_timed_mutex`
- `std::condition_variable`, `std::condition_variable_any`
- `std::lock_guard`, `std::unique_lock`, `std::scoped_lock`,
  `std::call_once`, `std::once_flag`
- `std::promise`, `std::future`, `std::shared_future`, `std::async`
- pthread/POSIX mutexes, semaphores, condvars and equivalent OS primitives

All shared state is synchronized exclusively through `std::atomics`
(including `std::atomic_flag`, relaxed/acquire/release/seq_cst as the
design requires). Every shared atomic documents its memory ordering and the
reason for it, per the source documentation contract in
`API-DESIGN-RULES.md`. Undocumented ordering is a review finding.

Lifetime and reclamation rules:

- Prefer structures whose lifetime is owned by the scheduler or a single
  component (bounded rings, pooled slots, arena-backed nodes) over
  general-purpose concurrent containers.
- Epoch-based or hazard-pointer reclamation is allowed only with an explicit
  review, a stress test proving no use-after-free under contention, and
  documented reclamation latency bounds.
- ABA-safe designs are required for any lock-free compare-and-swap loop that
  can encounter recycled addresses; tagged pointers or version counters must
  be documented.

Scope and exceptions:

- Tests, fixtures and harnesses may use standard-library synchronization
  freely (assertion oracles, test joins).
- Library-internal locks outside CAP control (libc, Boost internals such as
  `boost::filesystem` error paths) are tolerated only off hot paths, with
  `perf` evidence that release hot paths do not block on them.
- Boost.Asio is excluded from production paths. `boost::process`,
  `boost::graph` and `boost::json` remain usable where they do not introduce
  locking on production paths (verified the same way).
- Stage-0 bootstrap is single-threaded; it may use the synchronous entry
  points of the same contracts. This is a documented exception, not a
  second implementation.

### 2. C++20 coroutines at every asynchronous I/O boundary

Every asynchronous operation exposes a coroutine awaitable in the module
contract:

- process spawn, output readiness, wait and cancellation (`cap-core`);
- fetch/download and extraction (`cap-sources`);
- filesystem work on build/fetch hot paths (`cap-core`, `cap-cache`);
- scheduler admission, completion and stop propagation (`cap-build`);
- cache admission and record publication (`cap-cache`).

No blocking waits are permitted on scheduler or worker threads: completion is
delivered through coroutine resume, atomics and readiness notifications
(`pidfd`, `epoll`, or equivalent non-blocking primitives per
[ADR-0026](0026-posix-process-portability.md)). Cancellation flows through
the existing `StopToken` contract into coroutine cancellation points; a
cancelled operation must not leak processes, descriptors or cache entries.

Synchronous convenience wrappers may exist at composition boundaries
(`cap-cli`, stage-0 bootstrap) but must delegate to the same awaitable
contracts; they may not reimplement logic.

### 3. Affected modules

| Module | Change |
| --- | --- |
| `cap-core` | Lock-free primitive library (atomic ring/queue, atomic state machine, documented reclamation); awaitable process/filesystem adapters; `StopToken` wiring |
| `cap-build` | Scheduler and DAG execution over awaitable actions; admission/completion without blocking |
| `cap-cache` | CAS index, action records and publication synchronized lock-free |
| `cap-resolver`, `cap-sources`, `cap-lock`, `cap-test` | New code: built lock-free and coroutine-based from the first commit |
| `cap-cli` | Composition root; owns thread boundaries; synchronous wrappers delegate to contracts |
| `bootstrap` | Single-threaded consumer of the same contracts (documented exception) |

### 4. Enforcement

1. **Banned-symbol static check** over production sources (release modules
   plus bootstrap), wired into the local `make check` runner and the
   pre-review static checks in `QUALITY.md` (GitHub Actions CI is disabled
   2026-12-08 by owner direction; re-enabling requires an explicit
   amendment). Test directories are excluded by path, never by suppression.
2. **TSan jobs** for every concurrency suite, including lock-free stress
   (contention, cancellation, shutdown races). TSan-clean is necessary, not
   sufficient: lock-free bugs (ABA, reclamation) need targeted stress tests.
3. **Profile evidence**: `perf` records of release-candidate runs must show
   no futex contention on hot paths; results archived with benchmark
   evidence per `QUALITY.md`.
4. **Review checklist**: memory ordering documented per atomic; reclamation
   strategy stated for every lock-free structure; deviation requires an
   accepted, recorded exception.

## Consequences

Positive:

- No application-level deadlocks, priority inversion or lock convoying;
  bounded, predictable tail latency, which the release benchmark gate
  measures directly.
- Cancellation and stop propagation become uniform (stop token + coroutine
  cancellation) instead of lock-dependent shutdown paths.

Negative / costs:

- Higher correctness burden: ordering, ABA and reclamation bugs are subtle;
  the primitive library and its stress tests are mandatory prerequisites
  (goal milestone G1) before feature work.
- Fewer off-the-shelf building blocks (no Asio, no `std::async`); more
  hand-rolled, more heavily reviewed code.
- Future ports (Linux arm64, FreeBSD, later macOS/Windows per ADR-0025) must
  re-verify the awaitable adapters; platform differences stay behind the
  `cap-core` adapter boundary per ADR-0026.
- The M2 reference port must be adapted to these rules; some of its
  scheduling/admission code may be reworked rather than reused.

## Verification

- G1 exit of the goal: primitive library suites green under ASan/UBSan/TSan;
  banned-symbol check demonstrated on a real violating change; `cap-core`
  coverage gate (95/95) met.
- Every later milestone: enforcement checks run on the exact candidate;
  fixture 7 (concurrency stress) in `GOAL-linux-pm-release.md` is the
  end-to-end proof.
- Unsupported configurations are recorded, never claimed.