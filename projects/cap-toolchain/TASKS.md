# Task backlog — cap-toolchain

- [ ] T01: Freeze API and error contract; create contract fixtures.
  - 2026-12-09: contracts frozen (CONTRACTS.md "M0 managed toolchain
    bundle lifecycle", API.md "M0 freeze"; ADR-0028 open questions 1/2/4
    resolved by owner). Fixture *inventory* frozen; golden fixture *bytes*
    are blocked on T02 tooling by design (the deterministic packer/signer
    and the ed25519 verifier they exercise do not exist yet) — recorded,
    not skipped. T01 closes when goldens are committed with T02.
- [ ] T02: Implement minimal vertical slice with C++26 and injected IO.
  - 2026-12-09: the embedded ed25519 verifier (catalog signature step) is
    implemented and cross-validated (`cap.toolchain.ed25519`, 136 vectors:
    SHA-512, field multiplication, RFC 8032 + openssl + tamper negatives;
    the harness caught and fixed a real f_sub inter-limb borrow bug).
    Remaining slice: bundle manifest, catalog parse/verify wiring, store,
    local-folder archive adapter.
- [ ] T03: Add positive, negative and boundary unit tests in `*_test.cpp` files.
- [ ] T04: Add cross-module integration and regression fixtures.
- [ ] T05: Implement cancellation, integrity and atomicity behavior where applicable.
- [ ] T06: Add local coverage checks (85% line/75% branch; 95% critical algorithms) and a waiver process.
- [ ] T07: Run ASan/UBSan; TSan for concurrency; MSan only on compatible fully instrumented setup.
- [ ] T08: Add repeatable benchmarks and profiler baseline for hot paths.
- [ ] T09: Update DESIGN, CONTRACTS, ADRs, docs and evidence for release review.

## Test case inventory
- [ ] Tampered archive
- [ ] zip-slip
- [ ] interrupted downloads
- [ ] unsupported sanitizer/target
- [ ] offline install
- [ ] concurrent installs

## Definition of done
All applicable quality gates in root docs/QUALITY.md met; no unsupported completion claims.

## v1.4 additional tasks (unimplemented)
- [ ] T10: Implement and test the v1.4 API/contract additions with failure fixtures and evidence.
