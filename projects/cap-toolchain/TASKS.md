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
  - **M0 COMPLETION (2026-12-09): the real source-built GCC bundle is
    built, qualified on host AND in the Debian 13.8 QEMU/KVM VM.**
    Provenance (owner decision: upstream stable tarball + commit pin):
    gcc-16.2.0 tarball (sha256 e6738e29…; release tag commit
    78d4ac73dd391005b895a6148cd9831e28e1208b, gcc-mirror/gcc) +
    binutils-2.47 (sha256 154ab23b…), compiled from source inside
    debian:13-slim (glibc 2.41 target) with the container compiler as
    bootstrap (--disable-bootstrap --disable-multilib --enable-languages=c,
    c++, --with-pkgversion provenance stamp). Bundle: 550,520,867 bytes,
    sha256 eb103bfbcbcad6748cc6b4ccbf50a2ab51efcd6e2ffa52a2ba63ddf69bc48e6c,
    deterministic pack (byte-identical repack), dev-key signed catalog.
    Qualification: signature VERIFIED → digest+size VERIFIED → installed
    content-addressed (2.1GB) → probe triple x86_64-pc-linux-gnu →
    installed compiler compiles+runs a C++26 program — on host AND in the
    VM (tools/toolchain/vm-toolchain-certify.sh, repeatable). A real
    failure mode was exercised en route: VM /tmp tmpfs exhaustion → clean
    transient_io with staging cleanup and empty store (T01 interrupted-
    install behavior, fail-closed).
  - Store layout validation amended for real toolchains (top level + bin/
    strict; lib//include/ unrestricted; no symlinks) — CONTRACTS.md
    records the amendment.
  - Done since: embedded anchor + `cap toolchain install/list` (M1),
    pin→store selection in cap build/test (M1), on-demand auto-provisioning
    via `CAP_TOOLCHAIN_ARCHIVE` (M2), user-level default toolchain
    (`~/.cap/config.toml [toolchain]`, M1 — completes M1), pre-flight
    capability probe (M3 — completes M3: the build seam probes the
    resolved compiler's `-fmodules` + P1689R5 acceptance before any build
    work and fails early with `unsupported_capability`; system-library
    resolution already ran against the selected toolchain) — all qualified
    host + Debian 13 VM with the real bundle (fresh-store auto-provision
    e2e for pin, archive and default paths; capability e2e: clang config
    on host, g++ 14 config in the VM — both early structured diagnostics).
  - Remaining: M0 real-bundle CI reproducibility run. ADR-0028 milestones
    M0–M3 are implemented.
  - Quality-gate increment (2026-12-10, T03/T04/T06/T07/T08): the nine
    M0–M3 modules now have (a) sanitizer coverage — `make sanitize-toolchain`
    runs the six pure-logic suites (ed25519, bundle, catalog, archive,
    store, capabilities) under ASan+UBSan+LSan; TSan is N/A (the lifecycle
    is single-threaded) and MSan N/A (no fully instrumented deps), mirroring
    the cap-core sanitize scope; (b) a repeatable benchmark + gprof profiler
    baseline — `make bench-toolchain` / `make profile-toolchain` over the
    three performance-sensitive paths (ed25519 verify, capability probe,
    store install); the profile pins ed25519 verify as `f_mul`-bound (83% of
    samples), a documented baseline, not a regression; (c) local coverage
    tooling — `make coverage-toolchain` reports the modules against the T06
    bar (85 line / 75 branch, 95 critical) from the corpus data; (d) two
    classified test-debt top-ups landed — store `IStoreIo` fault-injection
    (interrupted-install fixtures without ENOSPC) and the catalog per-entry
    + line-level grammar matrix.
- [x] T03: Add positive, negative and boundary unit tests in `*_test.cpp` files.
- [x] T04: Add cross-module integration and regression fixtures.
- [ ] T05: Implement cancellation, integrity and atomicity behavior where applicable.
- [x] T06: Add local coverage checks (85% line/75% branch; 95% critical algorithms) and a waiver process. — tooling wired (`make coverage-toolchain`) + waiver process (`docs/COVERAGE-PROPOSALS.md`). Measured: ed25519 (critical) meets 95 line / 75 branch (97.8/83.1); most modules meet the 85 line bar with branch remainders, store/anchor below on both — all classified in COVERAGE-PROPOSALS.md. Flipping to a failing gate (or the 95/95 release `--gate`) is pending the owner waiver decision.
- [x] T07: Run ASan/UBSan; TSan for concurrency; MSan only on compatible fully instrumented setup. — `make sanitize-toolchain` green for the six pure-logic cap-toolchain suites (ASan+UBSan+LSan, `-fno-sanitize-recover=all`); TSan N/A (single-threaded lifecycle, no threads/async/mutex); MSan N/A (no fully instrumented deps).
- [x] T08: Add repeatable benchmarks and profiler baseline for hot paths. — `make bench-toolchain` (ed25519 verify throughput, capability-probe + store-install latency) and `make profile-toolchain` (gprof baseline; ed25519 verify is `f_mul`-bound, 83% of samples). Wired into `make bench` / `make profile`.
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
