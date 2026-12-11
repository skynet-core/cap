# Contracts — cap-toolchain

## Public boundary
Responsibility: Managed compiler and SDK lifecycle. Define narrow request/result interfaces in `include/cap/toolchain/`. Interfaces are specifications, not compiled headers yet.

### M0 managed toolchain bundle lifecycle (frozen 2026-12-09, T01)
Normative basis: ADR-0028 (frozen architecture) + owner decisions recorded
there 2026-12-09 (GCC first; upstream GCC tarball + commit pin, stable
releases only; dev local ed25519 keypair with the public key embedded in
cap, private key to GitHub CI secrets before the first public release).
M0 proves one bootstrap toolchain end to end: source build → pack → sign →
local-folder fetch → verify → immutable install → probe via
`cap.toolchain.host`. The system toolchain is used ONLY by the dev
source-build pipeline, never for user projects.

#### M0 identity
A toolchain identity is `(family, version, target)`. The canonical id is
`family-version-target` (e.g. `gcc-16.2.1-x86_64-linux-gnu`). Validation at
every boundary: `family` matches `[a-z][a-z0-9_-]*`; `version` is one or
more dot-separated decimal components; `target` is one of the supported
whitelist triples — M0: `x86_64-linux-gnu` / `x86_64-pc-linux-gnu`;
extended 2026-12-10 by the platform-default-toolchain amendment (below).
Violations are `invalid_input`.

#### M0 bundle archive
A bundle is a deterministic `.tar.zst` archive with the fixed layout
`bin/cc`, `bin/cxx`, `bin/ar`, `lib/`, `include/`, `manifest.toml`
(`lib/` and `include/` may be empty but must be present). Extraction
validation (store): the top level is exactly {manifest.toml, bin, lib,
include}; `bin/` contains exactly {cc, cxx, ar} (regular, executable);
`lib/` and `include/` carry unrestricted runtime/header content (M0
completion amendment 2026-12-09: a real toolchain's `lib/` holds the full
install tree — the strict "nothing else" reading applies to the top level
and `bin/` only); no symlinks anywhere. Frozen archive rules, enforced on
both pack and extract:

- Entries are sorted by path; tar header `mtime`, `uid`, `gid`, `uname`,
  `gname` are normalized to zero; modes are fixed (executables `0755`,
  everything else `0644`, directories `0755`).
- **No symlinks at all** (M0 tightening of ADR-0028's escape rule: any
  symlink entry is rejected, simplifying determinism and safety).
- Entry paths are relative, NUL-free, contain no `..` component and are
  not absolute; after normalization every entry must resolve inside the
  install root (zip-slip rule).
- The bundle digest is the SHA-256 (64-char lowercase hex) of the exact
  archive bytes; it content-addresses the bundle everywhere (catalog,
  store, diagnostics).

#### M0 bundle manifest (`manifest.toml`, inside the archive)
```toml
manifest-version = 1

[toolchain]
family  = "gcc"
version = "16.2.1"
target  = "x86_64-linux-gnu"

[source]
upstream-url    = "https://ftp.gnu.org/gnu/gcc/gcc-16.2.1/gcc-16.2.1.tar.xz"
upstream-commit = "<40-char lowercase hex of the release tag commit>"

[components]
cc  = "<64-char lowercase hex sha256 of bin/cc>"
cxx = "<64-char lowercase hex sha256 of bin/cxx>"
ar  = "<64-char lowercase hex sha256 of bin/ar>"
```
`manifest-version` MUST be exactly `1` (any other value:
`unsupported_capability`; migrations require an ADR + golden fixture).
All three components MUST exist as regular files and their digests MUST
match `[components]` (mismatch: `integrity_failure`). `upstream-url` MUST
be an `https://` URL of an official upstream stable release;
`upstream-commit` MUST be 40-char lowercase hex.

#### M0 signed catalog
`catalog.toml` (versioned TOML) lists bundles:
```toml
catalog-version = 1

[[toolchain]]
id      = "gcc-16.2.1-x86_64-linux-gnu"
family  = "gcc"
version = "16.2.1"
target  = "x86_64-linux-gnu"
sha256  = "<64-char lowercase hex bundle digest>"
size    = <exact archive byte count>
path    = "gcc-16.2.1-x86_64-linux-gnu.tar.zst"
```
Validation: `catalog-version` exactly `1`; unique `id`s; every field
present and grammar-conforming; `size` a positive integer; `path`
relative, NUL-free, no `..`, resolving inside the archive root. The
catalog is signed **ed25519 in minisign format**: a companion
`catalog.toml.minisig` with exactly two lines — an untrusted comment and a
base64 payload decoding to 72 bytes (64-byte signature + 8-byte key id) —
covering the exact `catalog.toml` bytes. cap verifies against a **list**
of embedded trusted ed25519 anchors (amendment 2026-12-10: the build injects
`CAP_TOOLCHAIN_ANCHORS_HEX`, a semicolon-separated list of 64-char hex
public keys; M0's single dev key is simply a one-element list, and an absent
list falls back to the single legacy `CAP_TOOLCHAIN_ANCHOR_HEX`). The file's
key id MUST equal `SHA-512(key)[0:8]` for ANY key in the list, and the
signature MUST verify under that same key. Any signature or key-id failure:
`integrity_failure`; an empty/malformed list fails closed (`invalid_input`).
This lets cap trust several signers at once (e.g. the dev key plus the
toolchain-server key) and supports key rotation.

#### M0 verification order (strict, frozen)
**Catalog signature → catalog parse/validate → per-bundle archive SHA-256
vs catalog `sha256`/`size` → safe extraction (archive rules) → component
digests → install.** Any failure aborts the whole operation with the mapped
diagnostic; no partial state is ever published. There is no mode that
skips a step.

#### M0 store
Verified bundles install to an immutable content-addressed store at
`~/.cap/toolchains/<64-hex-digest>/` (location configurable). Install:
extract to a sibling staging directory (`.staging-<random>` on the same
filesystem), run manifest + component validation, then atomically rename to
`<digest>/`. An existing `<digest>/` is reused (de-duplicated by digest;
atomic rename makes partial states impossible). Uninstall removes by
digest. **There is no PATH fallback, ever**: cap uses a toolchain only if
it is verified in the store; absence is a `missing_resource` diagnostic.

#### M0 archive source
M0 sources are a local folder (plain path or `file://` URL; config or
flag). Access goes through an injected archive adapter (fetch catalog,
fetch bundle by catalog entry); the identical pipeline runs unchanged when
the same format is later served from the remote archive (no client change).
Missing/unreachable resources yield `missing_resource`/`transient_io`
diagnostics — never a silent fallthrough to the system toolchain.

#### M0 selection
The per-project pin is `cap-toolchain.toml` `[toolchain]`
(family/version/target; parsed and validated by `cap.cli.toolchain_source`
since cargo-UX #3). M0 resolves the pin against the store: installed →
use; not installed → `missing_resource` (auto-provisioning is M2). With no
pin, a configured default is used; with neither, an error.

M1 implementation note (2026-12-10): the configured default lives in
`$HOME/.cap/config.toml` `[toolchain]` (the same grammar as the pin; a
malformed or incomplete section is `invalid_input`). Managed resolution
(precedence, fully): explicit flags > project pin > user default >
`.cap/config.local.toml` > not-configured error. A default identity
resolves and auto-provisions (M2) exactly like a pin; the managed path
outranks `.cap/config.local.toml` when an identity is configured.

#### M0 error contract
Every operation returns `core::Result<T>` or a structured diagnostic; the
failure taxonomy is frozen: `invalid_input` (grammar/layout/schema
violations, non-absolute paths), `missing_resource` (absent catalog/
bundle/store entry/uninstalled pin), `unsupported_capability` (unknown
family, mismatched target, foreign manifest/catalog version),
`integrity_failure` (bad catalog signature or key id, archive/bundle/
component digest or size mismatch, zip-slip, absolute/`..`/symlink entry),
`cancellation` (stop token during fetch/extract/install), `transient_io`
(read/write/stage/rename failure, unreachable source). Diagnostics carry
the failing path/digest context; causal chains preserve the verification
step that failed.

#### M0 contract fixtures (golden, frozen inventory)
Valid bundle + catalog + signature (happy path); tampered bundle (digest
mismatch); tampered catalog (signature/key-id failure); zip-slip entry
(`../x`); absolute-path entry; symlink entry; foreign `manifest-version`
(`2`); component digest mismatch; missing catalog; truncated archive;
interrupted install (staging cleaned, no partial `<digest>/`); concurrent
installs (one winner, no partial state); offline source. Golden bytes are
generated by the frozen deterministic packer/signer and committed with
T02 (the verifier they exercise does not exist yet — fixture generation
is blocked on it by design, not skipped).

#### M0 dev source-build pipeline (producer side)
Fetch the pinned upstream stable tarball (URL + commit recorded in the
bundle manifest; tarball checksum verified before unpacking) → configure
and **build from source**, bootstrapped by the system toolchain (the only
place it is used) → assemble the bundle layout → pack deterministically →
sign the catalog with the dev key → place catalog + bundle in the local
archive folder. M0 delivers ONE bootstrap toolchain (GCC, host target)
through this pipeline.

#### M2 auto-provisioning (amendment 2026-12-09)
A pin that does not resolve to an installed store toolchain
(`missing_resource`) is auto-provisioned on demand when
`CAP_TOOLCHAIN_ARCHIVE` names an archive folder:
`cap.toolchain.provision::provision_pinned` fetches the signed catalog,
verifies the ed25519 signature against the embedded anchor, locates the
entry matching the pinned identity and installs it through the frozen M0
lifecycle — verification steps identical to `cap toolchain install`, only
the trigger differs. A corrupted or ambiguous store (`integrity_failure` /
`invalid_input`) is never auto-"fixed"; the diagnostic surfaces. Without an
archive source: `missing_resource` with install guidance.
`cap.cli.toolchain_source::resolve_project_toolchain` orchestrates the
precedence: flags > pin→store (auto-provision) > config > not-configured.

#### M3 capability probe (amendment 2026-12-10)
`cap.toolchain.capabilities` probes the resolved C++ compiler BEFORE any
build work: `-fmodules` acceptance and P1689R5 dependency scanning
(`-fdeps-format`/`-fdeps-target`/`-fdeps-file` with `-MD`/`-MF`), each via
an isolated minimal syntax-only invocation over an empty TU (no writable
outputs; /dev/null deps targets; no -std — flag acceptance is
standard-independent; direct argv, empty environment, bounded 10s — the
house probe rules). `require_build_capabilities` enforces both features
with an `unsupported_capability` diagnostic naming the missing flags, the
compiler and the GCC-16-class requirement — replacing raw mid-build
compiler errors (grounded: g++ 14 rejects -fmodules; clang 23 accepts
-fmodules but rejects the GCC-specific -fdeps-* flags). SDK/system-library
resolution already runs against the SELECTED toolchain (the build seam
probes the resolved tools), completing M3's second half.

#### Platform-default toolchain (amendment 2026-12-10)

`cap new` / `cap init` provision the platform-default toolchain
rustup-like. `cap.toolchain.host` adds `host_platform()` (compile-time
OS/arch detection — the cap binary's own target, which works before any
managed toolchain exists) and `default_toolchain_preference(os, arch)`
mapping a platform to its default `(family, target)`: linux→gcc,
freebsd/macos→clang, windows→msvc (x86_64/aarch64 only; else nullopt).
`cap.toolchain.catalog` extends the target whitelist (see M0 identity
above) to the triples that mapping produces and adds
`compare_toolchain_versions` (dotted-numeric; missing trailing segment ==
0) and `select_latest_stable` (the highest-version entry for an identity —
"latest stable" with no pin). `cap.toolchain.archive` adds `HttpArchive`,
an `IToolchainArchive` for an `http(s)://` remote base (curl, binary-safe
stdout capture). `cap.toolchain.provision` adds `provision_latest_stable`
(routes remote/local source, fetches+verifies+parses the signed catalog,
selects latest-stable, installs via the frozen M0 lifecycle).
`cap.cli.toolchain_source`'s `ensure_default_toolchain` orchestrates this
for `cap new`/`init`: idempotent (a configured user default means
"already available" → no provisioning), opt-in via `CAP_TOOLCHAIN_REMOTE`
(silent when no remote and no default — scaffolding behavior is
unchanged), writing the rustup-like user default (`~/.cap/config.toml
[toolchain]`) and recording the project `.cap/config.local.toml`
(cc/cxx/ar). Non-Linux platforms are mechanism + unit-tested; only
Linux/gcc is qualified with a real remote download (no FreeBSD/macOS/
Windows hosts or bundles exist in this environment).

#### Default selection without a pin (amendment 2026-12-10)

`cap.toolchain.store` adds `select_installed_default(store_root, family,
target, ...)`: like `select_installed_toolchain` but matching `(family,
target)` only and picking the highest version (`compare_toolchain_versions`;
numeric segment compare). Same scan (top-level digest directories,
`.staging-*` skipped), same diagnostics (zero matches → `missing_resource`;
several entries sharing the highest version → `invalid_input` ambiguous,
reported before completeness; an incomplete `bin/` → `integrity_failure`).
It backs the unconfigured-project default resolution in
`cap.cli.toolchain_source` (see the cap-cli contract).

### M1 local host probe (`cap.toolchain.host`)
`HostTools` owns absolute executable paths for C compiler, C++ compiler, and archiver. `HostToolchain` owns those tools and their verified common host triple. `probe_host_toolchain(tools, runner)` is pure orchestration over an injected `cap::core::IProcessRunner`: direct argv only, empty environment allowlist, bounded 10-second invocations, no filesystem mutation/network/PATH lookup/install. It queries both GCC drivers with `-dumpmachine`, requiring exactly one newline-terminated line equal to `x86_64-linux-gnu` or `x86_64-pc-linux-gnu` and equal between drivers. It validates tool paths as absolute and NUL-free. The archiver is checked using `--version` (success status and nonempty output); GNU ar wrapper dependencies are outside this probe. Failures return structured diagnostics with tool/operation context. This is host identification only, not cross-compilation, authenticity, SDK resolution, or an action environment contract.

### M1 local system libraries (`cap.toolchain.host`)
`resolve_system_libraries(host, names, runner)` requires the caller's verified supported host and trusted absolute NUL-free C++ driver. It validates all names against ASCII `[A-Za-z0-9_+][A-Za-z0-9_+-]*` before execution. For each name, in order and including duplicates, it queries the driver directly with `-print-file-name=lib<name>.so`; only an exact echoed candidate triggers the corresponding `.a` query. Each invocation has an empty environment and 10-second timeout. Output must be exactly one LF-terminated line containing either the exact candidate or an absolute NUL-free path. Returned path bytes are unchanged and may identify linker scripts. Failure returns a structured diagnostic and no partial result; an empty list launches no process. No PATH discovery, shell, cross-target resolution or file inspection occurs. The injected runner governs concurrency; no global state is used.

## Required contract fields
- Request: typed input identity, configuration, target/host context as applicable, cancellation token, provenance.
- Result: typed value or structured diagnostic with code, location, causal chain, remediation.
- Determinism: stable ordering and canonical encoding for persisted/hashed output.
- Ownership: caller owns request; returned artifacts immutable or move-owned; no dangling filesystem or string views.
- IO: injected adapter for filesystem/process/network; no hidden global mutable state.
- Errors: invalid input, missing resource, unsupported capability, integrity failure, cancellation, transient IO.
- Compatibility: version all serialized protocols and files; migrations require ADR and golden fixtures.

## Module-specific invariant
Immutable installs; no PATH fallback; toolchain host/target identity; licensed SDK handling; atomic extraction.

## Contract tests
Tampered archive, zip-slip, interrupted downloads, unsupported sanitizer/target, offline install, concurrent installs.

## Acceptance
Every public API has documented pre/postconditions, unit and integration tests, benchmark for hot paths and explicit failure behavior before implementation is considered complete.

## Exhaustive planned type inventory
See [API.md](API.md). Every type there requires a public contract and verification before merge.

## v1.4 normative additions
Provide stable compiler/SDK identity for action fingerprints; feature probes are compile-and-run or compile-only as appropriate, not just flag acceptance.

## Cross-compilation support (amendment 2026-12-11)

`cap build --platform` (cap-cli) resolves cross toolchains through two new
`cap.toolchain.host` exports:

- `platform_cross_target(platform)`: name → `CrossPlatformTarget{name,
  triple}` — windows→x86_64-w64-windows-gnu (the mingw-w64/gnu ABI; the
  MSVC ABI needs Microsoft libraries and is not buildable from Linux),
  freebsd→x86_64-unknown-freebsd, macos→x86_64-apple-darwin,
  wasm→wasm32-wasip1; "linux" (the host) and unknown names map to nullopt.
  x86_64 only in v1.
- `probe_cross_toolchain(tools, runner, triple)`: validates the tool paths
  exactly like the host probe, then classifies the C++ driver: a
  `--version` reporting "clang" may be pointed at any triple — the result's
  `inject_target` is the requested triple (cap injects `--target=<triple>`
  into every compile/link action). Any other driver must be a dedicated
  cross toolchain: both `-dumpmachine` outputs must agree and match the
  platform family (windows matches both the "windows" and "mingw"
  spellings; freebsd/apple-darwin/wasm32 likewise) and `inject_target` is
  empty (GCC-family drivers reject the flag). A mismatch is
  unsupported_capability. The archiver must emit a version, as in the host
  probe.

`resolve_system_libraries` accepts the cross triples via `supported_target`
(host triples + the four platform triples + the mingw32/wasi spellings
dedicated drivers report).

`cap.toolchain.capabilities`: `require_build_capabilities(caps, cxx,
needs_scan = true)` — `-fmodules` is always required; the P1689R5
dependency scan is required only when `needs_scan` (builds with `.cppm`
module sources). Module-free builds run on clang-family compilers (which
lack `-fdeps-format`) in no-scan mode (cap-build/cap-cli enforce the rule).
