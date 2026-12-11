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