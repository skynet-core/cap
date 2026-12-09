# Task backlog — cap-toolchain

- [ ] T01: Freeze API and error contract; create contract fixtures.
  - 2026-12-09: contracts frozen (CONTRACTS.md "M0 managed toolchain
    bundle lifecycle", API.md "M0 freeze"; ADR-0028 open questions 1/2/4
    resolved by owner). Fixture *inventory* frozen; golden fixture *bytes*
    are blocked on T02 tooling by design (the deterministic packer/signer
    and the ed25519 verifier they exercise do not exist yet) — recorded,
    not skipped. T01 closes when goldens are committed with T02.
- [ ] T02: Implement minimal vertical slice with C++26 and injected IO.
  - 2026-12-09: vertical slice implemented and certified. Modules:
    `cap.toolchain.ed25519` (136 cross-validation vectors; the harness
    caught and fixed a real f_sub inter-limb borrow bug),
    `cap.toolchain.bundle` (strict manifest schema),
    `cap.toolchain.catalog` (parse/validate + minisign-format ed25519
    verification, key id = SHA-512(anchor)[0:8] M0 convention),
    `cap.toolchain.archive` (IToolchainArchive + LocalFolderArchive),
    `cap.toolchain.store` (IStoreIo + LocalStoreIo; atomic staged install,
    layout/component validation, de-duplicated reuse, uninstall, staging
    cleanup on every failure path). Tests: make test-toolchain green
    (7 suites; store fixtures cover the T01 inventory: install, reuse,
    digest/component/symlink/unexpected-entry tamper, extraction-failure
    injection, grammar, uninstall).
  - Dev pipeline (tools/toolchain/): make-m0-bundle.sh (deterministic
    pack — byte-identical repack verified; openssl signing; minisig
    catalog signatures; dev keypair generation) + m0-driver.cpp (fetch →
    verify → install → probe harness, static libstdc++).
  - **Qualified on host AND in the Debian 13.8 QEMU/KVM VM**: signed
    synthetic bundle fetched, signature + digest verified, installed into
    the content-addressed store, probed via cap.toolchain.host (triple
    x86_64-linux-gnu) — M0-DRIVER: PIPELINE COMPLETE on both.
  - Remaining for M0 completion: the REAL source-built GCC bundle (hours-
    long build; replaces the synthetic stub tree in make-m0-bundle.sh) and
    the cap CLI wiring (M1/M2: embedded anchor, selection, auto-provision).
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
