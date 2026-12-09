# Getting started with CAP

CAP (**C**++ **A**wesome **P**ackager) is a native C/C++ package manager and
build engine. This guide takes you from installing the `cap` command-line
interface to building, testing and installing a project. Every command and
output below was verified against the packaged `cap-cli` binary on
Linux x86-64 (GCC 16, source-built Boost 1.92).

`cap` has **three commands**:

| Command | Purpose |
| --- | --- |
| `cap build` | resolve, fetch, lock and build targets; emit `compile_commands.json` |
| `cap test` | discover, build and run `*_test.cpp` targets |
| `cap install` | build, then publish the binaries to an install root |

You need a **C compiler, a C++ compiler and an archiver** on the host (the
package does not bundle them). Add **git** and **curl** only when you use Git
or registry dependencies.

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
manifest is TOML with `manifest-version = 1`.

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

```sh
cap build --cc /usr/bin/gcc --cxx /usr/bin/g++ --ar /usr/bin/ar \
  --manifest-path cap.toml
```

```
artifact: /path/to/hello/.cap/build/cap-XXXXXX/artifact
compdb:   /path/to/hello/.cap/build/cap-XXXXXX/compile_commands.json
```

- `artifact:` is the built executable — run it directly.
- `compdb:` is the exact `compile_commands.json` for clangd/editor tooling.
- Build state defaults to `.cap/build/`; override with `--build-root PATH`.
- `--cc`, `--cxx`, `--ar` must be tool paths; `--manifest-path` may be the
  `cap.toml` or the directory containing it.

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
(assert-based tests work well); CAP compiles and runs it with `--cxx`.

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
cap test --cxx /usr/bin/g++ --manifest-path cap.toml
```

```
PASS hello/hello_test (/path/to/hello/.cap/cap-test/hello-hello_test)
```

- `--cxx` must be an **absolute** compiler path.
- `--manifest-path` accepts the `cap.toml` or its directory, and works
  workspace-wide (each member's tests are discovered once).
- One `PASS`/`FAIL` line per target; the command **exits 0 only when every
  target passes**, otherwise 1 — convenient for CI.
- Test binaries are built under `.cap/cap-test/`.

## 5. Install your program

`cap install` builds and then publishes the binaries in one step. Flags other
than `--standalone` and `--root` are passed through to the build (so dependency
flags work here too).

```sh
cap install --standalone --root ./install-root \
  --cc /usr/bin/gcc --cxx /usr/bin/g++ --ar /usr/bin/ar \
  --manifest-path cap.toml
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

## 7. Quick reference

```sh
cap build --help                 # the only command with a --help

cap build   --cc CC --cxx CXX --ar AR --manifest-path cap.toml \
            [--workspace | --package NAME | --bin NAME | --lib] \
            [--build-root DIR] [--git PATH --curl PATH --registry-index PATH]

cap test    --cxx /abs/path/to/c++ [--manifest-path cap.toml|DIR]

cap install --standalone --root DIR \
            --cc CC --cxx CXX --ar AR --manifest-path cap.toml
```

## See also

- `docs/SCHEMAS.md` — the full manifest/lockfile schema.
- `docs/ARCHITECTURE.md`, `docs/FEATURE-CATALOG.md` — design and capabilities.
- `docs/ADR/0008-system-linkage-and-standalone-install.md` — install design.
- `README.md` — build-from-source and release-installation overview.