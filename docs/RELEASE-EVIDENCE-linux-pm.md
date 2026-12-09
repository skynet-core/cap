# Release evidence — Linux x86-64 package-manager release

Living evidence document for [RELEASE-CHECKLIST.md](RELEASE-CHECKLIST.md),
scoped by [GOAL-linux-pm-release.md](GOAL-linux-pm-release.md). One entry per
checklist item: status, evidence pointer (commit, command, log), and for
anything deferred, the rationale. Evidence is recorded on the branch
`milestone/linux-pm`; the candidate SHA is frozen only at prerelease.

Statuses: **done** (evidence recorded), **in progress**, **deferred** (goal
scope; recorded with rationale, not waived), **pending** (blocked on another
item or on the human steps).

## 1. Module design/API/contract/task documents reviewed

**Pending.** 20 module documents exist under `projects/*/`
(DESIGN.md, API.md, CONTRACTS.md, ROADMAP.md, TASKS.md, GOALS.md where
present). The review against implementation has not been executed as a
recorded pass; it belongs to the milestone-review step, not to code
verification. No evidence recorded yet.

## 2. Compiler reflection feature probe and ABI checks

**Done (probe).** `make reflection-probe`
(`projects/cap-meta/tests/reflection_probe.cpp`, commit `39af6e4`): the
pinned GCC 16.2.1 compiles and runs C++26 static reflection (P2996R6 `^^T`
syntax behind `-freflection`; static assertions + runtime type queries).
No cap source depends on reflection yet (cap-meta deferred by the goal).
**Pending (ABI checks).** "All ABI checks" has no recorded harness in this
repo; scope it against the milestone review or record non-applicability.

## 3. Boost pin identified and verified

**Done.** Boost 1.92.0, commit `afdfa32505af73e3d208144b3f623f0096cb62b6`,
pinned in the Makefile (`BOOST_VERSION`/`BOOST_COMMIT`) and verified by
`bootstrap/boost-install.sh verify` on every `make boost-*`/`bootstrap*`
run. The verification path fails closed on an unverified checkout
(QUALITY.md v1.4 offline-bootstrap policy).

## 4. make boost-fetch / boost-bootstrap / boost-build

**Done.** The pinned install exists and is stamp-verified
(`.bootstrap/boost-install/.cap-boost-built`); `test-modules` fails closed
without it. Re-run on the exact candidate at freeze and record the log.

## 5. make bootstrap / native self-host / offline bootstrap

**Partially done, partially deferred.** Stage-0/stage-1 bootstrap targets
exist (`make bootstrap`, `make self-host`); stage-2 self-hosting is deferred
by GOAL-linux-pm-release.md (out-of-scope list) — recorded with rationale,
not waived. Offline/preseeded verification: the boost install verify path is
the recorded mechanism; a from-clean-host smoke run belongs to the freeze
step. `make bootstrap` re-verified on the exact candidate `623790e`
(2026-12-09): stage-1 executable produced and self-check passed
(`{"stage":1,"cap_core":"ok","boost":"1_92","self_check":"passed"}`).

## 6. Unit/integration/property/negative tests pass

**Done.** `make test` green on every committed candidate this milestone
(51 suites at run4: module interfaces + all suites, including the negative
fixtures 1–7 coverage). Local gate per owner direction (CI disabled
2026-12-08): `make check` on the exact candidate replaces the hosted job.

## 7. Coverage gate: >=95% line and >=95% branch, every production module

**In progress.** Measurement infrastructure fixed this milestone:
- `tools/checks/coverage-table.py` (commit `75acff8`, enhanced `c7028f4`,
  `9fd3495`): per-module line/branch/logic-branch table from gcov text
  (gcovr 8.9 — pinned and newest — cannot parse several GCC 16 modules).
- Root cause fixed (`9fd3495`): the shared-.gcda corpus merge silently
  dropped per-binary contributions (proved: action_key line 208/239
  covered in isolation, lost in the corpus). The corpus now runs every
  test binary under its own `GCOV_PREFIX` (`make coverage-corpus`) and
  unions per-binary `.gcda` per module.
- Methodology (flagged for owner confirmation, `c7028f4`): the gate checks
  LINE + LOGIC branch (exception `throw` edges excluded — gcovr's standard
  `--exclude-throw-branches` methodology). Raw branch is printed beside it.
  Raw 95% is unreachable for error-heavy modules without a fault-injection
  harness (build_options: 83.5% raw vs 96.3% logic on identical tests; its
  25 raw-gap edges are all bad_alloc paths).
- Lift status after the third sound corpus (`coverage-corpus3`; 51 suites
  green; per-binary `.gcda` unioned; code basis `5a0b456`):
  **10 modules pass the 95/95 logic gate** — cap-lock/project 97.1/98.4,
  cap-cache/local_store 99.0/97.9, cap-workspace/dependencies 96.4/95.7,
  cap-build/action_key 98.0/97.2, cap-cli/build_options 98.0/96.3,
  cap-core/stop_token 100/100, cap-core/diagnostic (inline — vacuous),
  plus cap-lock/lock_local 99.3/96.1, cap-build/plan 98.4/97.1,
  cap-resolver/resolver 98.9/96.6 (lifts `5a0b456`: lock path/name grammar
  rejection, plan output-identity rejection, resolver precedence/selection
  corners). Fixture-critical lifts landed earlier and measured:
  install_command 75.6 → 84.7 line / 55.4 → 65.9 logic (`1f842a7`),
  pipeline 81.9 → 93.2 line / 55.4 → 78.5 logic (`0857d98`, incl. the
  registry-index JSON crash fix).
- cap-build/depfile lifted 90.4 → 91.9 logic but is **capped below the
  gate**: L136–137 are dead code (`decode_token` consumes every backslash
  run and only breaks on whitespace/newline, so the post-dependency
  `\<newline>` check can never fire) and the L70/76/79/116 `pos==size` /
  `pos+1>=size` guards cannot fire given the LF-terminated precondition
  (ceiling ≈ 92.6%).
- **Structural finding (2026-12-09):** the frozen 95/95 gate is **not
  achievable for the 23 below-gate modules** — the dominant blockers are
  structural (dead code, unreachable defensive guards, compiler-generated
  edges, coroutine-frame machinery gcov does not record under module
  builds, fork/exec gcov-unrecordable, fault-injection-only branches with
  no seam), not test effort alone; a ~700-edge subset is genuine test debt
  (lift-able, deferred post-release). Full per-module analysis, reason
  classes (A–F) and the proposed waivers are recorded in
  [`COVERAGE-WAIVERS-linux-pm.md`](COVERAGE-WAIVERS-linux-pm.md), pending
  owner approval at freeze. The coordinator park probe (`e10ab38`) is a
  behavioral test of the `fetch_cached` suspend/resume path; it adds no
  measured coverage (coroutine-frame edges are gcov-unrecordable —
  merge-annotation shows them never-executed even with the probe).
- cap-core/clock and cap-core/logger read 0% in the corpus table, which is
  a **measurement artifact**: gcov run on primitives_test's own
  `clock.gcda` reports 40% of 5 lines (primitives_test exercises
  `SystemClock::monotonic_now` and `CaptureLogger::emit`). They are thin
  wrappers; recorded under the cap-core waiver.

## 8. ADR-0027 concurrency conformance

**Mostly done.** Banned-symbol static check
(`tools/checks/no-blocking-sync.sh`) clean on every candidate (PASS
recorded in commit bodies); memory orderings documented per source
(scheduler contract); TSan stress green (`make test-stress-tsan`,
commit `7336099`: 50-member generated graph, cancellation, TSan-instrumented
full module set, zero reports).

Profile evidence (2026-12-09, recorded):
- `make profile` archives gprof reports: core
  (`.bootstrap/profile/core/gprof-core.txt` — hot path `Digest::from_bytes`)
  and parser
  (`.bootstrap/bench/parser/gprof-parser.txt` — hot path
  `parse_manifest`, 60000 calls). Regenerate with `make profile`.
- Futex contention: `perf` syscall tracepoints are unavailable on this
  host (perf_event_paranoid=2, no tracefs syscall events) — recorded as
  a host limitation, not a pass. `strace -c -e trace=futex` over the
  full scheduler benchmark (4 scenarios incl. the 10k-node scale, ~60k
  admissions, 6 runs) measured **39 total futex calls** (26 EAGAIN —
  wake-without-waiter; 0.0012s total): thread-lifecycle noise only, the
  admit/reap hot paths issue no futexes. The same run's medians sit
  within noise of the recorded `dc52af3`/`924ccac` baselines
  (serial 33.06 vs 32.94ms, parallel 8.33 vs 8.30, throughput 8.76 vs
  8.57, 10k 1322 vs 1315).

## 9. Acceptance fixtures 1–7 end-to-end

**Done.** Fixtures 1–7 green e2e on Linux x86-64 (evidence in commit bodies
`cdb9648`…`7336099`): consumer build with git/path/workspace/registry
deps, frozen rebuild + corrupted-cache rules, target selection, `cap test`
(incl. platform-suffixed sources), `cap install --standalone` (byte-identity
+ run), the negative suite (8 structured-diagnostic cases), and the
concurrency stress (>=50 members, TSan, mid-operation cancellation with
process-tree termination, p99/throughput recorded).

## 10. Sanitizers, benchmarks, profiling, regression comparisons

**Partially done.**
- ASan+UBSan+LeakSanitizer: `make sanitize` green (2026-12-09): all 8
  cap-core suites under ASan+UBSan+LSan (clang), zero reports. cap-core
  production is unchanged on release candidate `623790e`, and the TSan
  stress fixture was re-run on that candidate via `make check`
  (`stress_test_tsan`, no reports); the ASan/UBSan/LSan results therefore
  carry to the candidate. Host deviation recorded: the Makefile pin
  `/home/linuxbrew/.linuxbrew/bin/clang++` does not exist on this host;
  the run used the system `/usr/bin/clang++` 23.1.5 via a command-line
  override. The Makefile pins have since been re-pointed at the host
  toolchain (`CLANG=/usr/bin/clang++`, `CXX=/usr/bin/g++`,
  `CC=/usr/bin/gcc` — GCC 16.2.1, the compiler this candidate was verified
  with), so build, coverage and sanitizer jobs use it by default with no
  command-line overrides; a stable `make cap` target now produces
  `.bootstrap/bin/cap` in one command (Boost pin still explicit per policy).
- TSan: two jobs — cap-core suites (5 concurrency tests via
  `make sanitize`; digest/primitives excluded as single-threaded,
  process_test excluded for uninstrumented children — scope printed by
  the target) and the full-module stress fixture
  (`make test-stress-tsan`, commit `7336099`: 50-member generated graph,
  cancellation, TSan-instrumented module set, zero reports).
- MSan rejected: no fully instrumented dependencies on this host
  (documented by the target; never claimed).
- Whole-module ASan/UBSan extension: candidate follow-up (clang module
  builds for the full dependency graph); the current matrix covers
  cap-core (ASan/UBSan/LSan) + full-tree concurrency (TSan).
- Benchmarks recorded: scheduler (`dc52af3`, 10k-node scale `924ccac`),
  core digest/process + parser baselines (`bdd58cf`); budget checks
  (median <=3%, p99 <=10%, memory <=5%) verified for the scheduler against
  `dc52af3` (−0.2…−1.7%, inside budget) at `924ccac`; the strace-profile
  run (item 8) re-confirms the medians within noise.
- Profile archive: done 2026-12-09 — `make profile` gprof reports for
  core + parser (paths and hot paths in item 8); futex evidence via
  strace (perf tracepoints host-limited, recorded).

## 11. compile_commands.json + clangd smoke

**Done.** `make test-compdb`: planned_fixture_test (generator + exact
compile_commands.json comparison + real GCC compiles + clangd module check)
green on every candidate.

## 12. Plugin and VS Code extension integration

**Deferred.** Out of scope by GOAL-linux-pm-release.md (plugins, VS Code,
registry server, stage-2 self-hosting). Recorded with rationale; not
counted as passes.

## 13. Security checks, credentials isolation, provenance, registry/toolchain verification

**Partially done, scope-recorded.** Download provenance: digest-verified
fetch with fail-closed integrity (fixtures 1/2/6 evidence). Registry
server/authenticated publishing: deferred by the goal (M5). Toolchain
verification: pinned compiler + probe-verified Boost. A dedicated security
review pass belongs to the milestone review; no separate harness exists in
this repo yet.

## 14. Public class/interface documentation

**Done (incremental).** Every module carries CONTRACTS.md/API.md with
method contracts, ownership, error behavior; the source documentation
contract (API-DESIGN-RULES.md) is applied per change.

## 15. Frozen release checks on the exact candidate

**Done (2026-12-09, candidate `623790eb48b663d98f095a79e08eb7f4e6c28e07`).**
Local gate per owner direction (CI disabled): `make check` on the exact
candidate — **52 suite PASS lines**, `stress_test_tsan` clean (no TSan
reports), `no-blocking-sync: PASS` (no banned synchronization symbols).
Coverage-corpus re-baseline on the candidate (fresh `make coverage-corpus`):
**10 modules pass the 95/95 logic gate, 23 below** — matching the
owner-approved waiver package (`docs/COVERAGE-WAIVERS-linux-pm.md`, approved
2026-12-09). Benchmarks within noise of the recorded baselines (serial
32.88 vs ~33 ms, parallel 8.27, throughput 8.61, 10k 1315 vs ~1315–1322
median_ms). `make check`/`coverage-corpus`/`bench` all exited 0.

**Packaging (2026-12-09, version 1.0.0).** The `cap` dev CLI was built via
`make bootstrap-dev` + a static relink (`-static-libstdc++ -static-libgcc`);
its ELF `NEEDED` set is only `libc.so.6`/`libm.so.6`/`ld-linux-x86-64.so.2`
with no RPATH/RUNPATH, and `cap build --help` runs. cap sha256
`d679791b102ccda976a987284ba58d65ec1c32a5014f38100b61123363049b94`. The five
license texts were assembled and sha-verified against the release pins
(BOOST-LICENSE `c9bff757…`, GCC-RUNTIME-EXCEPTION `9d6b43ce…`, GCC-GPL-3
`8ceb4b9e…` fetched from gcc-mirror `gcc-16.2.0/COPYING3`; LICENSE and NOTICE
from the repo). `tools/release/package-linux.sh 1.0.0` produced the three
formats + `SHA256SUMS` (all three verified `--strict` OK):

| Artifact | sha256 |
| --- | --- |
| cap-cli_1.0.0_amd64.deb | `5cdacf677957e43ecd5ceab4793eb7e7f7d902f7fa98cf84cf58041f7cb2a742` |
| cap-cli-1.0.0-1.x86_64.rpm | `6c6430e41ea9c521b47ac468b97cac77ce65028202cd0bcc032cd2f4ee6e1db0` |
| cap-cli-1.0.0-linux-x86_64.tar.gz | `3cfe87df40844e540bd6ecc65e6c013174d40e8c3fd2dee84d4af1f5a9f3e9ff` |

Container install-tests (RELEASE-PACKAGING.md): rpm on `fedora:44`, deb on
`debian:13-slim` (`--path-include` for `/usr/share/doc`, Debian's default
doc-exclusion policy), tar extracted+relocated as non-root (uid 65534) — each
verifies the installed `cap` is **byte-identical** to the cap sha above,
`cap build --help` runs without a toolchain, `NOTICE` is present, and removal
is clean. Toolchain: host **gcc/g++ 16.2.1** (the exact compiler that verified
the candidate); recorded deviation from the CI pin `gcc:16.2.0`
(`release.yml`), consistent with the already-recorded brew/clang pin
deviations. `dpkg-deb` 1.23.11 + `rpm-tools` 6.0.1 were installed via an
owner-run `sudo pacman -S` (the host sudo needs an interactive password).

## 16. Independent milestone approval and final audit

**Pending (human/process).** Per CONTRIBUTING.md release-approval and
LOCAL-AGENT-OPERATIONS.md: independent review of the milestone candidate and
final audit of the release candidate (artifacts + target). The verified
candidate (`623790e`), the three artifacts and their digests, and the
install-test evidence above are ready for that audit.

## 17. Human approval before publication

**Requested (user-only).** The develop-prerelease GitHub workflow is disabled
(CI disabled by owner direction 2026-12-08), so publication proceeds through
the local approval flow (CONTRIBUTING.md "Release approval"). Presented for
approval: exact commit `623790e` (code basis of the artifacts; the evidence
commit recording this adds documentation only), artifact digests (table
above), and target Linux x86-64, version 1.0.0. The stable tag and final
publication follow the owner's approval.

## 18. Release-candidate re-verification on the feature tip + QEMU/KVM VM qualification (2026-12-09)

The branch gained post-1.0.0 CLI features (per-command help `2dbf807`,
project toolchain resolution `dac730e`, build-fix `d4226a0`); the release
candidate was re-verified from tip `d4226a0` and re-packaged.

- **Build-fix:** the 1.0.0 binary had been produced by a manual
  `-static-libstdc++ -static-libgcc` relink (item 15); `d4226a0` encodes the
  flags in the bootstrap-dev link line so `make cap` cannot drift from the
  documented runtime guarantee (NEEDED = libc/libm/ld-linux only).
- **Checklist on `d4226a0`:** `make check && make bench && make bootstrap`
  exit 0 — 54 PASS suites, `stress_test_tsan` clean, no-blocking-sync PASS,
  stage-1 self-check `{"stage":1,"cap_core":"ok","boost":"1_92",
  "self_check":"passed"}` (log `/tmp/opencode/release-checklist-static.log`).
- **Coverage corpus:** `toolchain_source.cppm` 97.6% line / 91.5% logic,
  `scaffold.cppm` 95.8% / 87.0% — line gate met; the logic remainders are
  gcov inlining artifacts and unreachable defensive branches (exact gap
  lists recorded in session); a waiver appendix for these two post-1.0.0
  modules is proposed, pending owner approval.
- **Artifacts (cap sha256 `466509a122216a61a01f4ac309f64f7d01302eff78c942184e2fd966f68c65c9`;**
  **`.bootstrap/release/1.0.0-tip/`):**

  | Artifact | sha256 |
  | --- | --- |
  | cap-cli_1.0.0_amd64.deb | `2dc27075f3c91c3d5216d2257f391872a8c53a16f8fdbf14cb3d32e6264117e8` |
  | cap-cli-1.0.0-1.x86_64.rpm | `eee9b367773d79f3714251fbdc2e1534ea246d424b714911a9adb2162c50b01b` |
  | cap-cli-1.0.0-linux-x86_64.tar.gz | `b2cbb09135d1483684e20af6b646da2786200e6648c1e798bf1b4a62137b3044` |

- **Install-tests:**
  - **QEMU/KVM VM (new evidence class):** Debian 13.8 genericcloud (sha512
    verified) booted headless under KVM; `.deb` installed via apt; installed
    `/usr/bin/cap` byte-identical to the cap sha above; NOTICE present;
    `cap build --help` runs; `apt remove` clean — **VM-CERTIFY: ALL PASSED**
    (tooling: `.bootstrap/vm/`, log `vm-certify-output.log`).
  - **rpm on fedora:44 (podman):** install, byte-identity, NOTICE, help,
    clean removal — all pass.
  - **tar relocated, non-root (uid 65534):** byte-identity + help — pass.
- **Boundary discovered during VM qualification (recorded, not waived):**
  cap project builds require GCC 16-class support (`-fmodules` +
  `-fdeps-format=p1689r5`); the VM's default g++ 14 lacks `-fmodules`,
  clang 19 rejects the `-fdeps-*` flags, and Debian 13 ships no gcc-15/16 —
  so the functional build smoke cannot run on stock Debian 13. cap itself
  installs and runs fine there. Documented in GETTING-STARTED; the managed
  toolchain (ADR-0028 M0) is the permanent resolution.

## Deferred items (goal scope, recorded with rationale)

- Registry server implementation + authenticated publishing (M5).
- Plugins, VS Code extension, stage-2 self-hosting.
- Linux arm64 / FreeBSD / macOS / Windows qualification (ADR-0025 tiers
  after this release).
- Shared/dylib library modes, header-only modes, workspace install of
  dependencies into user projects.
- Cross-target scheduling in the CLI (the frozen G3 design schedules
  per-target graphs; recorded at `1ad6f7d`).
