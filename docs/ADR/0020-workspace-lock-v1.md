# ADR-0020 — Canonical workspace dependency lock v1

Status: ported and re-frozen 2026-12-08 on `milestone/linux-pm` for
goal G2 (docs/GOAL-linux-pm-release.md); pure writer only. Original:
proposed M3-E01 contract R12 on the private lineage (`work/m3-local-lock`);
the agent-lane sign-off references below are private-lineage process
history — on this lineage, re-freezing and review follow `docs/QUALITY.md`
and `CONTRIBUTING.md`. This text is the companion ADR for the exact
submitted schema wording. The producer and consumer requirements below are
decisions, not implemented features.

Base: promoted M1 `3e12054bdb36506c1f097bba9de7f3d8642376a1`.
Lane E owns the lock format. Obtain E design, B manifest, C workspace,
and G future CLI consumer sign-off before implementing. This slice
depends on the already promoted M1 graph, not incomplete M2 runtime
cache/trace work. Do not move M3 or milestone refs.

## Proposed scope and API

Use the proposed `cap.lock` v1 envelope in `docs/SCHEMAS.md`, with one
required top-level `workspace-manifest-checksum` extension. Limit this
first slice to a pure named module `cap.lock.local`, using C++20 modules
compiled in C++26 mode. Its exported surface is in `cap::lock`.
It consumes workspace graph data; no filesystem/process/network, actual
lockfile reader, package resolution, CLI, install, toolchain lock, plugin
lock, IO authority, or bootstrap source selection in this slice. Runtime
must not treat a supplied digest as proof of where bytes came from.
Update `projects/cap-lock/API.md`, `projects/cap-lock/CONTRACTS.md` and a
new ADR for the contract before implementation. Any schema edit needs
cross-owner consent; production paths for the writer and its test stay
in `projects/cap-lock`.

### Exact schema addition submitted for cross-owner consent

Add to the lockfiles section of `docs/SCHEMAS.md`, leaving the other
planned formats intact:

> The workspace-local `cap.lock` v1 subset requires top-level
> `workspace-manifest-checksum`, the lowercase hexadecimal SHA-256 of
> the exact workspace-root manifest bytes (including a virtual root).
> `checksum` MUST be the 64-character lowercase hexadecimal SHA-256
> of the exact member manifest bytes. A member's `name` is its own
> `[package].name`; `id` is `workspace:` followed by that same name.
> `source` is `path:` followed by its canonical workspace-relative
> directory. The future reader checks the suffix against ADR-0020's
> [source path suffix grammar](ADR/0020-workspace-lock-v1.md#source-path-suffix-grammar)
> and requires exact byte equality with the
> relative path of the independently discovered, contained member.
> A mixed root row uses the root manifest's `[package].name`
> and `source = "path:."`. The root package and workspace declarations
> are in the same root `cap.toml`, so their digest is of the same exact
> byte buffer. The mixed row's `checksum` MUST equal
> `workspace-manifest-checksum`. A virtual root has no package row.
> Rows sort by unsigned bytewise lexicographic order of ID; direct dependency IDs
> within each row retain declaration order. This subset does not write
> external sources, local overrides or separate toolchain/plugin locks.
> [ADR-0020](ADR/0020-workspace-lock-v1.md) normatively specifies the
> canonical identity spelling, bytes and validation limits.

`ready:true` from each owner consents to that exact wording for the
pure local subset, not to further compatibility or CLI changes.

`LocalLockPackage`: `std::string name`, `std::string version`,
`std::string workspace_relative_path`, `cap::core::Digest manifest_digest`,
`std::vector<std::string> dependencies` (direct dependency names in
declaration order). Supply one row for each member in the whole validated
workspace, not a selected target closure.
`render_local_lock(const cap::core::Digest &workspace_manifest_digest,
std::optional<std::string_view> mixed_root_name,
std::span<const LocalLockPackage> packages) ->
cap::core::Result<std::string>` borrows its inputs synchronously,
requires them to remain unchanged until return, and returns owned
canonical TOML or `invalid_input`. Nothing escapes by reference, and
independent calls may run concurrently with no shared state.
Allocations may throw `std::bad_alloc` or `std::length_error`; no other
deliberate exception API.

`mixed_root_name` is an optional borrow of the root manifest's
`[package].name`; an absent value represents a virtual root. If absent,
reject any `.` row. If present, require exactly one `.` row whose name
equals this valid package name and whose digest equals the root digest;
reject a missing row, bad root name, wrong row name or unequal digest.
The writer validates this argument/row consistency, not the truthful
provenance of the supplied workspace kind or name. The optional name,
when present, is borrowed unchanged for the call.

- Names use the M1 package grammar: first ASCII letter/digit, remaining
  ASCII letters/digits, `_` or `-`; 1–255 bytes. IDs and dependency IDs
  are exactly the 10-byte `workspace:` prefix
  plus that validated name, at most 265 unquoted or 267 quoted bytes.
  Compose both pieces directly and include prefix, name, and quotes in
  checked encoded-size accounting; do not create large intermediate IDs.
  Names and relative directories must be unique. The mixed root package
  alone may use `.`. Other
  directories use relative `/` separators; 1–4,095 bytes; each component
  1–255 printable ASCII bytes, excluding `\` and `:`; no empty or dot
  components, `..`, root/absolute prefix, or trailing separator. This
  narrow portable subset includes spaces; sources outside it fail clearly.
  The supplied spelling must already be canonical; the writer never
  normalizes, case-folds, trims or rewrites separators. Canonical identity
  is the exact accepted sequence of bytes. The later projector must
  prove containment and reject aliases in the verified namespace.
  It supports only byte-sensitive, non-casefolding, non-normalizing
  input filesystems and a byte-sensitive sealed Linux view. Unproved
  lookup semantics fail closed. Resolve from the pinned workspace root
  by exact directory entry bytes without following symlinks or crossing
  into an unrelated mount. Reject aliases where two distinct identity
  paths reach the same directory or manifest backing identity (capture
  device and inode), including hard links. Never normalize different
  spellings into one row. These filesystem restrictions apply to the
  future projector, not to the pure writer or ordinary M1 builds.
- Versions are nonempty printable ASCII, up to 255 bytes; no SemVer
  interpretation here. Double-quote all strings and escape only `"` and
  `\` when present. No platform paths, CRLF, raw control bytes, or
  unchecked locale-dependent character classification.
  All caps and ASCII rules are writer constraints on byte lengths,
  not manifest parser changes. A currently valid manifest can be
  unrepresentable by this local lock subset. Return the named
  field's `invalid_input`; do not truncate, coerce or say that the
  manifest itself was invalid.
- Validate all direct dependency names; reject unknown/self/duplicate
  edges and cycles even in an unselected package. Keep dependency
  occurrence order exactly as supplied, never change native link order.
  A mixed root row is a regular graph vertex: it can depend on other
  rows and they can reference it. All such edges participate in cycle,
  duplicate and count validation. Later workspace projection may only
  emit edges accepted by the existing resolver, including its
  requirement that an edge target provide a static library.
  Limit to 4,096 packages, 65,536 edges total and 8 MiB of encoded TOML
  in total. Count prefix, fields, quotes, escapes, separators and newlines
  before allocating the output string; for any running total, verify each
  increment fits the remaining allowed capacity before adding it.
  Do not build oversized temporary quoted strings.
- `manifest_digest` is the SHA-256 of exact verified `cap.toml` bytes of
  the member (not its editable source tree). The separate
  `workspace_manifest_digest` hashes the exact workspace-root `cap.toml`,
  including for a virtual root, which contributes no package row. For
  a mixed root, the `.` row uses the root manifest's `[package].name`
  (not a workspace directory or label), `id = workspace:<package-name>`,
  and its `manifest_digest` must equal the root digest. Root member and
  workspace are parsed from the same root `cap.toml` byte buffer; hash
  it once and supply that digest in both places. The writer accepts
  typed digests of any value and asserts no byte provenance, source-tree
  identity, member discovery or graph-to-files binding. The effective
  override graph and its provenance remain separate per ADR-0002;
  only base workspace-relative identities may feed this writer.
- Return `core::Diagnostic` with `invalid_input` and `severity=error`,
  a stable reason, the offending field and package or edge index
  when applicable, and a one-line remedy. Identify a cycle by a member
  that remains blocked after deterministic cycle checking; do not say it
  is necessarily on the cycle. Distinguish malformed name/version/path,
  duplicate identity, inconsistent root identity or digest, bad reference, cycle,
  and count/byte-limit errors. No raw user strings or paths in errors.
  For multiple bad inputs, behavior and diagnostics are repeatable for
  the same input order; no cross-permutation error-precedence requirement.

## Proposed exact output

### Source path suffix grammar

The unescaped text after the exact `path:` prefix is either `.` for the
mixed-root row, or `component ( "/" component )*`, 1–4,095 bytes
total. A component is 1–255 bytes in the ASCII range 0x20–0x7e,
excluding `/`, `\` and `:`. Components equal to `.` or `..` are
invalid. No leading, trailing, or repeated `/`; no absolute paths;
no case-folding, trims, aliases or slash conversion. Compare reader
and writer syntax on the decoded (unescaped) suffix. Malformed is
`invalid_input`; a valid yet different independently discovered member
path is stale (`integrity_failure`). The syntax accepts spaces and
double quotes; such quotes are escaped in TOML, not normalized.

`lock-version = 1` plus LF, then `workspace-manifest-checksum = `
and the quoted 64 lowercase hex digits of the root digest, plus LF.
Empty graph has only those two lines. Append one
`\n[[package]]\n` section per row ordered by unsigned byte order of `id`.
Field order is `id`, `name`, `version`, `source`, `checksum`,
`dependencies`, one line each with ` = `, arrays with `, ` separators
and no interior padding. Each field line ends in LF. `id` is
`workspace:<name>`, `source` is `path:<workspace-relative-path>`,
`checksum` is 64 lowercase hex digits. `dependencies` contains quoted
IDs in direct edge order. Omit unsupported keys/features entirely.

Example for a single package with a typed zero digest (wire example only;
it is not evidence of a real manifest hash):

```toml
lock-version = 1
workspace-manifest-checksum = "0000000000000000000000000000000000000000000000000000000000000000"

[[package]]
id = "workspace:app"
name = "app"
version = "0.1.0"
source = "path:apps/demo app"
checksum = "0000000000000000000000000000000000000000000000000000000000000000"
dependencies = []
```

Lexically sorted package rows are serialization order, not build order.
Future consumers derive dependency-first traversal from the independently
validated graph in workspace context, preserving the declared order of
each member's direct edges. Neither stage is allowed to sort direct edges
or substitute serialized row order for a native link plan.

Keep the existing M1 traversal exactly: visit selected roots in the
selection's member order, descend in the applicable direct-edge order,
and append a member only after its prerequisites and only once. Call
the existing resolver with its existing per-binary selection rules.
Thus for a selected `app` with direct edges `right, left`, both
depending on `core`, the traversal is `core, right, left, app`,
whereas serialized rows are `app, core, left, right`. Do not use a
second scheduler or an independently tie-broken ordering.

## Deferred locked/frozen consumer requirements

Before invoking a compiler, find the owning workspace independently, read
and parse the root and every declared member, and hash the same bytes that
were parsed (not a later re-read). Resolve the whole committed/base graph
including unselected members, and compare its re-encoded canonical lock
to the supplied lock without performing any rewrite. Verification must
pin or revalidate that input view through use; an atomic output rename
cannot make two different reads one snapshot.

The future projector consumes independently validated M1 discovery and
dependency values. Apply their canonical containment, glob, exclusion
and mixed-root rules. Project the root checksum and exact set of
included member name/version/canonical relative path/manifest digest
values and all declared direct edges, ordered as declared. Excluded
directories are not rows; unselected included members are. Bind each
digest to the very byte read that produced the parsed values. Never
project the effective override graph.

The exact inputs are M1-C02 and M1-C03 in
[cap-workspace/CONTRACTS.md](../../projects/cap-workspace/CONTRACTS.md).
In the pinned view call `cap::workspace::load_workspace(start, fs)`.
Use its returned `Workspace.root`, root `Workspace.manifest`, and
full `Workspace.members`, not `select_packages` or the build order.
`load_workspace` validates the owning root, expands declared member
globs, applies exclusions, rejects ambiguous ownership/nonmembers and
escapes, and supplies the mixed root member if the root has `[package]`.
The pinned filesystem adapter must additionally reject the alias cases
above. The existing M1 seam is `core::IFileSystem::read`, not a
`read_text` operation. An operation-local read adapter captures the
returned byte vector and its digest under the canonical manifest path
and returns those same bytes to `load_workspace`. Its `read_manifest`
copies the bytes one for one into the input of `parse_manifest`, tagging
it with that canonical path. For a repeated read, serve the same
immutable captured bytes; do not re-open the manifest. Associate
returned root/member manifests with the recorded canonical
`<owning directory>/cap.toml` read; an absent record or mismatched
path/identity is a failure. There is no M1 parser API change, rewrite,
or provenance inferred from the hash alone.
Use `Workspace.manifest.package` to distinguish mixed from virtual.
For each `PackageMember.root`, require exact component containment
under `Workspace.root`, reject duplicate backing identities, and strip
the root component prefix (use `.` only for equality). Pair that
relative directory with the `PackageMember.manifest.package` name and
version and the digest of the exact pinned `cap.toml` parse read.
Call `cap::workspace::resolve_dependencies(workspace, workspace.members,
fs)` for validation; take each `DependencyPlan.edges[i]` as ordered
member indices into that same workspace. Compare exactly that complete
row and edge set to the canonical lock, including unselected members
and excluding declarations removed by workspace exclusions. No full
filesystem or graph provenance is inferred from the pure writer.

M1-C03 validates all declared package edges before selected-root
traversal. In that pass it rejects a dependency target with no static
library, even if the declaring or target member is unselected. Require
this exact existing validation and add a future negative for an
unselected member whose declared dependency has no static library.
Do not implement a second traversal, change resolver behavior, or
accept missing libraries on the basis of lock row order.

Explicit locked/frozen builds require a runner-owned immutable workspace
input view. Do not offer a check-then-reread path. The future projector
works entirely in that pinned view: discover and validate the owning
root, traverse declared workspace membership, read the lock and bytes
of every applicable `cap.toml`, then hash and parse the same read buffers.
Validate containment, reject any input alias used as a member or
manifest identity, and compare the validated base graph with the lock
before any tool is started. Hold the verified view from verification
through planning and tool use. If the view cannot be established or
kept, return a capability/integrity failure and do not open mutable
live paths as fallback. A post-capture host replacement cannot change
which bytes a verified build uses. The view contract has no production
adapter yet and is not a pure writer responsibility.

For the first supported Linux x86-64 consumer, the concrete capability
is an operation-owned lease over a private mount namespace whose input
tree is copied from captured sealed descriptors and then mounted
read-only. An ordinary read-only bind of mutable host files is not
this capability. The runner holds a root directory descriptor and
namespace handle to that single instance; the lease identifies the
instance, stays inside the runner, and cannot authorize another
build. Discover workspace and lock via that root, without symlink
traversal for identity paths, and launch descendants in the same
namespace. These are adapter acceptance requirements, not a claim
that the current evidence-only fixture is a qualified adapter.

The lease begins before the first manifest/lock read and stays live
through planning and until owned tool descendants finish. Implicit
release of backing state before then is forbidden. Loss or revocation
before launch blocks it; after launch, stop/join owned descendants and
discard private outputs. The runner orders revocation against launch
and final publication; an accepted revocation before publication
prevents install. Dead, substituted or unsupported capabilities must
never fall back to reopening workspace paths on the host. Do not
claim toolchain closure or local hit authority from this view contract.

Use a single `core::IFileSystem` instance backed only by this lease.
Its `canonicalize` and `enumerate` operate on the verified namespace
root (including ancestor queries inside that namespace) rather than
the host; `read` returns exact captured regular-file bytes from the
same namespace. All three operations use the same capability and no
operation may silently use a default `LocalFileSystem`. `read` supplies
both manifests and `cap.lock`; `write_atomic` is denied for this input
view. Any failure to resolve or read through that capability cannot
be retried against the host. The M1 interfaces permit these injected
operations without changes to parser or graph behavior, demonstrated
by a closed byte-map fixture; the fixture does not qualify a production
namespace, alias backend, lock reader or tool handoff.

The future reader first classifies unreadable/absent inputs, malformed
schema, and well-formed unsupported versions or source kinds. For a
supported lock, parse to typed model, check all fields (including the
literal ID/name/source relationship) and render that model back to its
canonical bytes. Infer the parsed model's optional mixed root from
its sole `path:.` row or absence thereof. Require equality of the
whole re-rendered byte string with the supplied lock bytes, including
field order, escaping, LF and final newline. A parseable lock with
extra whitespace, alternate escaped spelling, reordered rows or
missing LF is noncanonical, not merely stale. Do not change the
lockfile. Compare valid canonical bytes to the independently rendered
pinned workspace model in a second equality check.
For `source`, require the exact `path:` prefix and parse the suffix
with the writer's canonical spelling rules before the first equality
check. The second check verifies its byte-exact binding to the reviewed
root-relative path for the same `[package].name`. A malformed suffix is
`invalid_input`; a valid but differently identified member is stale
(`integrity_failure`).

Absent lock: `missing_resource`; malformed or noncanonical bytes:
`invalid_input`; well-formed but unsupported lock version/source kind:
`unsupported_capability`; valid canonical lock differing from the
workspace: `integrity_failure`. Preserve transient I/O diagnostics.
`--locked` and `--frozen` never rewrite the lock; frozen validation and
build must never start dependency downloads or other network I/O.
Do not silently apply overrides or import unverified data in frozen mode;
freeze any future override-specific semantics as separate local state.
Default `cap build` is unchanged. In the first future consumer slice,
only explicit locked/frozen requests consult the lock; default builds
neither inspect nor refresh a missing or stale lock. Every explicit
validation failure precedes tool lookup/probing, process launch and
network action. Frozen execution also performs no network I/O.
Local source edits may be built normally; this is a dependency lock,
not a source snapshot or a hermeticity promise.

Deferred projector and consumer tests (not run for the pure writer):

- Require evidence that canonicalization, enumeration, every root and
  member manifest read, and the lock read use the same pinned input
  view. Match the bytes passed to the parser and hashed in the
  projector. Deliberately substitute a different capability during
  discovery or lock read; validation must fail, not fall back. These
  are blocking **future consumer** acceptance tests, not declarations
  of implementation or additional pure-writer runtime tests.
- Before any consumer implementation is accepted, synchronize a
  same-user host writer at verification, planning and tool-use
  boundaries. Change the live manifest, membership, lock and tool
  inputs; reads and descendants in the verified view must still see
  the pinned bytes, and writes into that view must fail. Record the
  same lease/namespace identity at every boundary. With a wrong,
  expired or revoked lease, or an unsupported adapter, assert no
  fallback host read, no launch when revoked before launch, and no
  publication when revoked before publish. Require owned child cleanup
  after in-flight revocation and no partial output. Use deterministic
  gates, not sleeps, to prove order.
- Load two differently rooted copies of a workspace with globs,
  exclusions, a mixed root and unselected members. Verify equivalent
  relative IDs/digests and all declared included rows, no excluded or
  override identities, and rejection of escape, symlink and hard-link
  aliases and unsupported casefolding/normalizing filesystems.
  During replacement between parse and use, prove unchanged pinned
  bytes are used; an unavailable or invalidated view must fail closed
  without starting a tool. On a workspace-derived diamond,
  verify dependency-first traversal and original direct-edge order,
  regardless of sorted lock rows. Preserve exact native commands.
- A changed unselected member, edge, or root manifest makes explicit
  validation fail; the ordinary build does not consult or update the
  lock. Exercise all absent/malformed/noncanonical/unsupported/stale
  and transient I/O diagnostics before any tool probe or network.
  Preserve lock bytes and metadata on success and failure in both
  modes and prove frozen success is offline.

## Acceptance to freeze after owner review

- Scope checks forbid changes to the M1 manifest parser, resolver,
  source/target selection, workspace discovery or dependency ordering,
  CLI, compdb, or bootstrap. Only typed base graph values are projected
  into fixture inputs; do not pass overrides or effective-resolution
  values to the writer.
- Independent golden bytes for empty, mixed root, and unordered diamond
  packages; verify row permutation is invariant and row order differs
  from dependency traversal order on a diamond. Reordered direct edges
  change bytes, and different package version, relative path, member
  digest or root digest change bytes; include a virtual root with an
  illegal `.` row, mixed root missing its row or carrying the wrong
  name or digest, quotes/backslashes in versions,
  supported spaces in paths, duplicate/dangling/self/cycle and path/byte
  negatives, and inclusive plus over-limit row, edge, and byte
  sizes, including an exact-fit and +1 encoded-size case where framing
  and escapes count. Exercise a 255-byte package name as both a row ID
  and an edge ID (plus 256-byte negative). Check every field/type/function with compile-time
  assertions. No code consumes malformed input or silently drops a row.
- Exact pinned GCC16 and Clang C++26 named module; tests isolated from
  the CLI; pinned formatter, Clice lint and completed diagnostics
  using actual commands, imported hover, a private generated-reference
  sample and C++ Core Guidelines inspection. ASan/UBSan/LSan and TSan
  where supported, >=95% line / >=75% branch coverage for the writer.
  The writer is critical lock canonicalization; these are the sole
  binding M3-E01 coverage thresholds.
  Document unsupported sanitizer configurations rather than recording a
  pass. Verify separation of pure writer, filesystem projector, and
  future validation/publication; none should impersonate another API.
- Fixed 1,000-package deterministic workspace-like input, warmup and
  11 runs, unprofiled elapsed and peak RSS plus separate `perf`; first
  baseline, no predecessor. Verify independent expected bytes/hash on
  every run. No tracked worktree, staging or protected ref changes as
  part of the owner review.

Required **future consumer acceptance** (not executed for this pure
writer): demonstrate locked and frozen validation never rewrites the
lock, preserving the same lock bytes and metadata on both success and
failure. Demonstrate same pinned view and ordered revocation from the
deferred fixtures above; these tests block future consumer acceptance,
not this writer's independent approval.

Concrete fixtures pinned to the promoted M1
`projects/cap-compdb/fixtures/workspace` manifest bytes and independently
hand-laid expected TOML (the packet includes exact bytes):

| Fixture | SHA-256 |
| --- | --- |
| Workspace `cap.toml` | `bc17256cc81ffc27ec46ce2de9c9b3da5cb1725c330d25bf6345167f405b18db` |
| `app/cap.toml` | `4ca11cc99c413996bc7bc882829ae7b87bf7ee8f837da598e5266208a29b1e3b` |
| `lib/cap.toml` | `f7702b812a34f8a5d2376e3dc6037b891d6dfe7261680050a04521f27aa15019` |
| `empty-typed.toml` | `2485121969ed8c86f358ddb9914e73cdf6fb5fd52d9a473433b14c2b51af8ece` |
| `mixed-typed-escape.toml` | `bbd657991fb3d20f154e2d5942e9ff3e273868421f843aef45aecc2c3b913bb4` |
| `two-member.toml` | `8abfbf3669d887a1647b75060102d2989e171da3ee534f7d666e75f43dc492b2` |
| Mixed-root `cap.toml` | `e951a546eabc46d551fa808dec311f33549ff36d2c31e15763aca05a6d6a36e9` |
| `mixed-root.toml` | `2ea89822cfd760e6ee9ee3f4f59830aaeb9443e72835479fd9f65045b5c980d5` |

The empty and mixed vectors test typed arguments to the writer, not
membership or provenance of the real virtual workspace.
The separate `mixed-root.toml` fixture uses `name = "demo"` from the
mixed root manifest's `[package]`, `id = "workspace:demo"`, `source =
"path:."`, and the root manifest's exact hash in both checksum fields.
Pass `mixed_root_name = "demo"` to that vector and the mixed typed
escape vector, and `std::nullopt` to the virtual-root and empty vectors.

The independent diamond and size-boundary vectors supplement this
contract, not its implementation. The diamond rows are passed in
reverse lexical order; all digests are zero typed fixtures, version
`1`, paths `m/<name>`, and `app` depends on `right` before `left`,
each of which depends on `core`. The 8 MiB exact/+1 vectors use 256
240-byte leaf names and 256 parent rows, 32,174 unique direct edges,
and first leaf version `v` followed by 42 backslashes. Appending one
ASCII `a` to that version is the only over-limit difference.

The owner review must approve the v1 source and checksums, any necessary
schema edit, and separation of traversal, workspace verification and
non-rewriting consumption before freezing; do not start implementation
on a partial owner sign-off.
