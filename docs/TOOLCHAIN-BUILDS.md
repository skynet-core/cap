# Building cap toolchains (human guide)

How to build, bundle, sign and publish the managed toolchains cap provisions
on demand. First-class platforms: **Linux GCC** and **Linux LLVM/Clang**
(both built the same reproducible way). Planned later: **FreeBSD**, **macOS**,
**MinGW** (see the end).

Everything below is driven from the repo root. Prerequisites on the build
host: `podman` (or docker), `curl`, `openssl`, `tar`, `zstd`, `python3`,
`nproc`-class multicore for the source builds.

## What a toolchain bundle is

A bundle is a frozen-layout directory packed into one
`<family>-<version>-<target>.tar.zst`:

```
bin/cc  bin/cxx  bin/ar      # the three tools cap drives (wrappers, no symlinks)
manifest.toml                # identity + upstream provenance + component digests
lib/  include/               # the full install tree (drivers, headers, runtimes)
```

The archive directory a consumer sees holds three files:

```
catalog.toml          # id/family/version/target/sha256/size/path per bundle
catalog.toml.minisig  # detached ed25519 signature over catalog.toml
<id>.tar.zst          # the bundle itself
```

cap verifies **both** layers on download: the catalog signature against the
ed25519 anchors embedded in the cap binary (a LIST — see
`CAP_TOOLCHAIN_ANCHORS_HEX`), then the bundle's sha256 against the catalog.
Nothing unverified ever reaches the store.

The bundle pipeline is three scripts in `tools/toolchain/`:

1. `build-<family>-bundle.sh` — fetch the pinned upstream tarball (sha256
   verified), build it from source inside a `debian:13-slim` container
   (glibc 2.41 target, so the result runs on the build host **and** the
   qualified VMs), assemble the frozen tree (bin wrappers exec the real
   tools with correct argv[0]).
2. `make-m0-bundle.sh` — deterministic pack (sorted, fixed mtime/owner,
   zstd -19), catalog generation, ed25519 signing (openssl raw), `PROVENANCE`.
3. The signing keypair lives in `--keys DIR` (dev default:
   `.bootstrap/toolchain-keys/`, generated on first use). **Dev-only**: per
   ADR-0028 production keys move to CI secrets before the first public
   release.

## Quick start: prove the pipeline (seconds)

```sh
make toolchain-m0-bundle
# -> .bootstrap/toolchain-archive-m0/{catalog.toml,catalog.toml.minisig,*.tar.zst}
```

This builds a synthetic stub bundle through the *real* pack+sign pipeline —
useful to check keys, openssl and the scripts without a source build. Never
publish a synthetic bundle (its provenance commit is all zeros by design).

## Linux GCC (first-class, qualified)

```sh
make toolchain-gcc-bundle          # HOURS (≈1–2 h on a 16+ core host)
# -> .bootstrap/toolchain-archive-gcc/
```

What it builds (pins in `tools/toolchain/build-gcc-bundle.sh`):

| component | version | provenance |
|---|---|---|
| gcc | 16.2.0 | `ftp.gnu.org/gnu/gcc/gcc-16.2.0` tarball, tag `releases/gcc-16.2.0` commit `78d4ac73…` |
| binutils | 2.47 | `ftp.gnu.org/gnu/binutils/binutils-2.47` tarball (provides `ar`) |

`bin/cc`→gcc, `bin/cxx`→g++, `bin/ar`→ar; single-stage build (the
container's system compiler is the bootstrap — the only place a system
toolchain is used, ADR-0028 §6). The build is resumable: already-installed
components are skipped, so a failed run can simply be re-run.

The current bundle in `.bootstrap/toolchain-archive-gcc/` **was** produced
by this script (2026-12-09) and is fully qualified: store install, VM
certification and a remote `cap new` download+verify e2e all passed with it.
Re-running the target rebuilds and re-signs it (the dev key may rotate —
re-qualify cap's anchor list after any key change).

## Linux LLVM/Clang (first-class recipe; first qualification run pending)

```sh
make toolchain-llvm-bundle         # HOURS (≈2–4 h on a 16+ core host)
# -> .bootstrap/toolchain-archive-llvm/
```

What it builds (pins in `tools/toolchain/build-llvm-bundle.sh`):

| component | version | provenance |
|---|---|---|
| llvm-project | 23.1.7 | `github.com/llvm/llvm-project/releases/download/llvmorg-23.1.7/llvm-project-23.1.7.src.tar.xz`, sha256 `dad1251b…6923c`, tag commit `93e9f48a…` |

`LLVM_ENABLE_PROJECTS=clang;libcxx;libcxxabi`, X86 targets only, Release,
no tests/assertions. `bin/cc`→clang, `bin/cxx`→clang++, `bin/ar`→llvm-ar.
The catalog identity is `clang-23.1.7-x86_64-linux-gnu`: cap's normalized
Linux triple (same vocabulary the GCC bundle uses; clang itself reports the
equivalent `x86_64-pc-linux-gnu`, which the whitelist also accepts).

**Status: the script and pins are committed, but the first full build has
not run yet** (it takes hours). Treat the LLVM bundle as unqualified until
you complete the certification steps below once.

**Selection note:** the platform default on Linux is **gcc**
(`default_toolchain_preference`). A clang bundle is chosen explicitly —
either a project pin (`cap-toolchain.toml`: `family = "clang"`,
`version = "23.1.7"`, `target = "x86_64-linux-gnu"`) or the user default
(`~/.cap/config.toml [toolchain]`, rustup-style, written by
`cap new`/`init` when a remote is configured).

## Cross compilation (`cap build --platform`)

cap cross-compiles under Linux with
`cap build --platform NAME[,NAME...]` — a comma-separated list builds each
platform in turn from one invocation (per-platform build root
`<build-root>/<platform>`; a single `linux` build keeps the classic layout;
the reported compdb is the first platform's, every platform's compdb lives
in its invocation directory; the first failing platform fails the call):

| --platform | target triple | what works on a Linux host |
|---|---|---|
| `linux` | host (the default) | full builds |
| `windows` | `x86_64-w64-windows-gnu` | full `.exe` with a clang+mingw-w64 cross toolchain (recipe below) |
| `freebsd` | `x86_64-unknown-freebsd` | full binaries with the FreeBSD base sysroot (recipe below); plain host clang gives compile + static libraries |
| `macos` | `x86_64-apple-darwin` | compile + static libraries; binaries need the macOS SDK (Apple license — build on macOS) |
| `wasm` | `wasm32-wasip1` | full `.wasm` binaries with wasi-sdk (recipe below); run them with wasmtime |

How it works: each name maps to a triple (`cap.toolchain.host`'s
`platform_cross_target`), then `probe_cross_toolchain` classifies the
platform's toolchain:

- a **clang-based** C++ driver (its `--version` says "clang") may target
  any triple — cap injects `--target=<triple>` into every compile and link
  action;
- a **GCC-family** driver must be a *dedicated* cross toolchain: both
  compilers' `-dumpmachine` must agree and match the platform family (no
  flag is injected — GCC drivers reject `--target`).

Per-platform toolchains: `--cc`/`--cxx`/`--ar` flags (or config/pin) give
the BASE toolchain for the whole call; a platform may override it with the
`CAP_TOOLCHAIN_<PLATFORM>_CC` / `_CXX` / `_AR` environment trio (any
member set requires all three; absolute paths). That is how one
`--platform windows,linux,freebsd,wasm` call uses a different toolchain
per platform. Without an override the base toolchain is probed for the
platform and rejected with a clear diagnostic when it cannot target it.

Either way the toolchain must still satisfy cap's compiler contract:
`-fmodules` is always required; the P1689R5 dependency scan (a GCC 16
feature — clang lacks it) is required only for builds with C++ module
(`.cppm`) sources. Module-free builds run on any probed-OK toolchain in
"no-scan mode" (the clang-family cross toolchains below); a toolchain that
fails the probe is rejected before any build work. Windows link outputs
carry the `.exe` suffix the PE driver appends (cargo names target binaries
that way too). `cap run --platform <non-linux>` is rejected with a clear
diagnostic: the host cannot execute foreign binaries (build cross targets
with `cap build`; run wasm with wasmtime). x86_64 only in v1.

Note the split: `--platform` is a build-side vocabulary; the *catalog*
target whitelist (bundle distribution) separately covers
freebsd/darwin/msvc but not `*-windows-gnu`/`wasm32-*` — publishing cross
bundles for those needs a whitelist amendment (owner decision, like MinGW).

### WebAssembly — wasi-sdk (full binaries)

```sh
# one-time: fetch a relocatable wasi-sdk (github.com/WebAssembly/wasi-sdk)
SDK=$PWD/.bootstrap/cross/wasi-sdk
cap build --platform wasm \
  --cc $SDK/bin/clang --cxx $SDK/bin/clang++ --ar $SDK/bin/llvm-ar \
  --manifest-path <dir>/cap.toml
# -> .cap/build/<inv>/…/artifact  (WebAssembly MVP module)
wasmtime run <artifact>; echo $?     # the program's exit code
```

Known constraint: cap compiles every C++ source in module mode, and
wasi-sdk 34's libc++ cannot build the `<cstdio>` module for wasm (wchar.h
redefinitions + the `signal.h` guard). Fixtures without system headers
(e.g. `int main() { return 42; }`) build and run fine; header-using wasm
code waits on a wasi-sdk/libc++ module fix.

### Windows — clang + a relocatable mingw-w64 tree (full .exe)

cap needs a clang-based driver (the module contract) *and* mingw-w64
headers/runtime for the Windows ABI. Where no mingw-w64 is system-installed
under `/usr`, wire a **wrapper driver** — the same pattern as the bundles'
`bin/cc` wrappers — and point `--cc`/`--cxx` at it:

```sh
# one-time: relocatable mingw-w64 (musl.cc) — extract anywhere
M=$PWD/.bootstrap/cross/musl-mingw
cat > $PWD/.bootstrap/cross/wrap-mingw <<EOF
#!/bin/sh
M=$M
exec clang --target=x86_64-w64-windows-gnu \\
  -isystem \$M/x86_64-w64-mingw32/include \\
  -isystem \$M/x86_64-w64-mingw32/include/c++/11.2.1 \\
  -isystem \$M/x86_64-w64-mingw32/include/c++/11.2.1/x86_64-w64-mingw32 \\
  -B\$M/x86_64-w64-mingw32/lib \\
  -L\$M/x86_64-w64-mingw32/lib \\
  -L\$M/lib/gcc/x86_64-w64-mingw32/11.2.1 \\
  "\$@"
EOF
chmod +x $PWD/.bootstrap/cross/wrap-mingw
cap build --platform windows \
  --cc $PWD/.bootstrap/cross/wrap-mingw \
  --cxx $PWD/.bootstrap/cross/wrap-mingw \
  --ar $M/bin/x86_64-w64-mingw32-ar \
  --manifest-path <dir>/cap.toml
# -> .cap/build/<inv>/…/artifact  (PE32+ executable for MS Windows)
```

cap injects `--target=x86_64-w64-windows-gnu` (the wrapper's own
`--target` is the same triple — harmless duplicate). The wrapper's
`--version` reports clang, so cap classifies it as clang-based. A
dedicated cross *GCC* toolchain works too when it is GCC 16-class
(`-fmodules`); older ones (e.g. musl.cc's GCC 11) fail cap's compiler
contract and are rejected.

### FreeBSD — base.txz sysroot (full binaries)

The FreeBSD release `base.txz` is a legitimate Linux-downloadable sysroot
(crt objects, libc, headers). Extract it and wire a clang wrapper (the same
wrapper pattern as the Windows recipe):

```sh
# one-time: the release base sysroot
FB=$PWD/.bootstrap/cross/freebsd
mkdir -p $FB/root && curl -sSfL -o $FB/base.txz \
  https://download.freebsd.org/releases/amd64/15.1-RELEASE/base.txz
tar -xf $FB/base.txz -C $FB/root    # usr/lib/crt1.o, libc.a/so, usr/include/...

cat > $PWD/.bootstrap/cross/wrap-freebsd << EOF
#!/bin/sh
FB=$FB/root
exec clang --target=x86_64-unknown-freebsd --sysroot \$FB -B\$FB/usr/lib "\$@"
EOF
chmod +x $PWD/.bootstrap/cross/wrap-freebsd

CAP_TOOLCHAIN_FREEBSD_CC=$PWD/.bootstrap/cross/wrap-freebsd \
CAP_TOOLCHAIN_FREEBSD_CXX=$PWD/.bootstrap/cross/wrap-freebsd \
CAP_TOOLCHAIN_FREEBSD_AR=/usr/bin/llvm-ar \
cap build --platform freebsd --manifest-path <dir>/cap.toml
# -> ELF 64-bit LSB executable, for FreeBSD 15.1 (runs under FreeBSD's loader)
```

Without the sysroot, plain host clang still compiles system-header-free C++
into FreeBSD ELF objects + static libraries (`--lib`).

### macOS — compile + static libraries only

Host clang + `--platform macos` compiles system-header-free C++ into Mach-O
64 objects and archives them into static libraries (`--lib`). Binaries are
NOT linkable on a Linux host: linking needs the macOS SDK (libSystem, crt)
which carries an Apple license and exists only on macOS — the host linker
rejects the Mach-O emulation outright. Build macOS binaries on macOS (or a
macOS CI runner) and publish them as bundles via the toolchain server.

### Cross toolchains as bundles (future)

The clean long-term story: cross toolchains as signed bundles on the
toolchain server (`family=clang`, `target=<cross triple>`), selected by
pin/user-default like any other bundle. The build pipeline in this document
already produces that shape; the cross triples above are the starting
vocabulary.

## How cap consumes a bundle

Local (no server):

```sh
cap toolchain install <archive-dir> [--store DIR]   # verify + install now
# or let provisioning fetch on demand:
CAP_TOOLCHAIN_ARCHIVE=<archive-dir-or-file-url> cap build
```

Remote (the toolchain server — `servers/toolchain-server/`):

```sh
cd servers/toolchain-server
podman-compose up -d --build                        # serves 127.0.0.1:8443, mTLS upload :8444
# publish the bundle (server re-signs the catalog with its own key):
curl --cacert pki/certs/ca.crt --cert pki/certs/client.crt --key pki/certs/client.key \
     -F catalog=@catalog.toml -F bundle=@<id>.tar.zst https://127.0.0.1:8444/upload
```

A cap binary trusts a catalog only if its signature matches an embedded
anchor. The dev anchor is compiled in by default; to also trust the
toolchain server's key, build cap with both (semicolon-separated list):

```sh
make cap CAP_TOOLCHAIN_ANCHORS_HEX="$(cat .bootstrap/toolchain-keys/anchor.pub);$(cat servers/toolchain-server/pki/certs/anchor.pub)"
```

Then point cap at the server (and at its private CA for transport TLS):

```sh
CAP_TOOLCHAIN_REMOTE=https://127.0.0.1:8443 \
CURL_CA_BUNDLE=$PWD/servers/toolchain-server/pki/certs/ca.crt \
cap new --binary myproj        # provisions the platform default, verifies, installs
```

## Certification (do this once per new bundle/version)

1. **VM**: `sh tools/toolchain/vm-toolchain-certify.sh <archive-dir>`
   (Debian 13 QEMU/KVM qualification VM; installs + runs the probe).
2. **Remote e2e**: publish per above, then `cap new` against
   `CAP_TOOLCHAIN_REMOTE` with a cap binary trusting the signing anchor —
   the download must verify and build (`cap build`, `cap run`).

## Bumping a version pin (owner decision, ADR-0028)

Stable releases only. For a new GCC/LLVM: record the upstream tarball URL +
sha256 (download it and `sha256sum`) and the release tag commit (40-hex,
`api.github.com/repos/llvm/llvm-project/git/ref/tags/<tag>` for LLVM; the
gcc-mirror tag for GCC), update the pins at the top of
`build-<family>-bundle.sh`, rebuild, re-certify, and re-cut the anchor list
if the signing key changed. The `PROVENANCE` file beside each archive
records exactly what was built.

## Later platforms (roadmap)

| platform | default family | catalog target(s) | status |
|---|---|---|---|
| FreeBSD | clang | `x86_64/aarch64-unknown-freebsd` (whitelisted) | needs a FreeBSD host (or a cross-build decision); same script pattern, `pkg`-based deps |
| macOS | clang | `x86_64/aarch64-apple-darwin` (whitelisted) | must build **on** macOS (Xcode SDK, Apple license) — cannot be a Linux container build |
| Windows/MSVC | msvc | `x86_64/aarch64-pc-windows-msvc` (whitelisted) | not started |
| MinGW | (gnu) | **not whitelisted** — `x86_64-pc-windows-gnu` is absent from the catalog whitelist | needs a whitelist amendment (defense-in-depth bound, owner decision) + an msys2/mingw-w64 build recipe first |

The whitelist lives in `projects/cap-toolchain/catalog.cppm`
(`catalog_is_supported_target`); the platform defaults in
`projects/cap-toolchain/host.cppm` (`default_toolchain_preference`). Both
are signature-verified contracts — extend them deliberately, with tests.