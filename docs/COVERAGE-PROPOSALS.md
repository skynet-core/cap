# Coverage proposals — post-1.0.0 modules (M0–M3 toolchain + CLI features)

**Status: PROPOSED — pending owner decision.** Companion to
`docs/COVERAGE-WAIVERS-linux-pm.md` (the owner-approved 1.0.0 waiver
package); this document does not modify it.

## Context

- ADR-0028 milestone exit criteria require **measured coverage** per
  milestone. Measured 2026-12-10 on the full instrumented corpus (52 runs;
  `python3 tools/checks/coverage-table.py --gcda-root .bootstrap/cov`),
  after the first top-up round (commits `5c730bc` and predecessors).
- cap-toolchain **T06** (task open) targets 85% line / 75% branch with 95%
  for critical algorithms; the repo-wide **release gate** (QUALITY.md) is
  95/95 (line + logic) per module at the next release cut.
- The modules below are all post-1.0.0 work (cargo-UX #1–#3 CLI features
  and the ADR-0028 M0–M3 managed-toolchain stack).

## Measured state (2026-12-10, post top-up)

| Module | Line % | Branch % | Logic % | Notes |
| --- | --- | --- | --- | --- |
| cap-toolchain/ed25519 | **97.8** | **83.1** | 86.1 | **critical 95% line gate MET** (94.9→97.8 after crafted rejections) |
| cap-toolchain/archive | 95.0 | 65.2 | 81.1 | line ✓ T06; branch pending |
| cap-toolchain/capabilities | 93.3 | 59.7 | 78.2 | line ✓ T06; branch pending |
| cap-toolchain/bundle | 89.4 | 60.1 | 78.7 | line ✓ T06; branch pending |
| cap-toolchain/provision | 86.6 | 49.3 | 64.1 | line ✓ T06; branch pending |
| cap-toolchain/catalog | 85.0 | 55.3 | 67.1 | line at T06 boundary; branch pending |
| cap-toolchain/store | 79.7 | 47.0 | 59.6 | below T06 line; see classification |
| cap-toolchain/anchor | 76.9 | 50.0 | 56.2 | mostly structural (below) |
| cap-cli/toolchain_command | 77.6 | 49.7 | 65.4 | 59.8→77.6 after CLI top-up |
| cap-cli/toolchain_source | 92.9 | 64.0 | 85.8 | release-gate remainder (earlier proposal) |
| cap-cli/scaffold | 95.8 | 61.1 | 87.0 | release-gate remainder (earlier proposal) |

## Gap classification

**Structural (not reachable by tests in a normal build):**

- `anchor`: the malformed-hex decode path (the build-time constant is
  well-formed in any real build) and the no-anchor path (a keyless build);
  both fail closed by design.
- `ed25519`: the unreachable fail-closed identity return (degenerate
  addition denominators are proven impossible for ed25519's parameters —
  `-1/d` is a quadratic non-residue), the rare second-iteration carry fold
  in the `f_mul` reduction, and gcov inlining artifacts on lambda copies.
- `store`/`provision`/`catalog`/`toolchain_command`: filesystem/process
  failure-injection branches that only a fake adapter can drive
  (partially test debt — see below — but several branches are double-
  defensive: the frozen contracts mandate both the check and the
  fail-closed behavior).

**Test debt (testable, deliberately not yet written):**

- `store`: rename/staging/list failure injection via a fake `IStoreIo`
  (the T01 interrupted-install fixture is currently exercised only through
  real failures — e.g. the VM ENOSPC qualification — which is honest but
  not exhaustive).
- `catalog`: the per-field grammar rejection matrix (each field's invalid
  variants).
- `provision`/`toolchain_command`: mid-catalog failure paths (entry 1
  installs, entry 2 fails), flag edge combinations.
- `toolchain_source`/`scaffold`: the release-gate logic remainders from
  the 1.0.0 waiver proposal (gcov inlining artifacts, unreachable
  defensive branches, ofstream throw injection) — unchanged by M0–M3 work.

## Decisions requested (owner)

1. **Next release cut (95/95 gate):** approve a waiver appendix covering
   (a) the `toolchain_source`/`scaffold` logic remainders (the earlier
   proposal, re-measured above) and (b) the M0–M3 modules at a T06-aligned
   bar (85/75, critical 95 — ed25519 met; the rest as the test-debt list
   above is worked down), **or** direct further top-up work before any cut.
2. **T06 gate tooling:** T06 itself (the cap-toolchain local coverage
   check + waiver process) remains an open task; this document is its
   first manual measurement record.

No source behavior changes are proposed — measurement and classification
only.
