# TOML schema contracts (proposed v1)

## Manifest
`manifest-version = 1`; `[package] name, version, license, publish`; `[language] c, cpp`; `[workspace] members, exclude, default-members, resolver`; `[workspace.dependencies]`; `[workspace.toolchain]`; `[lib] name,type,sources,headers,public-include-dirs`; repeated `[[bin]] name,entry,sources,exclude,include-dirs,depends-on`; `[dependencies]`, `[dev-dependencies]`, `[features]`, `[options]`, `[profile.NAME]`, `[toolchain]`, `[target.TRIPLE]`, `[test]`, `[registries.NAME]`, `[workspace.plugins]`.

`[lib]` and `[[bin]]` may declare ordered `system-libraries` (bare linker names). `[[bin]]` may also declare `runtime-libraries` (exact shared-library filenames for dependencies absent from loader metadata). Neither field accepts paths or flags. See [ADR-0008](ADR/0008-system-linkage-and-standalone-install.md).

Optional `[build-script] path, inputs, outputs` declares a host-run Lua generator. Inputs are package-relative and outputs are relative to the configuration's build output directory. See [ADR-0009](ADR/0009-lua-build-scripts.md).

Planned: an imported library dependency uses an `import` source with `plugin`, `path` and `target` under `[dependencies]`. The plugin is an installed, approved ID, and the source path is package-relative. Import preparation and locked artifact consumption are separate operations. See [ADR-0010](ADR/0010-manifest-library-import-plugins.md); the current parser does not accept this source kind.

## Source-selection grammar
Parse extension first (.c,.cc,.cpp,.cxx,.m,.mm and recognized module extensions); remove `_test` if terminal before extension; then optional `_ARCH` and `_OS` from known tables. Canonical `<stem>[_<os>][_<arch>][_test].<ext>`. Unknown suffixes are normal stem text. Legacy `stem_linux_test.cpp` works. `stem_test_linux.cpp` is not canonical and requires explicit manifest inclusion unless alias compatibility enabled. Platform-specific headers are not automatically compiled. Explicit `sources` still undergo suffix selection unless `platform-filter=false` is explicitly set. Generated sources must be declared.

## Local overrides
Ignored `.cap/config.local.toml` at workspace root, `[overrides]` entries keyed by canonical package selector; `{path=...}` or `{git=...,rev=...}` or `{version=...,registry=...}`. CLI > local > committed `[patch]` > dependency resolution. Local override affects effective local resolution and cache fingerprint, never committed `cap.lock` silently. `cap publish` refuses unresolved local overrides. Local Git branches resolve to commit hashes for each build. The same file MAY carry a `[toolchain]` table (`cc`, `cxx`, `ar`: absolute tool paths) consulted when the corresponding flags are absent; a committed `cap-toolchain.toml` (`[toolchain]` with required `family`, `version`, `target`) declares the project toolchain identity and is validated by the CLI, becoming authoritative when managed toolchains provision it (ADR-0028, M0).

## Lockfiles
`cap.lock`: `lock-version`, canonical `[[package]] id,name,version,source,checksum,dependencies`, optional features; sorted deterministic encoding. `cap-toolchain.lock`: host, target, component version, bundle digest, catalog trust identity. `cap-plugins.lock`: command, version, platform artifact digest, source. `--locked` no changes; `--frozen` no network and no lock changes.

The workspace-local `cap.lock` v1 subset requires top-level `workspace-manifest-checksum`, the lowercase hexadecimal SHA-256 of the exact workspace-root manifest bytes (including a virtual root). `checksum` MUST be the 64-character lowercase hexadecimal SHA-256 of the exact member manifest bytes. A member's `name` is its own `[package].name`; `id` is `workspace:` followed by that same name. `source` is `path:` followed by its canonical workspace-relative directory. The future reader checks the suffix against ADR-0020's [source path suffix grammar](ADR/0020-workspace-lock-v1.md#source-path-suffix-grammar) and requires exact byte equality with the relative path of the independently discovered, contained member. A mixed root row uses the root manifest's `[package].name` and `source = "path:."`. The root package and workspace declarations are in the same root `cap.toml`, so their digest is of the same exact byte buffer. The mixed row's `checksum` MUST equal `workspace-manifest-checksum`. A virtual root has no package row. Rows sort by unsigned bytewise lexicographic order of ID; direct dependency IDs within each row retain declaration order. This subset does not write external sources, local overrides or separate toolchain/plugin locks. [ADR-0020](ADR/0020-workspace-lock-v1.md) normatively specifies the canonical identity spelling, bytes and validation limits.

## Typed options
`[options]` bool/enum/int/string with default and validation. Options distinct from additive features. Option-to-definition or generated-header mapping explicit; no arbitrary TOML scripting. Platform manifest conditions use target-qualified tables with precise precedence and conflict validation.

## Plugin manifest
`plugin-version=1`, `[plugin] name,version,description`, `[command] name,entry`, `[compatibility] api`, `[distribution] targets,digests`. Native plugins are trusted code; permissions are informational until enforced sandbox exists. PATH discovery off by default.

## Schema governance
Unknown fields errors; versioned migrations; no breaking schema change without ADR and fixture; deterministic TOML serialization; clear diagnostics with span/field/path and suggested fix.
