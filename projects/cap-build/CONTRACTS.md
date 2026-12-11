# Contracts — cap-build

## Public boundary
Responsibility: Native build DAG and execution. Define narrow request/result interfaces in `include/cap/build/`. Interfaces are specifications, not compiled headers yet.

### M1 frozen action planner contract
`cap.build.actions` owns `Action{kind,directory,arguments,inputs,outputs}` and
pure `plan_compile`, `plan_archive`, and `plan_link` functions. Requests own their
strings/vectors. The planner is side-effect free: executable paths and all other
paths are trusted caller inputs after caller workspace validation, but this
boundary still rejects empty, NUL-containing, or non-absolute paths and argv
elements. No caller raw flags, shell, filesystem, process, compiler probing, or
implicit backend. Compile actions have exactly one primary source and output;
the compile database reads `directory`, primary `file`, `arguments`, and primary
`output` from that same action, never by regenerating arguments. Standards,
language inference, module switches, archive order, and link ordering are
specified in [API.md](API.md). Tests: `tests/actions_test.cpp`.
The Linux argv execution smoke is `tests/actions_smoke_test.cpp`; it consumes
only checked-in fixture sources and explicit tool paths, using the injected
`IProcessRunner` (no shell). It resolves `m` through the GCC driver used for the
planned C link, preserves the absolute SDK operand in argv and inputs, then runs
the consumer. Run it from the repository root after building
`cap.core.diagnostic`, `cap.core.process`, `cap.build.actions`, and
`cap.toolchain.host` named modules:

```sh
<actions-smoke-test> \
  /home/linuxbrew/.linuxbrew/bin/g++-16 \
  /home/linuxbrew/.linuxbrew/bin/gcc-16 \
  /usr/bin/ar \
  "$PWD/projects/cap-build/tests/fixtures/actions-smoke"
```

The tool arguments above are explicit trusted local paths, not values read from
a manifest or workspace. The smoke test submits each planned action's
`arguments` unchanged to `IProcessRunner`; only `PATH` is allowlisted for the
GCC driver's internal linker lookup.

### M1 GCC module scan
`cap.build.modules` accepts only canonical C++ module-mode compile actions.
Its projection keeps the original driver's cwd, preprocessing options and
source, replacing compile/output switches with GCC 16 `-M` P1689 reporting
switches and an absolute caller-owned report path. It has no filesystem or
process access and does not alter compile actions or compdb rows. The JSON
parser accepts version/revision 0/0, rejects duplicate decoded keys at every
JSON object depth, requires one matching primary output, and returns named
module provides/requires; header units and unknown schema shapes fail closed.
Ordering validates unit/object identities, resolves imports only among the
supplied units, rejects duplicate providers, missing providers and cycles, and
uses a lexical ready set for deterministic ties. Ordinary TUs may provide
nothing. Tests are in `tests/modules_test.cpp`; the GCC 16 provider/importer
and empty-map integration is `tests/module_mapper_gcc_smoke_test.cpp`. The
smoke exports the actual GCC compile actions through `cap.compdb::to_json`,
checks the same database with clangd's experimental module support and GCC
query driver, then links and runs the two objects. The native executor owns
scan execution and target-scoped dependency visibility.
Run it from the repository root after compiling the diagnostic, process,
actions, modules and compdb named modules:

```sh
<module-mapper-gcc-smoke-test> \
  /home/linuxbrew/.linuxbrew/bin/g++-16 \
  /home/linuxbrew/.linuxbrew/bin/clangd \
  "$PWD/projects/cap-compdb/fixtures/workspace" \
  "/absolute/fresh/scratch directory"
```

`ModuleMap` is the single caller-approved source of external named-module
bindings: logical name to absolute lexically canonical `.gcm` path. The map
does not establish that a BMI exists; the caller verifies provider outputs.
Its pure formatter validates every binding and emits GCC mapper rows in
logical-name order, preserving spaces and ending nonempty output with a
newline; NUL/control bytes, relative/lexically unnormalized paths and invalid
names fail with `invalid_input`.
The two-argument ordering overload treats valid external providers as already
built, without producing compile actions. A local/external provider name
collision and any import absent from both sets fail. The original one-argument
ordering behavior is unchanged. The native executor consumes the approved map
only when C++ actions are present; C-only targets do not validate or write an
unused map.

### M1 resolved link inputs
`LinkRequest.system_libraries` contains ordered absolute, NUL-free SDK operands
from `cap.toolchain.host::resolve_system_libraries`, not names or flags. The
planner copies each operand unchanged into argv and records it unchanged in
`Action.inputs`, after objects and archives and in the same order, including
duplicates. A path may be a linker script and is never inspected here.

`plan_link_inputs` consumes ordered direct archive IDs, caller-owned archive
facts (`id`, absolute output, ordered direct prerequisite IDs, ordered resolved
system operands), and the binary's ordered resolved SDK operands. It validates
all fact identities, output paths and SDK operands, but only traverses and
validates references in the reachable closure. Depth-first discovery follows
declared order; emission selects the earliest-discovered ready archive, where
ready means all reachable dependents have been emitted. Each archive is emitted
once before its prerequisites, even when a prerequisite is also a direct root.
Requirements concatenate as
binary first, then archive requirements in emitted archive order, without
deduplication. Reachable cycles and invalid references fail with
`invalid_input`; unrelated cycles do not affect the closure. This pure planner
does not execute, archive/link, discover tools or resolve libraries. Tests:
`tests/link_inputs_test.cpp`.
`tests/link_diamond_test.cpp` takes explicit trusted GCC, ar, fixture directory,
and absolute libz SDK operand arguments. It executes planned compile, archive
and link argv, checks argv and inputs, runs the consumer, and verifies that
both premature leaf placement and an omitted SDK operand fail the real link.

### M1 standalone native binary executor
`cap.build.native_binary` owns one binary only. The caller supplies an exclusive,
canonical private build directory, explicit trusted absolute compiler and C++
link-driver paths, ordered `CompileRequest`s, and direct-child outputs. Compile
cwd equals the private directory. The engine validates paths and collisions
(including `compile_commands.json` and `gcm.cache`) before any process starts.
It uses `plan_compile`, `plan_module_scan`, `parse_module_scan`,
`order_module_units`, and `plan_link`; it never rebuilds argv independently.
All scan and link plans are validated before any process. C++ units are scanned
before compilation, then compile actions run serially in module dependency
order. Link inputs stay in caller request order: module dependency order governs
compile scheduling, not link argument ordering. The filesystem seam reads only
scan reports; an injected metadata-only callback verifies regular non-symlink
reports and outputs. No produced executable is run. Each action has a
two-minute timeout. `ProcessSpec` allowlists the environment variable name
`PATH`; it does not set its value or restrict tools the compiler may discover.
The caller/runner must supply a trusted `PATH` suitable for compiler child
tools (for example, the local GCC linker lookup). No fixed value or child-tool
restriction is enforced by this engine. This is non-hermetic local execution,
not a sandbox. First failure stops the sequence and reports process stderr,
exit status, or timeout. Tests: `tests/native_binary_test.cpp`,
`tests/native_binary_gcc_smoke_test.cpp`, and
`tests/native_binary_link_gcc_smoke_test.cpp`.

`NativeBinaryRequest.link_inputs` is a default-empty, owned `LinkInputs`
value. Its ordered archive paths and SDK operands must be absolute paths;
`plan_link` validates them before any process starts. The executor passes both
vectors unchanged to the terminal action and rejects collisions with object,
executable, and generated scan-report paths before any process starts.
Repeated SDK operands remain repeated. Archive ordering, resolution, and
filesystem inspection remain caller responsibilities. The real-link smoke
prepares the existing C diamond archives with explicit `plan_compile` and
`plan_archive` actions, then invokes `run_native_binary` and verifies runtime
output plus actual failures for premature shared-archive order and a missing
SDK operand.

### M1 standalone native static archive executor
`cap.build.native_binary` also exports `NativeArchiveRequest`, containing the
private directory, explicit trusted absolute archiver, direct-child archive
output, and ordered compile requests; `NativeArchiveResult` contains that
verified archive path and the exact compile actions executed. `run_native_archive`
uses the same injected process runner, report filesystem and metadata-only
output checker as `run_native_binary`. It validates all compile and terminal
archive plans, paths and collisions before the first subprocess, scans and
orders module-enabled C++ units before compiling, then executes serially and
verifies every output. Its final argv comes exclusively from `plan_archive`.
The archive is never read or executed by the engine. Processes are bounded to
two minutes; first failure returns its diagnostic and stops subsequent work.
Tests: `tests/native_archive_test.cpp` and
`tests/native_archive_gcc_smoke_test.cpp`; the latter must link and run an
independent consumer against the produced archive.

### Opt-in cross-target module handoff
`NativeBinaryRequest::workspace_modules` and
`NativeArchiveRequest::workspace_modules` are appended optional `ModuleMap`
inputs. Disengaged preserves standalone argv and filesystem behavior exactly;
engaged empty explicitly enables workspace mapping. External BMI paths must be
regular files before any compiler process. Missing imports and local/external
provider conflicts fail closed.

Opt-in execution formats the external and local provider bindings with
`format_module_map`, atomically writes a private `.cap-module-map`, and adds
`-fmodule-mapper=<path>` to each executed compile action. Local BMIs use
deterministic direct-child `.cap-bmi-<ordinal>.gcm` paths, and mapper/BMI
metadata is recorded after each action's primary source/object entries.
Collisions are rejected before compilation. Every local BMI is verified as a
regular file before success; archive results expose only those verified local
bindings. This GCC-specific local handoff is not a sandbox or portable cache
contract.
The mapper is written only through the injected `IFileSystem::write_atomic`
and verified through the metadata callback. An engaged map on a C-only target
does not write a mapper or alter C compile argv.
If a C++ action reaches any external provider directly or through local
providers, its compile metadata includes every approved external BMI path
once, in deterministic order, in addition to the required local BMI paths.

The real cross-target engine smoke is
`tests/native_workspace_modules_gcc_smoke_test.cpp`. Its positional arguments
are absolute `CC CXX AR CLANGD WORKSPACE_FIXTURE FRESH_SCRATCH`; it builds
the provider archive and consumer in separate target directories, then writes
one exact `compile_commands.json` to `FRESH_SCRATCH/compile_commands.json`
using `cap.compdb::to_json` over the returned executed compile actions. The
same database is checked with clangd, experimental module support and an
explicit compiler query-driver.

### Scoped C++ Core Guidelines review
The handoff follows F.2/F.3 by keeping validation, mapper preparation and
per-action output verification in separately named private functions;
`run_native` coordinates the existing scan/compile/terminal sequence.
F.16 uses values for booleans and const references for owned collections and
adapters. F.17/F.20 avoid an output-reference parameter: the private executor
returns `NativeExecutionResult`. F.18/F.19 need no move-from or forwarding
parameter API. F.21 returns the related compile actions and provider map in
that result value. F.43 returns owned values and does not expose references to
local state. F.53 lambdas capture only for immediate synchronous standard
algorithm calls; none escape or outlive their local inputs.

## Required contract fields
- Request: typed input identity, configuration, target/host context as applicable, cancellation token, provenance.
- Result: typed value or structured diagnostic with code, location, causal chain, remediation.
- Determinism: stable ordering and canonical encoding for persisted/hashed output.
- Ownership: caller owns request; returned artifacts immutable or move-owned; no dangling filesystem or string views.
- IO: injected adapter for filesystem/process/network; no hidden global mutable state.
- Errors: invalid input, missing resource, unsupported capability, integrity failure, cancellation, transient IO.
- Compatibility: version all serialized protocols and files; migrations require ADR and golden fixtures.

## Module-specific invariant
Immutable planned graph; declared inputs/outputs; separate test actions; no external build-system invocation.

Resolve declared system libraries through the selected target toolchain or SDK. Preserve declared ordering, propagate static library requirements to their final link consumers, and record resolved inputs in link actions and fingerprints. For standalone installation, collect the target's transitive runtime shared-library graph as specified in [ADR-0008](../../docs/ADR/0008-system-linkage-and-standalone-install.md).

Run authorized `build.lua` declarations as isolated native generator actions. Publish only verified outputs and complete generators before scanning dependent compile units per [ADR-0009](../../docs/ADR/0009-lua-build-scripts.md).

## Contract tests
Incremental header edits, module BMI invalidation, linker order, parallel cancellation, cyclic graph, platform filtering.

## Acceptance
Every public API has documented pre/postconditions, unit and integration tests, benchmark for hot paths and explicit failure behavior before implementation is considered complete.

## Exhaustive planned type inventory
See [API.md](API.md). Every type there requires a public contract and verification before merge.

## v1.4 normative additions
Schedule with CPU/memory admission, resource classes, bounded fairness, cancellation of child process trees and no partial output publication (`../../docs/SCHEDULER.md`). Strict/audit/off isolation must be explicit; strict mode fails if unsupported, audit/off must not claim hermeticity (`../../docs/BUILD-ISOLATION.md`). Emit stable action lifecycle events and cache-miss explanations (`../../docs/BUILD-OBSERVABILITY.md`). Include tests for memory starvation, generator races, process cancellation and undeclared reads.

## Frozen G3 slice — GCC depfile decoding (2026-12-08)

Ported 2026-12-08 from the M2 reference (`amp.build.depfile` on
`work/stage2-sdk-review-candidate`) into `cap.build.depfile`
(depfile.cppm), re-verified against the M2 contract and adapted to this
tree (behavior unchanged). Pure synchronous function — no IO, no
process, no synchronization primitives (ADR-0027 trivially satisfied):

- `parse_gcc_depfile(report, expected_object)` decodes one pinned GCC
  16 dependency rule: an exact absolute target spelling followed by its
  ordered prerequisites; LF-terminated report; backslash-continuation
  lines; GCC token escaping (`$$` -> `$`, backslash runs per the GCC
  encoding, `#` outside strings); control bytes rejected. Malformed,
  unsupported, mismatched-target or multi-rule input is invalid_input.
  The decoded list does not retain either borrowed view and — because
  the GCC encoding is not injective — does not by itself establish
  cache safety (the caller pairs it with the action fingerprint).
- Test: the M2 inline escape/negative suite verbatim, plus a real-GCC
  report generated at runtime (explicit `--cxx`-style tool path argument,
  the house pattern): tricky local header names (space, backslash,
  hash, dollar, tab) round-trip through `gcc -MD` and decode back to
  the original spellings. The M2 retained host-local report fixture was
  not checked in and is not ported.

## Frozen G3 slice — build plan graph (2026-12-08)

Ported 2026-12-08 from the M2 reference (`amp.build.plan` on
`work/stage2-sdk-review-candidate`) into `cap.build.plan` (plan.cppm),
re-verified against the M2 contract and adapted to this tree (behavior
unchanged). Pure synchronous validation — no IO, no process, no
synchronization primitives (ADR-0027 trivially satisfied). The M2
scheduler that consumes this graph is ported in the follow-up slice
with its ADR-0027 adaptation (the M2 mutex/condition_variable worker
design is a banned-symbol violation and is re-expressed over
std::atomics).

- `ActionResources{cpu_weight, estimated_peak_memory_bytes}` — positive
  scheduler hints; neither value enforces admission.
- `PlanNode{action, predecessors, resources}` — one owned action, its
  direct predecessor indices in caller order, and its hints.
- `BuildPlan::create(nodes)` — validates and owns the graph without IO:
  action shape (compile/archive/link only; absolute NUL-free directory;
  nonempty argv with an absolute NUL-free executable; nonempty absolute
  inputs; nonempty normalized absolute outputs — no empty/`.`/`..`
  components, no trailing slash; exactly one output for non-compile
  actions; strictly positive resources); per-node argument validity;
  globally unique output identities; predecessor validity (in range, not
  self, not repeated per node); every generated input has a distinct
  direct producer; and acyclicity (Kahn topological check, skipped when
  the input order is already topological). Failures are invalid_input
  naming the offending node index. The plan borrows its nodes in the
  original caller order until destroyed/moved; `nodes()` on an rvalue is
  deleted.
- Test: a dedicated validation suite (the M2 suite covered the plan
  only through the scheduler test): valid graphs, order preservation,
  and every documented rejection class including cycles and duplicate
  producers.

## Frozen G3 slice — resource scheduler, ADR-0027 adaptation (2026-12-08)

Ported 2026-12-08 from the M2 reference (`amp.build.scheduler` on
`work/stage2-sdk-review-candidate`) into `cap.build.scheduler`
(scheduler.cppm). The M2 interface and semantics are re-verified and
carried over unchanged; the M2 worker design (one mutex + condition
variable shared by all workers) is a banned-symbol violation under
ADR-0027 and is re-expressed over std::atomics.

- Interface (unchanged from M2): `ScheduleLimits{cpu_weight,
  memory_bytes, compile_jobs, archive_jobs, link_jobs}` (positive
  capacities; zero limits or an action exceeding a capacity is
  invalid_input); `IActionExecutor::execute(action, stop) -> Status`
  (concurrent injected executor, validates private outputs);
  `ScheduledActionState{succeeded, failed, cancelled, blocked}`;
  `ScheduledActionResult{state, diagnostic}`; `ScheduleReport{actions,
  peak_cpu_weight, peak_memory_bytes}`;
  `execute_plan(plan, limits, executor, stop) -> Result<ScheduleReport>`.
- Semantics (unchanged from M2): admission respects per-kind capacities
  and the cpu/memory budgets; peaks are high-water marks of admitted
  totals; the first executor failure, cancellation diagnostic or
  callback exception halts admissions (in-flight actions run to
  completion); unstarted nodes report cancelled after a cancellation
  halt; callback exceptions are captured per node and the lowest-indexed
  one is rethrown after all workers join; a stop requested before the
  run cancels every node without starting any.
- ADR-0027 adaptation: one scheduler thread owns every admission,
  reaping and report decision (the M2 locked worker-loop logic becomes
  single-threaded code); worker threads coordinate through per-slot
  std::atomics — the scheduler writes the node index and stores the
  slot state admitted (release); the worker executes and stores the
  status/exception and the finished state (release); the scheduler
  acquires the finished state and reclaims the slot. Idle waiting is
  yield-with-backoff spins on the atomic states (no condition
  variables); shutdown is a terminal slot state. Memory orderings are
  documented at each site. Shortcut: spin waits burn CPU where M2 slept
  — recorded; revisit if the scheduler benchmark regresses (the G3
  benchmark records this design's admission latency).
- Tests: the M2 scheduler_test is ported (its fake executor's
  gate synchronization is test-only — the production scan excludes
  tests): empty plan, serial chains, capacity budgets (cpu/memory/
  per-kind), peaks, failure halt, cancellation, exception rethrow,
  diamond and dependent-order behavior.

## Frozen G3 slice — scheduled native execution (2026-12-08)

Ported 2026-12-08 from the M2 reference (the schedule wiring of
`amp.build.native_binary` on `work/stage2-sdk-review-candidate`) into
the current `cap.build.native_binary`, adapted to this tree's module
handling (logical-name edges instead of M2's P1689 BMI-path mapping).
Contract frozen before code:

- `NativeSchedule{ScheduleLimits limits{}}` — target-local admission
  capacities. `run_native_binary`/`run_native_archive` take an optional
  borrowed `const NativeSchedule *schedule = nullptr`: null keeps the
  serial path byte-for-byte (current behavior); non-null runs the
  target's compile actions + terminal through
  `cap.build.scheduler::execute_plan`.
- Plan shape: one node per compile action in module order, plus the
  terminal (archive/link) node with every compile as predecessor.
  Compile-to-compile edges come from the scanned module metadata: a
  consumer unit whose `required_modules` intersect a producer unit's
  `provides` depends on that producer (the producer's BMI exists before
  the consumer compiles). Resource hints: {cpu 1, 512 MiB} per action —
  M2's conservative scheduled constant (the serial path keeps {1, 1}).
- `NativeActionExecutor` (module-internal): `run_action` (direct-argv
  process, 2-minute bound, exit/timeout diagnostics) then
  `verify_compile_outputs` (every declared output checked) — the M2
  adapter semantics.
- Report handling (M2): a failed action returns its diagnostic
  verbatim; any other non-succeeded state (cancelled/blocked) returns
  the cancellation diagnostic; a stop requested during the run returns
  cancellation. The executed compiles are collected in plan-node order
  (the existing result contract).
- Cancellation: the scheduled path runs under a local never-stopped
  StopToken — cancellation plumbing through the CLI/build flow is
  deferred to the Fixture 7 slice (G4), recorded with rationale.
- Tests: a gated fake process runner proves two compiles enter
  concurrently before release (the parallelism observable) and the
  artifact correctness path; the real-toolchain smoke patterns stay
  green through the unchanged serial default.

## Frozen G3 slice — action identity + cache lookup (2026-12-08)

The M2 action-identity port (`cap.build.action_key`, pure v1 SHA-256
fingerprint; wire domain renamed `amp.action-key` -> `cap.action-key`
per ADR-0023 with the M2 golden reproduced exactly before the rename
and the test golden regenerated deterministically) plus the new
execution-cache wiring frozen here before code:

- `run_native_binary`/`run_native_archive` take an optional borrowed
  `const std::string *cache_root` — the caller-owned canonical stable
  CAS root (the store validates it per call). Null keeps the
  uncached behavior byte-for-byte. The CLI does not pass it yet:
  enabling it on header-dependent trees requires the depfile
  prerequisite tracking of the follow-up slice (plan_compile's argv
  carries no -MD/-MF today — an M1 frozen planner contract — so
  prerequisite observation is its own refinement slice); recorded with
  rationale, not waived.
- Compile actions only are cached (the expensive unit); the terminal
  (archive/link) always executes and is never recorded — executable
  materialization needs a file-mode operation outside the injected
  seam and terminals are cheap (recorded).
- Per compile action (inside NativeActionExecutor, so the serial and
  scheduled paths share one flow):
  1. Input digests: every action input file is read through the
     injected filesystem and hashed (missing/unreadable input
     propagates its diagnostic — fail closed).
  2. Key: compute_action_key(action, context, digests). The frozen
     context: protocol version 1; toolchain digest = SHA-256 of the
     target's tool paths (compile tools in request order, then the
     terminal tool, newline-separated; recorded shortcut: in-place
     tool replacement at the same path is not detected — version
     probing is G5 hardening); environment digest = SHA-256 of the
     runner's env allowlist ("PATH"; recorded: allowlist identity,
     not env values); target = the terminal output path; profile =
     "default"; features empty; isolation off.
  3. Lookup: load_action_result(cache_root, key, outputs.size()). A
     corrupted entry yields the store's integrity_failure verbatim and
     fails the build (Fixture 2 rule: corrupted cache fails before any
     artifact is reported; never silently re-executes). A missing
     record — or a missing referenced blob — is a miss.
  4. Hit: each output is materialized with write_atomic (the verified
     blob bytes); the action does not execute.
  5. Miss: execute (run_action + declared-output verification), then
     the outputs are read and published with store_action_result
     (atomic record publication; a publication failure propagates —
     fail closed, recorded).
- Soundness note: module consumers read the producer's BMI at lookup
  time; the scheduler edge / module order guarantees the producer ran
  (or materialized) first, so the BMI exists and the consumer's key
  covers its exact bytes.
- Header-level invalidation (depfile prerequisites inside the key) is
  the follow-up slice's deliverable; until it lands the cache must not
  be enabled from the CLI (above).

## Refinement — depfile prerequisites in the action key (2026-12-08, G3)

The M1 planner contract is amended (recorded, not waived): `plan_compile`
emits `-MD -MF <primary-output>.gcc.d` before `-c` — every compile
action writes a GCC dependency report beside its object. The actions
test goldens are updated; the compdb fixture harness synthesizes its
own actions and is unaffected.

`cap.build.native_binary` reserves each depfile path (direct child of
the build directory; collision-checked against inputs/outputs/scan
reports/mapper/terminal inputs through the reserved-report set) and the
cache flow consumes it:

- The cache layer (compile actions only) reads the action's depfile
  when it exists and augments the keyed input set with its absolute
  prerequisite paths not already declared inputs (deduplicated;
  non-absolute prerequisites are invalid_input — fail closed; a
  malformed depfile propagates the decoder's diagnostic; a missing
  depfile means no prerequisites — first build).
- Lookup computes the key over the augmented inputs (the previous
  build's depfile); a miss executes and then publishes under the key
  computed from the freshly written depfile (the complete key), so the
  next build hits. A successful compile whose depfile is absent (GCC
  anomaly) is NOT recorded — the next build misses and retries
  (self-correcting).
- Invalidation semantics: a header edit changes a prerequisite digest
  -> the affected compile's key changes -> it recompiles; an unrelated
  compile's key is unchanged -> it hits ("invalidates only affected
  nodes"). The M2 decoder-ambiguity warning is addressed fail-closed:
  an ambiguous decode yields prerequisite names that do not resolve to
  files, and the digest read fails the build rather than serving a
  stale hit.
- System-header prerequisites are hashed like any other prerequisite
  (correctness first; an mtime fast path is a future optimization).
- CLI: the build flow enables the action cache at
  `<build_root>/.action-cache` (created, then canonical); wiping the
  build root yields a cold action cache while `<root>/.cap/store`
  (the source CAS) survives — the Fixture 2 shape.

GCC 16 emits additional module rules and `CXX_IMPORTS` lines for TUs
importing a module (the plain module-mode TU keeps the classic
single-rule report). The cache layer parses the FIRST complete rule of
the report — the file prerequisites; the BMI/module metadata is already
a declared action input — so the single-rule M2 decoder is unchanged.

Module export compiles (declared outputs beyond the single object —
the BMI beside it) keep depfile tracking OFF: GCC 16 writes their
dependency reports with a multi-target continued target line
(`object.o bmi.gcm:` across continuations) that the single-rule M2
decoder does not read. They remain cached on their declared inputs
(source, mapper, flags, BMI inputs — digested at lookup), so source /
mapper / flag edits invalidate them; the recorded gap: header edits
inside module interface units do not invalidate until depfile-format
support lands (decoder extension or scan-report prerequisites — a
follow-up decision, not waived silently).

## Frozen G4 slice — build cancellation plumbing (2026-12-08)

Completes the deferred cancellation plumbing (scheduled native execution
slice) for the Fixture 7 observable "clean mid-operation cancellation
(process trees terminated)".

- `NativeSchedule` gains a borrowed `const cap::core::StopToken *stop =
  nullptr` member (null = never stop). The scheduled path executes the
  plan with `*schedule->stop` when supplied.
- `run_native_binary`/`run_native_archive` gain a trailing optional
  `const cap::core::IAsyncProcessRunner *async_runner = nullptr`
  (null = synchronous execution, existing behaviour unchanged; the
  seven synchronous test fakes keep working).
- Action execution with a stop token:
  - before launching an action, a requested stop fails the action with
    an `cancellation` diagnostic without spawning anything;
  - with an async runner supplied, the action runs through
    `run_async(spec, stop)` using the documented non-coroutine poll
    (`await_ready()`/`yield()`/`await_resume()`); the runner terminates
    the child's whole process group on stop and sets the additive
    `cancelled` flag, which the executor maps to a `cancellation`
    diagnostic;
  - without an async runner, the synchronous `run` is unchanged (the
    2-minute per-action timeout bounds the in-flight action; the
    pre-launch stop check still applies).
- The scheduler admits no new actions once stop is requested; the
  affected target fails; callers never report success for a cancelled
  build.

## Cross-compilation target + no-scan mode (amendment 2026-12-11)

- `CompileRequest.target` / `LinkRequest.target` (std::string, empty =
  host): a nonempty triple makes `plan_compile`/`plan_link` inject
  `--target=<triple>` right after the tool (the cap build --platform path
  for clang-driven toolchains). A NUL inside the target is an invalid
  compile/link request. `ArchiveRequest` is unchanged (archivers are
  target-agnostic).
- `NativeBinaryRequest.module_scan` / `NativeArchiveRequest.module_scan`
  (default true): false disables the per-action P1689R5 module scan
  (compilers without `-fdeps-format` support — clang-family cross
  toolchains). In no-scan mode no `.p1689.json` report is reserved or
  executed and module ordering degrades to the deterministic action order
  (map key order over object paths). The CLI permits no-scan mode only for
  module-free builds; `.cppm` module sources and workspace BMI mapping
  require the scan (a GCC 16-class compiler).
- `plan_module_scan` tolerates the optional `--target=<triple>` slot right
  after the tool (nonempty value) and keeps it in the scan projection, so
  module scans compile for the build's target.
