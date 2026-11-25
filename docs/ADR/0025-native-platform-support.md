# ADR-0025 — Native platform support and qualification

Status: proposed architecture and acceptance criteria. This ADR records the
requested platform scope; it does not qualify a platform or freeze a new
module interface before owner review.

## Target matrix

| Native host | Architectures | Commitment |
| --- | --- | --- |
| Linux | amd64 (x86-64), arm64 (AArch64) | Tier one; both required for delivery |
| FreeBSD | amd64 (x86-64), arm64 (AArch64) | Tier one; both required for delivery |
| macOS | arm64 only | Design target; not a delivery gate yet |
| Windows | amd64 (x86-64), arm64 (AArch64) | Design targets; not delivery gates yet |

Native support means building and running CAP on that OS and architecture,
then using CAP to build native C/C++ projects there. A cross-build, a
compatibility-layer binary, or a compiler accepting `-std=c++26` is not proof
of native support. This milestone need not build binaries for one OS or
architecture from another. In the current preview only Linux x86-64 has
been verified.

## Keep platform decisions at their boundaries

- **Host and target identity.** Detect the running OS and architecture in
  `cap-core`; verify compiler identity, target triple, ABI and SDK in
  `cap-toolchain`. Host describes where tools run; target describes the
  outputs. Native builds must validate that the selected target is
  compatible with the running host. Keep the exact tool-reported triple
  alongside normalized identity; normalizing `amd64`/`x86_64` or
  `arm64`/`aarch64` must never imply ABI equivalence. `cap-cli` passes the
  verified target to `cap-manifest` for deterministic source selection; a
  pure selector must not infer target policy from the ambient kernel.
  Preserve the existing suffix grammar and tested aliases. No new manifest,
  lockfile or compdb schema is introduced by this decision.
- **Native execution and filesystem.** Keep process, path/filesystem and
  isolation operations behind `cap-core` contracts, with concrete adapters
  selected at the composition/build boundary. Share POSIX code where the
  behavior matches; prefer platform-specific translation units over
  platform macros in shared policy. Preserve exact logical argv, explicit
  cwd, allowlisted environment, descriptor/handle inheritance rules and
  structured errors, without a shell. On Windows, native path handling and
  command-line encoding belong to the adapter. Validate absolute paths and
  workspace containment using native path and filesystem rules, including
  drive roots and path aliases on Windows. Do not weaken timeout or failure
  behavior when adding an adapter. Unsupported isolation modes must fail as
  specified in [Build Isolation](../BUILD-ISOLATION.md).
- **Compiler behavior.** Keep GNU compiler queries, module scan/mapping
  formats, dependency file parsing, system library lookup, and compiler or
  archiver flags in the verified compiler/toolchain path, not in the generic
  DAG or manifest. Keep native compile, archive and link actions immutable
  after planning. The process runner and `cap-compdb` consume the same
  executable, argv, cwd, source and object identity; never reconstruct flags
  or replace `arguments` with a quoted shell command. Keep compiler-specific
  BMIs and SDK cache entries isolated by toolchain, target and ABI.
- **Bootstrap and distribution.** Keep CAP in C++20 named modules compiled
  in C++26 mode. Verify a pinned compiler and applicable SDK on each host;
  do not assume Apple or Microsoft toolchain support or redistribution
  rights. CAP's native DAG remains the package build engine; GNU Make and
  upstream Boost b2 remain bootstrap-only. Keep executable/loader checks
  and package layouts at the platform distribution boundary: Linux and
  FreeBSD have different ELF ABIs, macOS uses Mach-O, and Windows uses
  PE/COFF. Do not let Linux glibc or packaging tools become core or manifest
  requirements. Implement only adapters needed by a verified port.

## Tier-one qualification and delivery

Each of the four tier-one pairs must pass required native checks on the exact
candidate. These checks are additive; none is allowed to fail or silently
skip. Before publishing a delivery milestone prerelease:

1. Verify the kernel, architecture, ABI, exact compiler and Boost pin.
   Build bootstrap/stage-1 and the development CLI, and compile and run a
   separate C++26 named-module importer. Run core and platform contract
   tests as appropriate for a non-root user, including failure paths.
2. Build and run standalone, multi-binary, static library consumer and
   workspace fixtures. Test OS/architecture source inclusion and exclusion;
   verify exact compile-command capture in each build. Meet the existing
   [quality gates](../QUALITY.md) independently of the platform matrix.
3. Install, run and remove Linux `.deb` and `.rpm` and FreeBSD `.pkg`
   packages on clean matching systems. Run each tarball after relocation
   as an unprivileged user. Check package architecture, executable identity
   and applicable loader/ABI. Do not publish partial sets.
4. After the human milestone merge to `develop`, repeat the required checks
   on the exact merge commit. Publish six Linux assets and four FreeBSD
   assets with consolidated `SHA256SUMS` and `CHANGELOG.md`, as a
   prerelease not marked latest. Stable approval stays separate.

## Implementation order

First qualify the native Linux and FreeBSD build environments. Review
cross-module contracts before porting the remaining native behaviors:
Linux-specific process and tests, POSIX-only path assumptions, ambient
source selection, and GCC-specific planning and library lookup. Then add
matching FreeBSD CI and packaging gates. Design for the macOS and Windows
boundaries now; do not add unused backends, package formats or nonblocking
jobs just to populate the matrix. Qualify those targets separately later.
