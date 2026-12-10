# Getting started with CAP

CAP (**C**++ **A**wesome **P**ackager) is a native C/C++ package manager and
build engine. This guide takes you from installing the `cap` command-line
interface to building, testing and installing a project. Every command and
output below was verified against the packaged `cap-cli` binary on
Linux x86-64 (GCC 16, source-built Boost 1.92).

`cap` has **five commands**:

| Command | Purpose |
| --- | --- |
| `cap build` | resolve, fetch, lock and build targets; emit `compile_commands.json` |
| `cap test` | discover, build and run `*_test.cpp` targets |
| `cap install` | build, then publish the binaries to an install root |
| `cap new` | create a new project directory (`cap.toml` + starter sources) |
| `cap init` | scaffold a project into an existing directory |

You need a **C compiler, a C++ compiler and an archiver** on the host; tell CAP
about them once per project via `.cap/config.local.toml` (section 3). Add
**git** and **curl** only when you use Git or registry dependencies. Managed
bundled toolchains are planned (ADR-0028); today the host toolchain is used.

**Compiler requirement:** cap's C++ build pipeline needs a **GCC 16-class**
compiler — `-fmodules` plus P1689R5 dependency scanning (`-fdeps-format`),
verified with GCC 16.2.1. Clang is not a valid project compiler (it does not
know the `-fdeps-*` flags; cap's clang usage is sanitizer jobs only). Distributions
without GCC 16 (Debian 13's default is GCC 14) can install and run cap but
cannot build projects until a managed toolchain provisions the compiler
(ADR-0028); qualification evidence: `RELEASE-EVIDENCE-linux-pm.md` item 18.
cap probes the resolved compiler's capabilities before any build work and
fails early with a structured `unsupported-capability` diagnostic naming
the missing features when they are absent.

## 1. Install the `cap` CLI

Verify the download, then install the format for your distribution. The target
is Linux x86-64 with glibc 2.41 or later (Debian 13 / Fedora 44 class). The
executable is linked against libstdc++/libgcc statically; only `libc`, `libm`
and the dynamic loader are required at run time.

```sh
sha256sum --check --ignore-missing SHA256SUMS   # must report OK for your package
```

| Format | Install |
| --- | --- |
| Debian/Ubuntu (`.deb`) | `sudo apt install ./cap-cli_<VERSION>_amd64.deb` |
| Fedora/RHEL (`.rpm`) | `sudo dnf install ./cap-cli-<VERSION>-1.x86_64.rpm` |
| Any Linux (`.tar.gz`) | `mkdir -p ~/.local && tar -xzf cap-cli-<VERSION>-linux-x86_64.tar.gz -C ~/.local` |

With the tarball, add `~/.local/bin` to your `PATH`. Confirm the install:

```sh
cap build --help
```

## 2. Create a project

A project is a directory with a `cap.toml` manifest and its sources. The
manifest is TOML with `manifest-version = 1`. Scaffold one with
`cap new hello` (binary) or `cap new --library hello`; `cap init` scaffolds
into an existing directory. Library is the default kind. The layout:

```
hello/
├── cap.toml
└── src/
    └── main.cpp
```

`cap.toml`:

```toml
manifest-version = 1

[package]
name = "hello"
version = "0.1.0"
publish = false

[language]
cpp = "c++26"

[[bin]]
name = "hello"
entry = "src/main.cpp"          # the target's main()
sources = ["src/main.cpp"]      # every translation unit in the target
```

`src/main.cpp`:

```cpp
#include <cstdio>
int main() { std::printf("Hello from CAP 1.0.0\n"); return 0; }
```

`sources` may name C++ named-module interfaces (`.cppm`), C sources (`.c`) and
plain sources together; `entry` names the translation unit that owns `main()`.
Paths are project-relative and may contain spaces.

## 3. Build

Point CAP at your toolchain once per project — `.cap/config.local.toml` is
local and git-ignored:

```sh
mkdir -p .cap
cat > .cap/config.local.toml <<'EOF'
[toolchain]
cc  = "/usr/bin/gcc"
cxx = "/usr/bin/g++"
ar  = "/usr/bin/ar"
EOF
```

Then build from anywhere inside the project — CAP discovers `cap.toml` by
walking up from the working directory:

```sh
cap build
```

```
artifact: /path/to/hello/.cap/build/cap-XXXXXX/artifact
compdb:   /path/to/hello/.cap/build/cap-XXXXXX/compile_commands.json
```

- `artifact:` is the built executable — run it directly.
- `compdb:` is the exact `compile_commands.json` for clangd/editor tooling.
- Build state defaults to `.cap/build/`; override with `--build-root PATH`.
- Tool resolution order: explicit `--cc`/`--cxx`/`--ar` flags, else
  `[toolchain]` in `.cap/config.local.toml`, else a clear error. Paths must
  be absolute.
- `--manifest-path` is optional: it accepts the `cap.toml` or the directory
  containing it. Without it, the project is discovered from the working
  directory (walk-up).

A committed `cap-toolchain.toml` can declare the intended toolchain identity
for the whole project (the `rust-toolchain.toml` analogue):

```toml
[toolchain]
family = "gcc"
version = "16.2.1"
target = "x86_64-linux-gnu"
```

CAP validates the pin today; it becomes authoritative when managed
toolchains provision it automatically (ADR-0028, M0).

Selecting targets:

| Flag | Effect |
| --- | --- |
| *(none)* | build the package's standalone/default target |
| `--workspace` | build every member of a workspace |
| `--package NAME` | build one workspace member |
| `--bin NAME` | build one binary target by name |
| `--lib` | build the static-library target |

A library target is declared with `[lib]`:

```toml
[lib]
name = "fixture"
type = "static"
sources = ["src/fixture.cpp"]
```

## 4. Test

Test targets are **discovered by convention** — every `*_test.cpp` file, with
no manifest entry. Platform suffixes are honored: `_linux` and
`_x86_64`/`_amd64` run on this host; `_windows`, `_darwin`, `_arm64` and other
mismatches are skipped. Each test is an ordinary program with a `main()`
(assert-based tests work well); CAP compiles and runs it with the resolved
C++ compiler.

Add `src/hello_test.cpp`:

```cpp
#include <cassert>
#include <cstdio>
int main() {
  assert(2 + 2 == 4);
  std::printf("hello_test: all checks passed\n");
  return 0;
}
```

Run the suite:

```sh
cap test
```

```
PASS hello/hello_test (/path/to/hello/.cap/cap-test/hello-hello_test)
```

- `--cxx` is optional: it resolves from the flag, else `[toolchain] cxx` in
  `.cap/config.local.toml` (section 3); flag paths must be **absolute**.
- The project is discovered from the working directory; `--manifest-path`
  accepts the `cap.toml` or its directory, and works workspace-wide (each
  member's tests are discovered once).
- One `PASS`/`FAIL` line per target; the command **exits 0 only when every
  target passes**, otherwise 1 — convenient for CI.
- Test binaries are built under `.cap/cap-test/`.

## 5. Install your program

`cap install` builds and then publishes the binaries in one step. Flags other
than `--standalone` and `--root` are passed through to the build (so dependency
flags work here too).

```sh
cap install --standalone --root ./install-root
```

```
installed: /path/to/hello/install-root/bin/hello
```

- `--standalone` installs per ADR-0008 (self-contained placement); `--root DIR`
  sets the install prefix, so binaries land in `<root>/bin/<name>`.
- Run the installed program: `./install-root/bin/hello`.

## 6. Workspaces and dependencies

A workspace root lists its members:

```toml
manifest-version = 1

[workspace]
members = ["lib", "app"]
default-members = ["app"]
resolver = "1"
```

A member (`app/cap.toml`) declares its package, targets and dependencies:

```toml
manifest-version = 1

[package]
name = "fixture-app"
version = "0.1.0"

[language]
cpp = "c++26"

[dependencies]
fixture-lib = { path = "../lib" }                                  # local path
gitdep      = { git = "https://example.com/repo.git", rev = "v1.2.0" }  # Git
regdep      = { registry = "example-registry", version = "^1.0.0" }     # registry

[[bin]]
name = "app"
entry = "src/main.cpp"
sources = ["src/main.cpp"]
depends-on = ["fixture-lib"]
```

Dependency sources and the flags they require on `cap build`/`cap install`:

| Source | Manifest | Required flag |
| --- | --- | --- |
| local path | `{ path = "../lib" }` | *(none)* |
| Git | `{ git = "<url or path>", rev = "<ref>" }` | `--git /usr/bin/git` |
| registry | `{ registry = "<name>", version = "<range>" }` | `--registry-index <index>` (and `--curl /usr/bin/curl` for downloads) |

A registry dependency names a `[registries.<name>]` section for its index.
Registry support is client-side for this release (tested against a local
fixture registry); there is no authenticated publishing yet.

`depends-on` orders a binary against a local static library, including
named-module imports across members.

When dependencies are resolved, CAP writes **`cap.lock`** at the workspace
root — a deterministic, sorted record (`lock-version = 1`, one `[[package]]`
row per dependency with `id`, `name`, `version`, `source`, `checksum`). A
second build with the committed lockfile and a warm cache reproduces from the
verified inputs even with the network disabled; a corrupted cache entry fails
with a digest-mismatch diagnostic before any artifact is reported.

## 7. Managed toolchains (optional)

Instead of configuring host compilers, a project can pin a managed
toolchain identity in `cap-toolchain.toml` (committed, like
`rust-toolchain.toml`):

```toml
[toolchain]
family = "gcc"
version = "16.2.0"
target = "x86_64-linux-gnu"
```

With a pin present, `cap build` / `cap test` resolve the toolchain from
cap's verified store (`CAP_TOOLCHAIN_STORE`, else `~/.cap/toolchains`) —
explicit flags still override. Projects **without** a pin fall back to a
user-level default: `~/.cap/config.toml` with the same `[toolchain]`
table (family/version/target). Full precedence: flags → project pin →
user default → `.cap/config.local.toml` → not-configured error. A
default resolves and auto-provisions exactly like a pin. A pinned
toolchain that is not installed is
**auto-provisioned on demand** when `CAP_TOOLCHAIN_ARCHIVE` names an
archive folder (a signed catalog + bundles, e.g. one produced by
`tools/toolchain/build-gcc-bundle.sh`): cap fetches, verifies the ed25519
catalog signature against its embedded anchor, verifies the bundle digest,
and installs atomically into the store — the same lifecycle as the explicit
commands:

```sh
cap toolchain install <archive-dir>   # verify + install every catalog entry
cap toolchain list                    # report installed toolchains
```

There is no silent fallthrough: a pin that cannot be resolved (no archive
source, no matching catalog entry, signature/digest failure) fails the
build with a structured diagnostic. Installation needs roughly 4× the
bundle size of free disk (archive + intermediate tar + extracted tree; a
550 MB bundle peaks at ~4.2 GB).

### `cap new` / `cap init` auto-provision the default toolchain (rustup-like)

When a remote archive is configured, `cap new` and `cap init` ensure the
platform-default toolchain is present — rustup-like ergonomics:

```sh
export CAP_TOOLCHAIN_REMOTE=https://<hosted-archives>/cap-toolchains/
cap new hello   # downloads + installs the default toolchain, records it
                # as the user default, and writes .cap/config.local.toml
```

- **Platform default** (family + target): Linux → `gcc`, FreeBSD/macOS →
  `clang`, Windows → `msvc` (x86_64 / aarch64).
- **Latest stable**: the highest-version catalog entry for the platform
  identity — no version pin required.
- **rustup-like default**: the provisioned toolchain is recorded in
  `~/.cap/config.toml` `[toolchain]`, the user-level default that
  `cap build` / `cap test` resolve (see precedence above).
- **Idempotent**: if a default toolchain is already configured
  (`~/.cap/config.toml`), `cap new` / `init` do nothing for provisioning —
  they only record the project's `.cap/config.local.toml`.
- **Opt-in / silent**: with no `CAP_TOOLCHAIN_REMOTE` and no user default,
  `cap new` / `init` behave exactly as before (no provisioning, no extra
  output), so scaffolding works without a configured remote.

The remote archive is the same signed format as a local archive folder
(`catalog.toml` + `catalog.toml.minisig` + `.tar.zst` bundles), fetched
over `http(s)://` and verified against cap's embedded ed25519 anchor —
the identical lifecycle as `CAP_TOOLCHAIN_ARCHIVE`, just remote. The
downloaded toolchain must support cap's build flags (a GCC 16-class
compiler — see **Compiler requirement** above); otherwise `cap build`
fails early with a structured `unsupported-capability` diagnostic.

## 8. Quick reference

```sh
cap --help                        # every command and its options
cap <command> --help              # per-command help (build, test, install, new, init)

cap build   [--cc CC] [--cxx CXX] [--ar AR] [--manifest-path cap.toml|DIR] \
            [--workspace | --package NAME | --bin NAME | --lib] \
            [--build-root DIR] [--git PATH --curl PATH --registry-index PATH]

cap test    [--cxx /abs/path/to/c++] [--manifest-path cap.toml|DIR]

cap install --standalone --root DIR [build options]

cap new     [--binary | --library] NAME
cap init    [--binary | --library] [DIR]
```

Tools resolve from flags, else `[toolchain]` in `.cap/config.local.toml`;
the project is discovered from the working directory when no manifest path
is given.

## See also

- `docs/SCHEMAS.md` — the full manifest/lockfile schema.
- `docs/ARCHITECTURE.md`, `docs/FEATURE-CATALOG.md` — design and capabilities.
- `docs/ADR/0008-system-linkage-and-standalone-install.md` — install design.
- `README.md` — build-from-source and release-installation overview.