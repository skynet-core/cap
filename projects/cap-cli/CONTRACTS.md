# Contracts — cap-cli

## M1-G04 local standalone build

`cap build` supports standalone binaries/static libraries and selected workspace
targets. Standalone packages still reject local dependencies and SDK libraries;
unsupported selections fail before probing tools. The explicit manifest must be an existing
regular `cap.toml` and must identify the loaded package exactly. Sources and
includes are canonical package-contained regular files and directories.
Unspecified standards default to C23 and C++26. Explicit absolute tools are
trusted; compiler child tools use the caller's trusted PATH. No shell, network,
external build system or built program is invoked.

Selected targets are validated before tool probing or execution. Canonical
source ownership must be unique across selected targets. Every invocation
uses a fresh private directory under the selected root.
The default `.cap/build` must stay within the package. Outputs use generated
names; multiple binaries use target-named subdirectories and the library uses
`lib.<name>`, while a single target retains the invocation directory. Libraries
produce `lib<name>.a` using the native archive executor and vetted public include
directories. A selected binary does not implicitly depend on the library.
Only after all builds succeed, the CLI passes the exact executed compile
actions to `cap::compdb::publish_json` at `compile_commands.json` in that
invocation directory. The publisher writes its exact export atomically and
skips replacing identical bytes. No workspace-root database is written.
Help performs no IO. Success prints an `artifact: PATH`
line per target in selection order, followed by `compdb: PATH`; errors use canonical
core diagnostics. This initial Linux implementation does not protect against
concurrent hostile mutation of package or build-root paths.

## M1-G05B workspace execution

An implicit workspace root or an explicit canonical `cap.toml` identifying
either the owning workspace or an actual member selects workspace mode.
Existing package/default-member and target selection precedence is preserved.
Dependency paths are validated by `workspace::resolve_dependencies`; only the
selected target closure is built, with required archives before requesting
binaries. Archive and binary sources/includes are canonical and package
contained; binaries inherit public include directories from required archives.
Standards come from each owning member. SDK names on required archives and
requested binaries are resolved before compilation by the selected C++ driver;
archive and SDK operand order comes only from `build::plan_link_inputs`.

Workspace outputs live under one fresh invocation directory in the owning
workspace build root, with deterministic member/target-separated directories.
Only requested roots are reported, in selection order. One compilation
database follows the same publication rule after every requested build
succeeds. Invalid preflight or later execution failure does not publish a
database or replace prior invocations.
Each workspace target receives only verified module bindings from successfully
built archives in its prepared transitive member closure, merged in member
order. Duplicate visible module names fail with a diagnostic naming the module.
Workspace requests use an engaged module map even when empty; standalone
requests retain the disengaged behavior. Compilation actions remain the exact
actions returned by the executors.

## M1-G01 pure build selection

`cap.cli.build_options` parses only tokens following `build`. Separate
`--flag VALUE` tokens are required; `--help` must stand alone. Tool paths
`--cc`, `--cxx`, and `--ar` are required absolute, nonempty, NUL-free paths;
validation is syntactic only, not an executability check. Optional path and
selector values are nonempty and NUL-free. Unknown, repeated, missing or
incompatible flags fail with invalid-input diagnostics. Values are owned.

Selection accepts a validated, unmodified workspace from `load_workspace` and
uses `select_packages` unchanged. Target IDs refer to that workspace's member
and binary ordering; no binary index denotes its static library. Unfiltered
selection emits each library before its declared binaries; `--lib` filters to
libraries and `--bin NAME` requires exactly one match in the selected scope.
No targets is an error. IDs become invalid if the workspace is modified.
No filesystem, process, network, path resolution, dependency closure or build
execution occurs. No executable integration is implied.

## M1-G05A workspace target plan

`plan_workspace_targets` consumes selected target IDs and a dependency plan
from the same validated workspace. It validates all exposed indexes and plan
shape; output contains dependency libraries in the existing `build_order`,
deduplicated, followed by selected binaries in input order. A selected library
is itself a root whose transitive `edges` are included. A selected binary uses
only its exact `binary_edges`, then follows transitive library edges; unrelated
sibling binary dependencies are omitted. The function is pure and does not IO,
sort a new DAG, compile, link SDKs, or execute CLI commands.
If a required library is absent from `build_order`, planning fails with
`invalid_input` rather than returning a partial target list. Allocation failures
may escape as `std::bad_alloc` or `std::length_error`.

## Public boundary
Responsibility: Unified user-facing commands. Define narrow request/result interfaces in `include/cap/cli/`. Interfaces are specifications, not compiled headers yet.

## Required contract fields
- Request: typed input identity, configuration, target/host context as applicable, cancellation token, provenance.
- Result: typed value or structured diagnostic with code, location, causal chain, remediation.
- Determinism: stable ordering and canonical encoding for persisted/hashed output.
- Ownership: caller owns request; returned artifacts immutable or move-owned; no dangling filesystem or string views.
- IO: injected adapter for filesystem/process/network; no hidden global mutable state.
- Errors: invalid input, missing resource, unsupported capability, integrity failure, cancellation, transient IO.
- Compatibility: version all serialized protocols and files; migrations require ADR and golden fixtures.

## Module-specific invariant
Consistent diagnostics and exit codes; no implicit network in frozen; builtins win over plugins.

`cap install --standalone` selects the install root in order: `--root DIR`, `CAP_INSTALL_ROOT`, then `$HOME/.local`. On supported Unix targets use `bin/` and `lib/` under that root. Validate the complete runtime closure and destination before publication; see [ADR-0008](../../docs/ADR/0008-system-linkage-and-standalone-install.md).

## Contract tests
Help snapshots, argument parsing, ambiguous package, signal forwarding, color/no-color.

## Acceptance
Every public API has documented pre/postconditions, unit and integration tests, benchmark for hot paths and explicit failure behavior before implementation is considered complete.

## Exhaustive planned type inventory
See [API.md](API.md). Every type there requires a public contract and verification before merge.

## v1.4 normative additions
Render structured cache-miss reasons, resource limits and trace output without leaking secrets. Unsupported isolation modes or flags must return explicit diagnostics, never silently fall back.

## Frozen G3 slice — dependency pipeline (2026-12-08)

`cap.cli.pipeline` (pipeline.cppm) is the orchestration stage that wires
the frozen G2/G3 machinery into the build flow (Fixture 1's
resolve/fetch/lock observables). Per the frozen architecture cap-build
does not resolve or fetch — the stage lives in the CLI orchestrator
layer. Frozen before implementation (refined once before code: the
fetch stage is the already-frozen awaitable `fetch_cached`, so the
pipeline's synchronous half is a plan function — no third copy of the
session/awaitable machinery):

- Inputs: the loaded workspace, the declaring consumer member's root
  (manifest dependency paths are member-relative), the consumer's
  declared manifest dependencies (`cap.manifest::Dependency`), the
  injected registry index
  (`RegistryIndexRecord{name, version text, artifact_digest, base_url}`
  — fixture: checked-in index; later: read-only registry client
  metadata), and the injected filesystem. Version texts parse through
  `resolver::Version::parse` (malformed is invalid_input naming the
  record index).
- `plan_dependency_pipeline(workspace, consumer_root, dependencies,
  index, fs) -> Result<DependencyAcquisitionPlan>` — synchronous:
  1. Map each manifest dependency to a resolver dependency — Git kind
     (url/rev verbatim), Registry kind (registry + requirement = the
     manifest version text); a Path dependency is canonicalized against
     the consumer root and matched against the members: name + member
     root -> Workspace kind (requirement empty; the member is
     authoritative), name mismatch on a member path -> invalid_input
     (mirroring the workspace flow), no member match -> Path kind whose
     pin path is the workspace-relative spelling of the canonical
     absolute path (the fetcher's containment rules fail closed on
     escape).
  2. `resolver::resolve(mapped, workspace member names, index
     candidates)` — member names are the `[package].name` of
     package-bearing members; unsatisfiable requirements and shadowing
     yield the resolver's diagnostics verbatim (Fixture 6).
  3. A resolved Registry dependency's artifact digest and registry base
     url come from the index record matched by (name, resolved version —
     compared as parsed versions, not text); a missing record is
     invalid_input (every candidate the index offers must declare its
     digest and base url). The fetch pin's `registry` is the record's
     base url — the manifest's registry name is retained verbatim for
     future multi-registry dispatch, not resolved in this slice.
  4. Render the members' ADR-0020 v1 lock through `cap.lock.project`
     (external sources never enter the v1 lock); when `cap.lock`
     already exists at the workspace root, the rendered bytes must equal
     the committed bytes — a mismatch fails with invalid_input "lockfile
     drift" (Fixture 6: manifest edited after lock), checked BEFORE any
     fetch; a missing lock is fine (the plan carries the rendered text
     for the caller to write); other read errors propagate.
- `DependencyAcquisitionPlan{requests, lock_toml}` — one FetchRequest
  per fetched resolved dependency in resolution order (registry pins
  carry the index digest; Workspace-kind resolved dependencies produce
  no request — in-tree members are covered by the workspace build flow)
  plus the rendered lock text.
- The fetch stage is `cap.sources.coordinator::fetch_cached(store_root,
  plan.requests, dispatch, fs, stop)` — sequential fail-fast with
  CAS-cached registry artifacts; fetcher/store diagnostics propagate
  verbatim (Fixture 6 missing source / digest mismatch / corrupted
  cache). The caller (CLI flow, tests) drives the awaitable and
  combines `plan.lock_toml` with the verified outcomes.
- Workspace members are never fetched by this stage (in-tree; the
  existing workspace dependency flow covers build order). A resolved
  path pin inside the workspace is verified by PathSourceFetcher's
  containment rules. Module dependencies cap-cli → cap.workspace,
  cap.manifest, cap.resolver, cap.sources, cap.sources.coordinator and
  cap.lock.project are declared here (all frozen modules).
- Interim: the `cap build` command boundary wiring (invoking the stage
  from the CLI flow) is the follow-up slice; this slice provides the
  stage plus fixture tests and changes no command behavior.

## Standalone refinement — pipeline stage in the build flow (2026-12-08, G3, Fixture 1)

`run_standalone` (workspace mode) invokes the dependency pipeline before
any build work, wiring the Fixture 1 observables (resolve → fetch with
digest verification → lockfile → build). Frozen before implementation:

- New optional flags (same value-flag rules as the existing ones):
  `--git <absolute path>`, `--curl <absolute path>` (tool paths,
  absolute like --cc/--cxx/--ar) and `--registry-index <path>`. They
  are required only when the build needs them: a git request without
  `--git`, a registry request without `--curl`, or any Registry-kind
  declaration without `--registry-index` is invalid_input naming the
  flag. No filesystem/network tool discovery (the house rule: trusted
  absolute paths from the caller).
- Registry index format (frozen v1, JSON — boost.json is linked):
  `{"index-version": 1, "records": [{"name": <string>, "version":
  <version text>, "digest": <64 lowercase hex>, "base_url": <string>}]}`.
  `load_registry_index(fs, path)` (cap.cli.pipeline) parses it strictly:
  unknown top-level or record keys, a wrong index-version, malformed
  JSON, non-string fields, a digest that is not 64 lowercase hex digits
  and read errors are invalid_input (the read diagnostic propagates for
  filesystem failures). The version text is not parsed here (the
  pipeline parses it per record).
- Stage order (workspace mode, before prepare_inputs): for every loaded
  member that declares dependencies, `plan_dependency_pipeline` runs
  (mapping/resolve/digest/lock/drift — diagnostics verbatim); the
  requests accumulate; one `fetch_cached` runs over them with the
  store root `<workspace root>/.cap/store` (created, then canonical;
  the CAS validates it); the rendered lock is written atomically to
  `<workspace root>/cap.lock` (idempotent when the drift check passed).
  Members without declarations contribute nothing; a workspace without
  external declarations pays only the (synchronous, local) projection +
  drift check and rewrites an identical lock.
- Fetchers are constructed lazily per kind present in the accumulated
  requests (path fetcher: the loaded workspace root; git/curl fetchers:
  the flag paths). The stop token is the process's (never stopped in
  this slice).
- Standalone (non-workspace) builds are unchanged (their dependency
  declarations remain unsupported, as before).

## Frozen G4 slice — test command (2026-12-08)

`cap test [--manifest-path PATH] --cxx PATH` (cap.cli.test_command):
the Fixture 4 entry point. The --cxx tool path is required and absolute
(the house tool-path rule); --manifest-path is optional (the invocation
directory otherwise; a cap.toml path resolves to its directory). The
command loads the workspace, runs every discovered test through
cap.test (projects/cap-test/CONTRACTS.md "Frozen G4 slice — cap test
runner"), prints one line per target (PASS/FAIL + member/name + binary
or the failure's first line) and exits zero only when every target
passed. A workspace without test targets reports "(no test targets)"
and exits zero. No other flags in this slice; unknown/repeated/malformed
flags are invalid_input.

## Frozen G4 slice — install command (2026-12-08)

`cap install [--standalone] [--root DIR] [build flags...]`
(cap.cli.install_command): the Fixture 5 entry point.

- Install-specific flags are extracted before pass-through:
  `--standalone` (no-value; accepted for ADR-0008 compatibility — the
  only mode of this slice) and `--root DIR`. All remaining arguments
  pass through unchanged to the build (parse_build_options validates
  them).
- Root precedence (frozen above): `--root DIR` → `CAP_INSTALL_ROOT` →
  `$HOME/.local`; empty values count as unset; no root → invalid_input.
- Build first: the command runs the full build pipeline (run_standalone)
  on the pass-through arguments, so installed artifacts are the current
  build's artifacts (the action cache makes re-runs cheap).
- Install scope: binary targets only, into `<root>/bin/<name>`. Static
  archives and shared/dylib bundle modes are deferred with the goal's
  out-of-scope list; a workspace with no binaries reports
  "(no installable binaries)" and exits zero.
- Install name: the manifest-validated target name (letters, digits,
  underscore, hyphen; no path separator), so the destination cannot
  escape `<root>/bin/`. Two selected binaries with the same install
  name fail invalid_input before anything is staged.
- Staged publication: every binary is first staged under a fresh
  staging directory in `<root>`, validated (regular file, non-empty,
  executable bit set) and byte-identity-checked (sha256 of the staged
  bytes equals the built artifact's digest); only when ALL validations
  pass is each staged file moved into `<root>/bin/<name>`. Any failure
  aborts with a diagnostic and leaves every destination untouched (no
  partial install). An existing non-regular destination fails
  invalid_input before any move; an existing regular file in `bin/` is
  replaced (this slice does not track CAP ownership beyond `bin/` —
  recorded gap).
- Output: one `installed: <dest>` line per binary, in selection order;
  exit zero.
- Amendment (2026-12-09, coverage-harness finding): `InstallCommandOutput`
  also carries `sources` — the built artifact path per installed binary
  (parallel to the `installed:` lines; empty for the help and
  no-binaries reports). Byte-identity is verified against the same
  build's artifact, which is also the robust comparison under
  instrumented builds (coverage instrumentation embeds the output path
  in the binary, so cross-build artifacts are not byte-equal there).
- Supporting change: StandaloneOutput gains an additive `built` vector
  {name, path, library} in selection order (the existing `artifacts`
  path vector is unchanged); ExecutionPlan carries it to the output.

## Frozen G4 slice — parallel build and cancellation (2026-12-08)

- `execute_targets` supplies a `NativeSchedule` to the native runners
  (parallel admission instead of the serial path):
  `cpu_weight = max(1, hardware_concurrency)`, `memory_bytes = 8 GiB`,
  `compile_jobs = cpu_weight`, `archive_jobs = link_jobs =
  max(1, cpu_weight / 2)`; the schedule carries the borrowed stop token
  and the runners receive the async runner view of the injected
  `LocalProcessRunner`.
- `run_standalone(args, stop = nullptr)` and `run_install_command(args,
  stop = nullptr)` accept a borrowed cooperative stop token (null = a
  local never-stop token): the dependency fetch stage and the build
  stage both observe it. A cancellation fails the command with the
  underlying structured `cancellation` diagnostic and a non-zero exit;
  it never reports success.
- `main` installs async-signal-safe SIGINT/SIGTERM handlers for the
  build and install commands (the handler only calls the token's
  noexcept atomic `request_stop`); the token is owned by main and
  borrowed by the commands.

## Frozen G4 slice — stress fixture (2026-12-09)

`projects/cap-cli/tests/stress_test.cpp` (cap-cli test target
`test-stress`, TSan variant `test-stress-tsan` wired into `check`):
the Fixture 7 observable — a generated multi-package graph (≥50
members) resolved and built with parallel workers, clean
mid-operation cancellation, and recorded scheduler throughput — with
no data races under TSan.

- Generator (in-test, runtime): a workspace with 50 members — 49
  static-library members in a declared dependency chain (m(i+1)
  depends on m(i); m00 depends on nothing) plus one app member whose
  single binary depends on the chain head. Every member declares 5
  source files (250 compile units total) so the per-target scheduler
  has real parallel work. Sources are generated into an mkdtemp
  scratch; nothing is committed.
- Phase 1 (build): `run_standalone` with explicit --build-root
  succeeds; the artifact exists, runs (exit 0, expected output) and
  the test prints members/compile units/wall time/throughput for the
  commit record (the scheduler-latency evidence; budgets are verified
  against the recorded baselines in G5, not asserted here).
- Phase 2 (cancellation): a fresh build root (cold action cache);
  `run_standalone(args, &token)` runs on the calling thread while a
  watcher thread polls the build root for `object-*.o` files and
  requests stop once ≥32 compiles completed (a real mid-operation
  window — a missed window fails the test). The build must fail with
  a structured `cancellation` diagnostic (never success); afterwards
  no process referencing the scratch path may survive (a /proc scan
  with one 200ms grace rescan).
- Phase 3 (incremental recovery): rebuilding the cancelled build root
  succeeds (the cache makes completed units hits; the remainder
  executes).
- TSan variant: the same translation unit and the full module set
  compiled with `-fsanitize=thread` into a SEPARATE module directory
  (the stale-BMI rule: instrumented builds never share the cache).
  Probe-verified requirement: a TSan TU must place its `#include`s
  BEFORE the module `import`s (importing first re-emits the module's
  global-module-fragment standard headers and collides with the
  textual includes). TSan reports abort the run (nonzero exit).

## Default toolchain resolution when unconfigured (amendment 2026-12-10)

`resolve_project_toolchain` no longer leaves a project without any
toolchain configuration unresolved. When a project has no `cap-toolchain.toml`
pin, no user default (`~/.cap/config.toml [toolchain]`), no
`.cap/config.local.toml`/`.cap/config.toml` `[toolchain]` tools and no
`--cc`/`--cxx`/`--ar` flags, cap resolves the platform DEFAULT toolchain:
`host_platform()` + `default_toolchain_preference` give the host
`(family, target)`; `cap.toolchain.store::select_installed_default` picks
the highest-version installed match; when nothing matches and
`CAP_TOOLCHAIN_REMOTE` is set, `provision_latest_stable` fetches, verifies
(signature against the embedded anchor list + digest) and installs the
latest stable before selection. A corrupted/ambiguous store entry is
surfaced, not auto-fixed (the M1 rule). Unresolvable defaults (unknown
platform, no store, nothing installed, no remote) keep the previous
behavior: tools stay nullopt and the caller reports the not-configured
diagnostic. Explicit flags and configured tools always win over the
default. Rationale: rustup-like UX — an unconfigured project must build
with the host default, never fail for lack of configuration.

## Frozen run slice — `cap run` (amendment 2026-12-11)

`cap run [<build options>] [-- PROGRAM-ARGS...]` (cargo-UX): the tokens
before `--` are build options and go through `run_standalone` unchanged
(toolchain resolution, pin/default selection, workspace selection,
incremental build, compdb); the tokens after `--` become the program's
`argv[1..]`. The command requires exactly one binary artifact: zero or a
library-only build, or several binaries without `--bin NAME`, is an
invalid_input diagnostic. The program runs via `cap.core.IProcessRunner`
(direct argv, no shell) with `PATH` and `HOME` in its environment — the
cap-test runner convention — no timeout; its stdout/stderr are captured
and printed by `main` after exit, and `cap run` exits with the program's
exit code (signal termination maps to 128+signum). `cap run --help` prints
the run usage; `--help` after `--` belongs to the program. Output capture
(not streaming) is a v1 limitation: interactive stdio programs are not
supported yet.

## Frozen cross slice — `cap build --platform` (amendment 2026-12-11)

`cap build [--platform NAME]` cross-compiles under the host. NAME ∈
{linux, windows, freebsd, macos, wasm} (default linux; an unknown name is
invalid_input at the build entry, before any toolchain probe). The name
maps through cap.toolchain.host's `platform_cross_target`, and the
toolchain is probed by `probe_cross_toolchain`: clang-family drivers get
`--target=<triple>` injected into every compile/link action; dedicated
GCC-family cross drivers must report the platform's own triple. Windows
link artifacts are planned as `artifact.exe` (the PE driver appends `.exe`;
cargo names target binaries that way); other platforms keep `artifact`.
Builds with `.cppm` module sources require a GCC 16-class compiler (the
P1689R5 scan); module-free builds run on clang-family cross toolchains in
no-scan mode. `cap run --platform <non-linux>` is rejected (the host cannot
execute foreign binaries); `cap run --platform linux` behaves like
`cap run`.

## Platform list + per-platform toolchain overrides (amendment 2026-12-11)

`--platform NAME[,NAME...]` accepts a comma-separated list; every name is
validated at parse time against the platform vocabulary and deduplicated
in order. `cap build` runs the pipeline once per platform, in list order:
per-platform build root `<build-root>/<platform>` (a single `linux`
invocation keeps the classic `<build-root>` layout), per-platform artifact
names (`artifact.exe` for windows), the first platform's compdb is the
reported database (each platform's compdb lives in its invocation
directory), and the first failing platform fails the invocation.
Per-platform toolchains: the `CAP_TOOLCHAIN_<PLATFORM>_CC` / `_CXX` / `_AR`
environment trio overrides the base (flags/config/pin) toolchain for that
platform — any member set requires all three (absolute paths). `cap run
--platform` still rejects every value that is not exactly `linux`.

## Test sanitizers (amendment 2026-12-11)

`cap test --sanitizer NAME[,NAME...]` — vocabulary {address, undefined,
thread, memory, leak}; comma-separated list, deduplicated in order, an
unknown or empty name is invalid_input at parse time. Each selected
sanitizer is enabled AND linked on every test build (the
cap.test::run_tests `sanitizers` parameter; `undefined` also gets
-fno-sanitize-recover so a UB report fails the test). Report lines carry
a `[sanitizers: ...]` annotation when any are selected. FAIL detail
rendering: when the first output line is a '=' separator run (the
asan/lsan/tsan report header), the detail is the following line instead
(e.g. `==pid==ERROR: AddressSanitizer: ...`) — non-sanitizer failures
are unchanged. A toolchain without the sanitizer runtimes (the M0 store
bundle ships none; system GCC/Clang do) fails the affected targets'
builds with the compiler diagnostic.
