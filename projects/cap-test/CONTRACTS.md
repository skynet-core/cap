# Contracts — cap-test

## Public boundary
Responsibility: Go-style source-file tests. Define narrow request/result interfaces in `include/cap/test/`. Interfaces are specifications, not compiled headers yet.

## Required contract fields
- Request: typed input identity, configuration, target/host context as applicable, cancellation token, provenance.
- Result: typed value or structured diagnostic with code, location, causal chain, remediation.
- Determinism: stable ordering and canonical encoding for persisted/hashed output.
- Ownership: caller owns request; returned artifacts immutable or move-owned; no dangling filesystem or string views.
- IO: injected adapter for filesystem/process/network; no hidden global mutable state.
- Errors: invalid input, missing resource, unsupported capability, integrity failure, cancellation, transient IO.
- Compatibility: version all serialized protocols and files; migrations require ADR and golden fixtures.

## Module-specific invariant
Tests excluded from production; platform suffix applied; dev dependencies isolated; no inline-test macros.

## Contract tests
Linux-only tests, multiple binaries, fixture linking, filter, cross-target runner, failure reporting.

## Acceptance
Every public API has documented pre/postconditions, unit and integration tests, benchmark for hot paths and explicit failure behavior before implementation is considered complete.

## Exhaustive planned type inventory
See [API.md](API.md). Every type there requires a public contract and verification before merge.

## Frozen G4 slice — cap test runner (2026-12-08)

The first implemented slice of `cap.test` (cap-test.cppm): the
Fixture 4 observable — run a consumer's `*_test.cpp` targets
(including host-platform-suffixed ones), report per-target pass/fail,
exit non-zero on any failure, workspace-wide. No manifest grammar
change: test targets are discovered by convention, not declared.

- Discovery: under each workspace member root (or the package root
  for a standalone package), every regular `*.cpp` source whose stem
  ends with `_test`, optionally followed by host-accepted platform
  suffixes — `_linux`, `_x86_64`, `_amd64` (mirroring the manifest
  selector's canonical suffix order: arch suffix then OS suffix);
  other OS suffixes and `arm64` are skipped; source-file aliases are
  rejected fail-closed (the canonicalized child must equal the lexical
  path); filesystem errors propagate. Results are deterministic:
  member order, then bytewise path order.
- Build: each discovered test is one self-contained C++ translation
  unit — a single driver invocation `{cxx, -std=<member language.cpp
  or c++26 when undeclared>, <source>, -o, <build>/cap-test/<member>-<name>}`
  (compile+link in one process; no planner/dev-dependency integration
  in this slice — recorded). The build directory is created before any
  test runs; a build failure marks that target failed and does not
  stop the others.
- Run: each built binary runs with a fixed 60-second bound through the
  injected process runner; exit zero = passed, non-zero exit or
  timeout = failed; stdout+stderr are captured for the report (never
  interpreted as a framework protocol — the runner is
  framework-neutral; the repo's assert-based main style is the norm).
- Report/order: one result per discovered test in discovery order
  {name, member, binary path, passed, output}; the command exits zero
  only when every target passed.
- CLI: `cap test [--manifest-path PATH] --cxx PATH` (cxx absolute,
  required — the house tool-path rule; manifest-path optional, the
  invocation directory otherwise). Workspace mode runs every member's
  tests; standalone mode runs the package's. The command prints one
  line per target (PASS/FAIL + name + binary or diagnostic) and exits
  non-zero on any failure.
- Dependencies: cap.test -> cap.core.{diagnostic, filesystem,
  process, stop_token}, cap.workspace, cap.manifest (member metadata);
  the CLI -> cap.test.

## Sanitizers (amendment 2026-12-11)

`run_tests` takes an optional `sanitizers` list (default empty): each
name adds `-fsanitize=<name>` to every test's single build+link driver
invocation (the GCC/LLVM vocabulary: address, undefined, thread, memory,
leak). `undefined` additionally adds `-fno-sanitize-recover`, so a UBSan
report fails the test instead of recovering. Sanitized binaries run under
the runner's usual 60-second bound and {PATH, HOME} environment. A
toolchain without the sanitizer runtime fails that target's build (the
compiler diagnostic surfaces as the target failure); incompatible
combinations (e.g. address+thread) surface the same way. Name validation
belongs to the CLI (`cap test --sanitizer`).
