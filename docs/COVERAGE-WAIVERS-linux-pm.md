# Coverage waivers — Linux PM release (G5)

Status: **PENDING OWNER APPROVAL.** Recorded before candidate freeze per
`docs/QUALITY.md` "Coverage gates" and `docs/GOAL-linux-pm-release.md`
requirement 3 ("Waivers only by explicit human approval recorded before
candidate freeze"). **No waiver below is effective until the owner approves it
on the exact candidate commit.** Silent exclusions are not waivers.

## Measurement basis

- Tool: `tools/checks/coverage-table.py` (gcov text). gcovr 8.9 — both the
  pinned and the newest — cannot parse several GCC 16 named-module JSON
  exports, so the gcov text path is the measurement of record.
- Corpus: per-binary `GCOV_PREFIX` union (`make coverage-corpus`), run
  `coverage-corpus3`: instrumented full-tree `make test`, **51 suites green**,
  43 binary contributions unioned per module. The shared-`.gcda` merge that
  silently dropped contributions was proved unsound and fixed (`9fd3495`).
- Code basis: commit `5a0b456` (the lock/plan/resolver/depfile lifts). The
  subsequent coordinator park probe (`e10ab38`) is a test-only change that
  adds **no** measured coverage (coroutine-frame edges are gcov-unrecordable,
  see class B), so the numbers below hold for the current candidate code.
- Methodology (flagged for owner confirmation, evidence item 7): the gate is
  checked on **LINE + LOGIC branch** (exception `throw` edges excluded —
  gcovr's standard `--exclude-throw-branches` methodology). Raw branch is
  printed beside it. Raw 95% is unreachable for error-heavy modules without a
  fault-injection harness (e.g. build_options 83.5% raw vs 96.3% logic on
  identical tests; its 25 raw-gap edges are all `bad_alloc` paths).

## Result

**10 of 33 production modules pass the 95/95 logic gate:** action_key 97.2,
plan 97.1, local_store 97.9, build_options 96.3, lock_local 96.1, project
98.4, resolver 96.6, stop_token 100/100, dependencies 95.7, diagnostic
(inline — vacuous).

**23 modules are below the gate.** The dominant blockers are **structural**,
not test effort: unreachable defensive guards, dead code, compiler-generated
edges, coroutine-frame machinery gcov does not record, fork/exec paths gcov
cannot record, and fault-injection-only branches with no injection seam. A
subset also carries genuine test debt that is lift-able but is out of scope
for this release.

| Module | Line % | Logic % | Logic gaps | Class |
| --- | --- | --- | --- | --- |
| cap-core/process | 60.7 | 37.5 | 367 | E, C |
| cap-core/filesystem | 63.6 | 46.2 | 112 | C |
| cap-core/sync | 50.0 | 50.0 | 4 | C/F |
| cap-core/digest | 83.0 | 55.8 | 23 | F |
| cap-core/clock | 0.0* | n/a | 0 | F (artifact) |
| cap-core/logger | 0.0* | 0.0 | 4 | F (artifact) |
| cap-sources/coordinator | 84.9 | 54.4 | 26 | B, D |
| cap-cli/install_command | 84.7 | 65.9 | 73 | C, D |
| cap-test/test | 83.3 | 66.5 | 88 | F |
| cap-cli/standalone | 91.5 | 70.4 | 271 | B, F, C |
| cap-build/actions | 98.6 | 72.2 | 103 | F |
| cap-build/native_binary | 93.3 | 74.7 | 228 | F, C |
| cap-cli/test_command | 92.4 | 77.5 | 20 | F |
| cap-cli/pipeline | 93.2 | 78.5 | 59 | D |
| cap-toolchain/host | 93.3 | 78.7 | 48 | F |
| cap-sources/sources | 93.0 | 79.1 | 73 | F, C |
| cap-workspace/workspace | 90.9 | 80.1 | 70 | F |
| cap-manifest/manifest | 95.3 | 80.3 | 110 | F |
| cap-manifest/sources | 96.0 | 83.9 | 64 | F |
| cap-build/modules | 93.4 | 85.1 | 67 | F |
| cap-build/depfile | 97.5 | 91.9 | 11 | A (capped) |
| cap-build/scheduler | 97.7 | 91.8 | 12 | C (capped) |
| cap-cli/workspace_targets | 100.0 | 92.4 | 6 | A (capped) |

\* clock/logger `0.0%` is a **corpus-table artifact**, not a real gap: gcov
run directly on `cap-core-primitives_test`'s own `clock.gcda` reports 40% of
5 lines (primitives_test exercises `SystemClock::monotonic_now` and
`CaptureLogger::emit` at L40–58). The per-binary union under-counts these two
tiny module-interface files. They are thin wrappers (monotonic clock; in-memory
diagnostic sink). See class F.

## Reason classes

- **A — Structurally unreachable / dead code / compiler-generated.** The
  remaining edges cannot execute under any input or test. Lifting is
  impossible without a source change (removing dead code or reshaping a
  helper); the module is capped below 95% as written.
- **B — Coroutine-frame machinery (gcov-unrecordable).** Compiler-synthesized
  suspend/resume state transitions for C++20 coroutine drivers are not
  recorded by gcov under named-module builds. Merge-annotation shows them
  never-executed even with a coroutine park probe that demonstrably suspends
  and resumes the driver. The driver *bodies* are covered; the plumbing is
  not recordable.
- **C — Fault-injection-only.** Kernel/network/disk/process failure branches
  (EINTR, rename/fsync/write failure, pipe/fork/waitpid failure, staging IO
  error, thread-launch failure). Untriggerable without a syscall-failure
  injection harness (seccomp/preload), which does not exist in this tree;
  the cap-core waiver records it as T05 follow-up. Some modules also lack an
  injection seam because they construct their own `LocalFileSystem`.
- **D — Defensive invariants.** Internal-invariant / null-session branches
  unreachable through the public API (the API always constructs a valid
  session/object). Reached only by violating the documented contract.
- **E — fork/exec gcov-unrecordable.** The child-side fork/exec block runs on
  every passing process test but `execve` replaces the process image before
  any coverage flush, so gcov cannot record it (cap-core waiver class 1).
- **F — Test debt (lift-able, out of scope).** Genuinely-unexercised
  validation/error logic and compound-condition corners. Reachable by writing
  substantial new tests (tens to low-hundreds of edges per module), but that
  effort is deferred to post-release tracking, not claimed as done.

## Per-module waivers

### Class A — structurally capped (cannot reach 95% as written)

**cap-build/depfile** — 97.5 line / 91.9 logic (125/136; 11 gaps).
Lines 136–137 are **dead code**: `decode_token` consumes every backslash run
and only ever breaks on whitespace/newline, so after it returns `true`,
`report[pos]` is never `'\\'`; the post-dependency `\<newline>` check can
never fire. Lines 70/76/79/116 are defensive `pos==size` / `pos+1>=size`
guards that cannot fire because the report is preconditioned to end in LF
(`report.back() != '\n'` is rejected first). Ceiling ≈ 92.6%.
*Reason:* dead code + unreachable guards. *Expiry:* remove the dead
L136–137 check (a source cleanup) or accept the cap. *Mitigation:* the
decoder's reachable paths are covered by the 21-case bad-list plus the G5
lift corners; the dead code is harmless. *Owner:* Lane B (cap-build).

**cap-build/scheduler** — 97.7 line / 91.8 logic (135/147; 12 gaps).
8 of the gaps are the thread-launch-failure `catch(...)` block; there is no
injection seam to force `std::thread` construction failure. Ceiling ≈ 94.6%.
*Reason:* class C (no seam) on the launch-failure path. *Expiry:* a
thread-launch injection seam, or accept the cap. *Mitigation:* the admission /
reap / cancellation hot paths and the 10k-node scale bench are covered; the
uncovered path is a defensive launch-failure mapping. *Owner:* Lane B
(cap-build).

**cap-cli/workspace_targets** — 100.0 line / 92.4 logic (73/79; 6 gaps).
The 6 gaps are 4 compiler-generated edges in the 6-line `invalid()` helper
plus two validation directions; the helper's edge budget makes 95% arithmetically
unreachable (ceiling 94.9%). *Reason:* class A (compiler-generated edges).
*Expiry:* reshape `invalid()` (source change) or accept the cap. *Mitigation:*
100% line coverage; every public validation path is exercised. *Owner:*
Lane C (cap-cli).

### Class B + D — coroutine machinery / defensive (cap-sources/coordinator)

**cap-sources/coordinator** — 84.9 line / 54.4 logic (31/57; 26 gaps).
21 gaps are the coroutine-frame suspend/resume machinery of `fetch_all_driver`
and `fetch_cached_driver` (class B — gcov does not record them under module
builds; the park probes for both drivers demonstrably suspend and resume, and
merge-annotation still shows the frame edges never-executed). 5 gaps are
defensive null-session awaiter branches in `FetchAllAwaitable` (class D —
`fetch_all`/`fetch_cached` always construct a valid session). The driver
bodies (fetch loop, CAS cache check/store, cancellation, fail-fast error
publish) are covered. *Reason:* classes B + D. *Expiry:* a gcov/module
toolchain that records coroutine frames, or accept the cap. *Mitigation:*
the coroutine park path is proven behaviorally by the `probe_fetch_all` and
`probe_fetch_cached` park tests (`e10ab38`); TSan stress green. *Owner:*
Lane D (cap-sources).

### Class C + D — fault-injection / defensive (cap-cli)

**cap-cli/install_command** — 84.7 line / 65.9 logic (141/214; 73 gaps).
The remaining gaps are staging fault-injection paths (copy/rename/fsync
failure during artifact placement). The module constructs its own
`LocalFileSystem`, so there is no injection seam; the gaps need a seam
amendment (inject the filesystem) or the waiver. *Reason:* class C. *Expiry:*
a filesystem injection seam, or accept. *Mitigation:* the install happy path,
ADR-0008 placement and digest verification are covered (fixture 5 green); the
uncovered paths are defensive IO-failure mappings. *Owner:* Lane C (cap-cli).

**cap-cli/pipeline** — 93.2 line / 78.5 logic (216/275; 59 gaps).
The remaining gaps are defensive internal-invariant branches the public flow
cannot reach (the `0857d98` lift already fixed a real registry-index JSON
crash and covered the reachable paths). *Reason:* class D. *Expiry:* a
contract-violation test seam, or accept. *Mitigation:* the full resolve →
fetch → lock → build pipeline is covered by fixtures 1–7; the uncovered
branches are invariant assertions. *Owner:* Lane C (cap-cli).

### Class E + C — fork/exec + kernel faults (cap-core)

cap-core is covered by the existing detailed waiver
`projects/cap-core/COVERAGE-WAIVER.md` (M0 baseline + 2026-12-08 gcovr
re-baseline addendum). Summary of the below-gate modules:

- **process** 60.7/37.5 — class E (fork/exec gcov-unrecordable: `execve`
  replaces the image before flush) + class C (pipe/fork/waitpid/dup2/chdir
  kernel-fault branches). The environment-filter logic is extracted to
  `detail::build_envp` and exercised; behavior proven by `process_test`.
- **filesystem** 63.6/46.2 — class C (`exists()` access-error, short read,
  `ssize_max` guard, write EINTR retry, temp write/fsync/close failure,
  atomic rename failure). Defensive error mapping only.
- **sync** 50.0/50.0 — the documented contract-violation double-park path and
  the notify/park race reclaim path; targeted tests are cap-core G1 follow-up
  toward the gate (class C/F).
- **digest** 83.0/55.8 — below gate in the current corpus (the waiver's
  2026-12-08 gcovr addendum recorded digest at 100% line; the per-binary
  corpus counts more branch edges). Test debt + defensive branches.
- **clock / logger** 0.0*/0.0* — corpus-table artifact (see above); gcov on
  primitives_test's own contribution shows clock at 40% of 5 lines. Thin
  wrappers exercised by primitives_test. Class F (trivial lift / artifact).

*Expiry (all cap-core):* implementation of cap-core T05 (cancellation,
integrity, atomicity, fault injection) — seccomp/preload syscall-failure
injection covers class C, a pre-exec flush or no-exec child variant covers
class E. *Mitigation:* defensive error mapping only; no observable behavior
depends on the uncovered lines; TSan/ASan/LSan green on the cap-core suites.
*Owner:* Lane A (cap-core).

### Class F — test debt (lift-able, deferred to post-release)

These modules are below the gate because of genuinely-unexercised
validation/error logic and compound-condition corners. They are **lift-able**
by writing new tests, but the effort (tens to low-hundreds of edges each,
~700 edges total) is deferred to post-release tracking rather than claimed as
done for this release. Each is recorded here so the owner can either accept
the deferral or direct specific lifts before freeze.

| Module | Logic % | Gaps | Dominant gap shape |
| --- | --- | --- | --- |
| cap-cli/standalone | 70.4 | 271 | orchestration error paths + coroutine drivers (B) + CLI validation |
| cap-build/native_binary | 74.7 | 228 | native build orchestration error paths; scattered uncovered lines |
| cap-build/actions | 72.2 | 103 | action-construction compound conditions (L233–276, 6–24 edges/line) |
| cap-test/test | 66.5 | 88 | discovery/execution branches; a block at L295–324 |
| cap-manifest/manifest | 80.3 | 110 | TOML validation compound conditions (L360/368/378, 14 edges/line) |
| cap-sources/sources | 79.1 | 73 | git/registry/path fetcher error paths (some C); L905–983 |
| cap-workspace/workspace | 80.1 | 70 | workspace loading validation branches |
| cap-build/modules | 85.1 | 67 | module-interface scanning; a block at L215–244 |
| cap-manifest/sources | 83.9 | 64 | source-selection validation branches |
| cap-toolchain/host | 78.7 | 48 | toolchain detection branches |
| cap-cli/test_command | 77.5 | 20 | test-runner branches (most tractable; L59–129) |

*Reason:* class F (test debt) + some class C/D defensive branches. *Expiry:*
post-release test-debt milestone (tracked, not waived indefinitely).
*Mitigation:* all are exercised end-to-end by fixtures 1–7 (the happy paths
and the negative suite), so the covered behavior is proven; the uncovered
edges are additional validation/error corners. *Owner:* per module lane.

## Approval

**APPROVED** — owner decision via the Linux PM release session, 2026-12-09.

- Owner: vasyl (release decision session; git identity `vasyl@localhost`)
- Date: 2026-12-09
- Candidate commit: the commit recording this approval (frozen and tagged at
  checklist-green). Coverage basis: `coverage-corpus3` on code `5a0b456`;
  the coordinator probe `e10ab38` is test-only and adds no measured coverage.
- Scope approved: **all classes** — structural caps A–E waived as recorded;
  test debt F waived with post-release lift tracking (not lifted for this
  release).
- Conditions / amendments: none. The class-F test-debt lifts (~700 edges) are
  tracked post-release. The structural caps (A–E) are not lift-able without
  source changes (dead-code removal, injection seams) or a fault-injection
  harness, recorded as cap-core T05 follow-up.

Final production publication remains separately gated
(`RELEASE-CHECKLIST.md`: an authorized human approves the audited commit,
artifact digests and target before publication). This waiver approval does
not by itself authorize publication.