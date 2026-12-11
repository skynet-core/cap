# cap bootstrap orchestrator — GNU Make only. No CMake, Meson or Ninja.
# Requires git, POSIX shell, a C++26-capable C++ compiler, and GNU Make.
# v1.4: every Boost build requires explicit verified BOOST_VERSION and full BOOST_COMMIT.
SHELL := /bin/sh
# Pinned system compiler. The verified reference toolchain is Homebrew GCC 16
# (g++-16/gcc-16); this host has no brew install, so the pins point at the
# system GCC 16 toolchain the release is verified with (recorded deviation:
# /usr/bin/g++ GCC 16.2.1 on CachyOS). Plain assignment so environment CXX
# cannot silently switch the toolchain; override on the make command line for
# other hosts (CXX=/path/to/g++ make ...).
CXX = /usr/bin/g++
CC = /usr/bin/gcc
# Boost.Build ignores CC/CXX env vars for toolset selection (it searches PATH
# for g++); pin it explicitly via user-config.jam + BOOST_BUILD_USER_CONFIG.
# Recursive assignment: BOOTSTRAP_ROOT is defined later in the file.
BOOST_USER_CONFIG = $(BOOTSTRAP_ROOT)/user-config.jam
export BOOST_BUILD_USER_CONFIG = $(BOOST_USER_CONFIG)
export CC CXX
# Second pinned toolchain for sanitizer jobs only (docs/QUALITY.md mandates
# Clang configurations); the GCC pins above stay the build/coverage compiler.
# Deviation recorded: brew clang is absent on this host, pinned to the system
# clang used for the sanitizer matrix (/usr/bin/clang++ 23.1.5).
CLANG = /usr/bin/clang++
# Coverage tooling: gcovr (pinned local venv install). lcov 2.6's perl
# dependency chain (DateTime -> namespace::autoclean -> Variable::Magic XS)
# cannot be installed host-portably without system packages; gcovr reads the
# same gcov data. Create with: python3 -m venv .bootstrap/venv &&
# .bootstrap/venv/bin/pip install gcovr. See GOAL-linux-pm-release.md G1.
GCOVR ?= $(BOOTSTRAP_ROOT)/venv/bin/gcovr
GCovTool ?= gcov
# TSan job scope: process_test excluded (children are uninstrumented).
CAP_CORE_TSAN_TESTS := diagnostic_test filesystem_test sync_test sync_stress_test process_async_test
# Recorded no-regression coverage baseline (gcovr, this-host measurement
# 2026-12-08: 83.4% lines / 52.4% branches; see COVERAGE-WAIVER.md addendum).
# The release goal's 95/95 line+branch gate applies at candidate freeze
# (GOAL-linux-pm-release.md); until cap-core reaches it the gate is
# no-regression vs this baseline.
CAP_COV_BASELINE_LINE := 83
CAP_COV_BASELINE_BRANCH := 52
GIT ?= git
# Boost pin: verified defaults (Boost 1.92.0 @ afdfa325...) per owner direction
# 2026-12-09, so `make cap`/`bootstrap-dev`/`check` need no Boost arguments on
# this verified configuration. `?=` keeps command-line (BOOST_VERSION=...
# BOOST_COMMIT=...) and environment overrides winning. This relaxes the v1.4
# "must be explicitly provided" rule to "verified default, overridable"; the
# value is a specific verified release, never `latest`.
BOOST_VERSION ?= 1.92.0
BOOST_COMMIT ?= afdfa32505af73e3d208144b3f623f0096cb62b6
BOOST_REPO ?= https://github.com/boostorg/boost.git
BOOST_COMPONENTS ?= filesystem program_options json
BOOST_JOBS ?= 4
BOOST_VARIANT ?= release
BOOTSTRAP_ROOT ?= $(CURDIR)/.bootstrap
BOOST_SRC := $(BOOTSTRAP_ROOT)/boost-src
BOOST_PREFIX := $(BOOTSTRAP_ROOT)/boost-install
BOOST_STAMP := $(BOOST_PREFIX)/.cap-boost-built
# Embedded toolchain trust anchor (M0 dev keypair; owner decision
# 2026-12-09). Empty when the key file is absent — `cap toolchain install`
# then fails closed. Production keys move to GitHub CI secrets before the
# first public release (ADR-0028).
CAP_TOOLCHAIN_ANCHOR := $(shell cat '$(BOOTSTRAP_ROOT)/toolchain-keys/anchor.pub' 2>/dev/null || true)
# The LIST of trusted catalog-signing anchors (semicolon-separated 64-char
# hex ed25519 public keys), embedded as CAP_TOOLCHAIN_ANCHORS_HEX. Defaults
# to the single dev anchor; override (to add the toolchain-server key or
# rotate) with e.g. `make CAP_TOOLCHAIN_ANCHORS_HEX=<hex1>;<hex2>`. cap
# validates a catalog signature against ANY key in this list
# (cap.toolchain.anchor::embedded_anchors → verify_catalog_signature).
CAP_TOOLCHAIN_ANCHORS_HEX ?= $(CAP_TOOLCHAIN_ANCHOR)
CAP_BOOTSTRAP_SRC ?= bootstrap/main.cpp
CAP_BOOTSTRAP_BIN := $(BOOTSTRAP_ROOT)/bin/cap-bootstrap
CAP_CORE_TESTS := \
  projects/cap-core/tests/diagnostic_test.cpp \
  projects/cap-core/tests/filesystem_test.cpp \
  projects/cap-core/tests/process_test.cpp \
  projects/cap-core/tests/digest_test.cpp \
  projects/cap-core/tests/primitives_test.cpp \
  projects/cap-core/tests/sync_test.cpp \
  projects/cap-core/tests/sync_stress_test.cpp \
  projects/cap-core/tests/process_async_test.cpp
CAP_CORE_TEST_GOLDEN := projects/cap-core/tests/golden/diagnostic_format.txt
CAP_CORE_MODULES := diagnostic clock stop_token digest logger filesystem sync process
BOOTSTRAP_PROBES_ROOT := $(BOOTSTRAP_ROOT)/bootstrap-probes
BOOTSTRAP_MODULE_PROBE := projects/cap-bootstrap/tests/module_probe.cppm
BOOTSTRAP_MODULE_PROBE_TEST := projects/cap-bootstrap/tests/module_probe_test.cpp

# Compiler capability probe: C++26 reflection (RELEASE-CHECKLIST.md).
# Records that the pinned toolchain compiles and runs the probe; no cap
# source depends on reflection yet (cap-meta deferred).
reflection-probe: prerequisites
	@mkdir -p '$(BOOTSTRAP_ROOT)/probes'
	@$(CXX) -std=c++26 -freflection -Wall -Wextra -Werror '$(CURDIR)/projects/cap-meta/tests/reflection_probe.cpp' -o '$(BOOTSTRAP_ROOT)/probes/reflection-probe'
	@'$(BOOTSTRAP_ROOT)/probes/reflection-probe'
	@printf 'reflection-probe: pinned compiler supports C++26 reflection (^^T syntax, -freflection)\n'

.PHONY: help prerequisites bootstrap-probes reflection-probe boost-fetch boost-bootstrap boost-build boost bootstrap bootstrap-dev cap self-host toolchain-m0-driver toolchain-m0-bundle toolchain-gcc-bundle toolchain-llvm-bundle core-test sanitize sanitize-toolchain core-coverage coverage-corpus coverage-toolchain test check coverage bench profile install clean boost-clean test-modules test-core test-bootstrap test-manifest test-workspace test-toolchain test-lock test-lock-project test-resolver test-sources test-coordinator test-cache-local test-cache-action test-pipeline test-fixture1 test-cap-test test-build test-depfile test-plan test-scheduler test-cli test-compdb test-stress test-stress-tsan bench-core bench-parser bench-scheduler bench-toolchain profile-core profile-parser profile-toolchain
help:
	@printf '%s\n' 'Targets: prerequisites bootstrap-probes boost-fetch boost-bootstrap boost-build boost bootstrap bootstrap-dev cap self-host toolchain-m0-bundle toolchain-gcc-bundle toolchain-llvm-bundle core-test sanitize sanitize-toolchain core-coverage coverage-toolchain test-modules test-toolchain test check coverage bench bench-core bench-parser bench-scheduler bench-toolchain profile profile-core profile-parser profile-toolchain install clean'
prerequisites:
	@command -v $(GIT) >/dev/null || { echo 'ERROR: git is required' >&2; exit 1; }
	@command -v $(CXX) >/dev/null || { echo 'ERROR: C++ compiler is required' >&2; exit 1; }
	@command -v sort >/dev/null || { echo 'ERROR: sort is required' >&2; exit 1; }
	@printf 'int main() { return 0; }\n' | $(CXX) -std=c++26 -x c++ -fsyntax-only - >/dev/null || { echo 'ERROR: compiler does not accept C++26' >&2; exit 1; }
	@echo 'NOTE: reflection support requires a separate feature probe before compiling reflection-dependent cap sources.'

# Opt-in named-module check; each invocation retains its fresh directory as evidence.
bootstrap-probes:
	@set -eu; \
	  command -v $(CXX) >/dev/null || { echo 'ERROR: configured C++ compiler not found: $(CXX)' >&2; exit 1; }; \
	  mkdir -p '$(BOOTSTRAP_PROBES_ROOT)'; \
	  probe_dir=$$(mktemp -d '$(BOOTSTRAP_PROBES_ROOT)/run.XXXXXXXX'); \
	  echo "bootstrap-probes: evidence directory $$probe_dir"; \
	  (cd "$$probe_dir" && $(CXX) -std=c++26 -fmodules -x c++ -c '$(CURDIR)/$(BOOTSTRAP_MODULE_PROBE)' -o module_probe.o) || { echo 'ERROR: C++26 named module interface probe failed' >&2; exit 1; }; \
	  (cd "$$probe_dir" && $(CXX) -std=c++26 -fmodules '$(CURDIR)/$(BOOTSTRAP_MODULE_PROBE_TEST)' module_probe.o -o module_probe_test) || { echo 'ERROR: C++26 named module importer probe failed' >&2; exit 1; }; \
	  "$$probe_dir/module_probe_test" || { echo 'ERROR: C++26 named module importer runtime probe failed' >&2; exit 1; }; \
	  echo 'bootstrap-probes: separate C++26 named-module importer compiled and ran.'

# Fetch complete Boost superproject with its submodules; never execute other project build systems.
boost-fetch: prerequisites
	@test -n '$(BOOST_VERSION)' && test '$(BOOST_VERSION)' != latest || { echo 'ERROR: set BOOST_VERSION to a verified exact Boost release' >&2; exit 1; }
	@printf '%s' '$(BOOST_COMMIT)' | grep -Eq '^[[:xdigit:]]{40}$$' || { echo 'ERROR: set BOOST_COMMIT to the verified full 40-hex commit' >&2; exit 1; }
	@mkdir -p '$(BOOTSTRAP_ROOT)'
	@if test -d '$(BOOST_SRC)/.git'; then \
	  echo 'Verifying preseeded/existing Boost checkout'; \
	else \
	  echo 'Fetching pinned Boost $(BOOST_VERSION)'; \
	  $(GIT) clone --branch 'boost-$(BOOST_VERSION)' --depth 1 --recurse-submodules --shallow-submodules '$(BOOST_REPO)' '$(BOOST_SRC)' || exit 1; \
	fi
	@actual=$$(cd '$(BOOST_SRC)' && $(GIT) rev-parse HEAD) || exit 1; \
	  test "$$actual" = '$(BOOST_COMMIT)' || { echo 'ERROR: Boost checkout revision mismatch; use make boost-clean then retry' >&2; exit 1; }; \
	  tag=$$($(GIT) -C '$(BOOST_SRC)' rev-parse --verify 'refs/tags/boost-$(BOOST_VERSION)^{commit}') || { echo 'ERROR: Boost release tag missing or invalid' >&2; exit 1; }; \
	  test "$$tag" = "$$actual" || { echo 'ERROR: Boost checkout is not at the requested release tag' >&2; exit 1; }; \
	  submodules=$$($(GIT) -C '$(BOOST_SRC)' submodule status --recursive) || { echo 'ERROR: cannot inspect Boost submodules' >&2; exit 1; }; \
	  if printf '%s\n' "$$submodules" | grep -E '^[+-U]' >/dev/null; then echo 'ERROR: Boost submodule checkout incomplete or modified' >&2; exit 1; else test $$? -eq 1 || exit 1; fi; \
	  check='flags=$$("'"$(GIT)"'" ls-files -v) || exit 1; \
	    if printf "%s\n" "$$flags" | grep -E "^[a-zS] " >/dev/null; then exit 1; else test $$? -eq 1 || exit 1; fi; \
	    "'"$(GIT)"'" diff --cached --quiet --ignore-submodules=none && "'"$(GIT)"'" --no-optional-locks diff --quiet --ignore-submodules=untracked'; \
	  (cd '$(BOOST_SRC)' && sh -c "$$check") && $(GIT) -C '$(BOOST_SRC)' submodule foreach --quiet --recursive "$$check" || { echo 'ERROR: Boost tracked files or index are modified or unverifiable' >&2; exit 1; }; \
	  printf '%s\n' "$$actual" > '$(BOOTSTRAP_ROOT)/boost-commit.txt' && \
	  printf '%s\n' '$(BOOST_VERSION)' > '$(BOOTSTRAP_ROOT)/boost-version.txt' && \
	  printf '%s\n' "$$submodules" > '$(BOOTSTRAP_ROOT)/boost-submodules.txt' || { echo 'ERROR: cannot record Boost source identities' >&2; exit 1; }

boost-bootstrap: boost-fetch
	@test -x '$(BOOST_SRC)/bootstrap.sh' || { echo 'ERROR: Boost bootstrap.sh missing (POSIX host expected)' >&2; exit 1; }
	@printf 'using gcc : : %s ;\n' '$(CXX)' > '$(BOOST_USER_CONFIG)'
	@cd '$(BOOST_SRC)' && ./bootstrap.sh

boost-build: boost-bootstrap
	@sh bootstrap/boost-install.sh prepare '$(BOOTSTRAP_ROOT)' '$(BOOST_PREFIX)' '$(BOOST_VERSION)' '$(BOOST_COMMIT)'
	@mkdir -p '$(BOOST_PREFIX)'
	@cd '$(BOOST_SRC)' && ./b2 -j'$(BOOST_JOBS)' variant='$(BOOST_VARIANT)' link=static threading=multi --prefix='$(BOOST_PREFIX)' $(foreach lib,$(BOOST_COMPONENTS),--with-$(lib)) install
	@cp '$(BOOTSTRAP_ROOT)/boost-commit.txt' '$(BOOST_PREFIX)/boost-commit.txt'
	@cp '$(BOOTSTRAP_ROOT)/boost-version.txt' '$(BOOST_PREFIX)/boost-version.txt'
	@sh bootstrap/boost-install.sh record '$(BOOTSTRAP_ROOT)' '$(BOOST_PREFIX)' '$(BOOST_VERSION)' '$(BOOST_COMMIT)'
	@touch '$(BOOST_STAMP)'

boost: boost-build

# Local development CLI only; never fetch or rebuild Boost.
bootstrap-dev:
	@set -eu; \
	  test -n '$(BOOST_VERSION)' && test '$(BOOST_VERSION)' != latest || { echo 'ERROR: set BOOST_VERSION to a verified exact Boost release' >&2; exit 1; }; \
	  printf '%s' '$(BOOST_COMMIT)' | grep -Eq '^[[:xdigit:]]{40}$$' || { echo 'ERROR: set BOOST_COMMIT to the verified full 40-hex commit' >&2; exit 1; }; \
	  sh bootstrap/boost-install.sh verify '$(BOOTSTRAP_ROOT)' '$(BOOST_PREFIX)' '$(BOOST_VERSION)' '$(BOOST_COMMIT)'; \
	  boost_prefix=$$(CDPATH= cd '$(BOOST_PREFIX)' && pwd -P); \
	  mkdir -p '$(BOOTSTRAP_ROOT)/dev'; \
	  dir=$$(mktemp -d '$(BOOTSTRAP_ROOT)/dev/run.XXXXXXXX'); \
	  dir=$$(cd "$$dir" && pwd -P); \
	  cd "$$dir"; \
	  set --; \
	  for src in \
	    projects/cap-core/diagnostic.cppm projects/cap-core/stop_token.cppm projects/cap-core/sync.cppm projects/cap-core/digest.cppm projects/cap-core/filesystem.cppm projects/cap-core/process.cppm \
	    projects/cap-manifest/manifest.cppm projects/cap-manifest/sources.cppm projects/cap-workspace/workspace.cppm \
	    projects/cap-workspace/dependencies.cppm projects/cap-lock/lock_local.cppm projects/cap-lock/project.cppm \
	    projects/cap-resolver/resolver.cppm projects/cap-cache/local_store.cppm projects/cap-sources/sources.cppm projects/cap-sources/coordinator.cppm \
	    projects/cap-build/actions.cppm projects/cap-build/action_key.cppm projects/cap-build/modules.cppm projects/cap-build/plan.cppm projects/cap-build/scheduler.cppm projects/cap-build/depfile.cppm projects/cap-build/native_binary.cppm \
	    projects/cap-compdb/src/compdb.cppm projects/cap-toolchain/host.cppm \
	    projects/cap-toolchain/capabilities.cppm \
	    projects/cap-toolchain/anchor.cppm projects/cap-toolchain/ed25519.cppm \
	    projects/cap-toolchain/bundle.cppm projects/cap-toolchain/catalog.cppm \
	    projects/cap-toolchain/archive.cppm projects/cap-toolchain/store.cppm \
	    projects/cap-toolchain/provision.cppm \
	    projects/cap-test/test.cppm \
	    projects/cap-cli/toolchain_source.cppm projects/cap-cli/build_options.cppm projects/cap-cli/workspace_targets.cppm projects/cap-cli/pipeline.cppm projects/cap-cli/test_command.cppm projects/cap-cli/standalone.cppm projects/cap-cli/install_command.cppm projects/cap-cli/scaffold.cppm projects/cap-cli/toolchain_command.cppm; do \
	    obj=$$(echo "$${src}" | sed 's|/|__|g'); obj=$${obj%.cppm}.o; \
	    $(CXX) -std=c++26 -Wall -Wextra -Werror -fmodules '-DCAP_TOOLCHAIN_ANCHOR_HEX="$(CAP_TOOLCHAIN_ANCHOR)"' '-DCAP_TOOLCHAIN_ANCHORS_HEX="$(CAP_TOOLCHAIN_ANCHORS_HEX)"' -isystem "$$boost_prefix/include" -x c++ -c '$(CURDIR)/'$$src -o "$$obj"; \
	    set -- "$$@" "$$obj"; \
	  done; \
	  $(CXX) -std=c++26 -Wall -Wextra -Werror -fmodules -c '$(CURDIR)/projects/cap-cli/main.cpp' -o main.o; \
	  $(CXX) -fmodules -static-libstdc++ -static-libgcc main.o "$$@" "$$boost_prefix/lib/libboost_json.a" -o cap; \
	  ./cap build --help >/dev/null; \
	  printf '%s\n' "$$dir/cap" > '$(BOOTSTRAP_ROOT)/dev/.last-dev-cap'; \
	  printf 'development cap: %s/cap\n' "$$dir"

# Build the development cap CLI and leave a copy at a stable path
# (.bootstrap/bin/cap). Reuses bootstrap-dev (no duplicated module loop);
# requires the explicit Boost pin per BOOST-POLICY (BOOST_VERSION/BOOST_COMMIT).
# The linked binary uses -static-libstdc++/-static-libgcc (bootstrap-dev link
# line): release artifacts must run with only libc/libm/the dynamic loader
# (docs/RELEASE-PACKAGING.md + GETTING-STARTED runtime guarantee; the 1.0.0
# packaging did this relink manually — now encoded so `make cap` cannot drift).
cap: bootstrap-dev
	@set -eu; \
	  dev_cap=$$(cat '$(BOOTSTRAP_ROOT)'/dev/.last-dev-cap 2>/dev/null); \
	  test -n "$$dev_cap" && test -x "$$dev_cap" || { echo 'ERROR: bootstrap-dev produced no cap binary' >&2; exit 1; }; \
	  mkdir -p '$(BOOTSTRAP_ROOT)/bin'; \
	  cp "$$dev_cap" '$(BOOTSTRAP_ROOT)/bin/cap'; \
	  '$(BOOTSTRAP_ROOT)/bin/cap' build --help >/dev/null; \
	  printf 'cap: %s/cap\n' '$(BOOTSTRAP_ROOT)/bin'

# cap-core M0 contract tests (stage-0: pinned system compiler, assert-based runner, no framework).
core-test: prerequisites
	@mkdir -p '$(BOOTSTRAP_ROOT)/bin' '$(BOOTSTRAP_ROOT)/modules/gcc-normal'
	@for module in $(CAP_CORE_MODULES); do \
	  (cd '$(BOOTSTRAP_ROOT)/modules/gcc-normal' && $(CXX) -std=c++26 -Wall -Wextra -Werror -fmodules -x c++ -c '$(CURDIR)/projects/cap-core/'$$module.cppm -o $$module.o) || exit 1; \
	done
	@for src in $(CAP_CORE_TESTS); do \
	  name=$${src##*/}; name=$${name%.cpp}; \
	  (cd '$(BOOTSTRAP_ROOT)/modules/gcc-normal' && $(CXX) -std=c++26 -Wall -Wextra -Werror -fmodules -I'$(CURDIR)/projects/cap-core/include' -I'$(CURDIR)/projects/cap-core/tests' '$(CURDIR)/'$$src $(addsuffix .o,$(CAP_CORE_MODULES)) -o "$(BOOTSTRAP_ROOT)/bin/cap-core-$$name") || exit 1; \
	done
	@$(TEST_RUN) '$(BOOTSTRAP_ROOT)/bin/cap-core-diagnostic_test' '$(CAP_CORE_TEST_GOLDEN)'
	@$(TEST_RUN) '$(BOOTSTRAP_ROOT)/bin/cap-core-filesystem_test'
	@$(TEST_RUN) '$(BOOTSTRAP_ROOT)/bin/cap-core-process_test'
	@$(TEST_RUN) '$(BOOTSTRAP_ROOT)/bin/cap-core-digest_test'
	@$(TEST_RUN) '$(BOOTSTRAP_ROOT)/bin/cap-core-primitives_test'
	@$(TEST_RUN) '$(BOOTSTRAP_ROOT)/bin/cap-core-sync_test'
	@$(TEST_RUN) '$(BOOTSTRAP_ROOT)/bin/cap-core-sync_stress_test'
	@$(TEST_RUN) '$(BOOTSTRAP_ROOT)/bin/cap-core-process_async_test'

# Sanitizer jobs on the pinned clang: ASan+UBSan+LeakSanitizer (all suites,
# separate binaries from TSan), TSan (diagnostic and filesystem suites only).
# Rejected combinations are documented, never claimed (docs/QUALITY.md):
# MSan (no fully instrumented dependencies on this host),
# TSan+process_test (child processes are uninstrumented).
sanitize: prerequisites
	@command -v $(CLANG) >/dev/null || { echo 'ERROR: pinned clang not found at $(CLANG)' >&2; exit 1; }
	@mkdir -p '$(BOOTSTRAP_ROOT)/sanitize'
	@mkdir -p '$(BOOTSTRAP_ROOT)/modules/clang-asan'
	@for module in $(CAP_CORE_MODULES); do \
	  $(CLANG) -std=c++26 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Iprojects/cap-core/include -Iprojects/cap-core/tests -fprebuilt-module-path='$(BOOTSTRAP_ROOT)/modules/clang-asan' --precompile projects/cap-core/$$module.cppm -o '$(BOOTSTRAP_ROOT)/modules/clang-asan/cap.core.'$$module.pcm || exit 1; \
	  $(CLANG) -std=c++26 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -fprebuilt-module-path='$(BOOTSTRAP_ROOT)/modules/clang-asan' -c '$(BOOTSTRAP_ROOT)/modules/clang-asan/cap.core.'$$module.pcm -o '$(BOOTSTRAP_ROOT)/modules/clang-asan/'$$module.o || exit 1; \
	done
	@for src in $(CAP_CORE_TESTS); do \
	  name=$${src##*/}; name=$${name%.cpp}; \
	  $(CLANG) -std=c++26 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Iprojects/cap-core/include -Iprojects/cap-core/tests -fprebuilt-module-path='$(BOOTSTRAP_ROOT)/modules/clang-asan' $$src $(addprefix $(BOOTSTRAP_ROOT)/modules/clang-asan/,$(addsuffix .o,$(CAP_CORE_MODULES))) -o "$(BOOTSTRAP_ROOT)/sanitize/asan-$$name" || exit 1; \
	done
	@for name in $(notdir $(patsubst %.cpp,%,$(CAP_CORE_TESTS))); do \
	  if [ "$$name" = "diagnostic_test" ]; then \
	    "$(BOOTSTRAP_ROOT)/sanitize/asan-$$name" '$(CAP_CORE_TEST_GOLDEN)'; \
	  else \
	    "$(BOOTSTRAP_ROOT)/sanitize/asan-$$name"; \
	  fi; \
	done
	@mkdir -p '$(BOOTSTRAP_ROOT)/modules/clang-tsan'
	@for module in $(CAP_CORE_MODULES); do \
	  $(CLANG) -std=c++26 -Wall -Wextra -fsanitize=thread -fno-sanitize-recover=all -fprebuilt-module-path='$(BOOTSTRAP_ROOT)/modules/clang-tsan' --precompile projects/cap-core/$$module.cppm -o '$(BOOTSTRAP_ROOT)/modules/clang-tsan/cap.core.'$$module.pcm || exit 1; \
	  $(CLANG) -std=c++26 -Wall -Wextra -fsanitize=thread -fno-sanitize-recover=all -fprebuilt-module-path='$(BOOTSTRAP_ROOT)/modules/clang-tsan' -c '$(BOOTSTRAP_ROOT)/modules/clang-tsan/cap.core.'$$module.pcm -o '$(BOOTSTRAP_ROOT)/modules/clang-tsan/'$$module.o || exit 1; \
	done
	@for name in $(CAP_CORE_TSAN_TESTS); do \
	  src=projects/cap-core/tests/$$name.cpp; \
	  $(CLANG) -std=c++26 -Wall -Wextra -fsanitize=thread -fno-sanitize-recover=all -Iprojects/cap-core/include -Iprojects/cap-core/tests -fprebuilt-module-path='$(BOOTSTRAP_ROOT)/modules/clang-tsan' $$src $(addprefix $(BOOTSTRAP_ROOT)/modules/clang-tsan/,$(addsuffix .o,$(CAP_CORE_MODULES))) -o "$(BOOTSTRAP_ROOT)/sanitize/tsan-$$name" || exit 1; \
	done
	@for name in $(CAP_CORE_TSAN_TESTS); do \
	  if [ "$$name" = "diagnostic_test" ]; then \
	    "$(BOOTSTRAP_ROOT)/sanitize/tsan-$$name" '$(CAP_CORE_TEST_GOLDEN)'; \
	  else \
	    "$(BOOTSTRAP_ROOT)/sanitize/tsan-$$name"; \
	  fi; \
	done
	@printf '%s\n' "sanitize: ASan+UBSan+LeakSanitizer (all $(words $(CAP_CORE_TESTS)) suites) and TSan passed." "sanitize: TSan scope: $(CAP_CORE_TSAN_TESTS); digest_test and primitives_test not run (single-threaded); process_test not run (uninstrumented children)." 'sanitize: MSan not run (no fully instrumented dependencies).'

# cap-toolchain sanitizer job (ADR-0028 milestone exit gate: "sanitizer
# jobs where supported"). The cap-toolchain lifecycle modules import a
# cap-core subset, so the job precompiles the transitive closure (6
# cap-core + 6 cap-toolchain modules) in TOPOLOGICAL order — each module's
# imports are precompiled before it — then builds+runs the six pure-logic
# suites under ASan+UBSan+LSan. TSan is NOT run: the cap-toolchain stack is
# single-threaded (no threads/async/mutex — verified by grep), so there are
# no concurrent paths to race-check. store/capabilities spawn uninstrumented
# subprocesses (tar/zstd/compiler); ASan instruments the parent only, which
# is the supported configuration (cf. the cap-core process_test TSan note).
CAP_TC_SAN_MODULES := \
  cap.core.diagnostic:projects/cap-core/diagnostic.cppm \
  cap.core.stop_token:projects/cap-core/stop_token.cppm \
  cap.core.sync:projects/cap-core/sync.cppm \
  cap.toolchain.ed25519:projects/cap-toolchain/ed25519.cppm \
  cap.core.digest:projects/cap-core/digest.cppm \
  cap.core.filesystem:projects/cap-core/filesystem.cppm \
  cap.toolchain.bundle:projects/cap-toolchain/bundle.cppm \
  cap.core.process:projects/cap-core/process.cppm \
  cap.toolchain.catalog:projects/cap-toolchain/catalog.cppm \
  cap.toolchain.archive:projects/cap-toolchain/archive.cppm \
  cap.toolchain.capabilities:projects/cap-toolchain/capabilities.cppm \
  cap.toolchain.store:projects/cap-toolchain/store.cppm

CAP_TC_SAN_SUITES := ed25519 bundle catalog archive store capabilities

sanitize-toolchain: prerequisites
	@command -v $(CLANG) >/dev/null || { echo 'ERROR: pinned clang not found at $(CLANG)' >&2; exit 1; }
	@mkdir -p '$(BOOTSTRAP_ROOT)/sanitize' '$(BOOTSTRAP_ROOT)/modules/clang-tc-asan'
	@for pair in $(CAP_TC_SAN_MODULES); do \
	  name=$${pair%%:*}; src=$${pair##*:}; \
	  $(CLANG) -std=c++26 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -fprebuilt-module-path='$(BOOTSTRAP_ROOT)/modules/clang-tc-asan' --precompile $$src -o '$(BOOTSTRAP_ROOT)/modules/clang-tc-asan/'$$name.pcm || exit 1; \
	  $(CLANG) -std=c++26 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -fprebuilt-module-path='$(BOOTSTRAP_ROOT)/modules/clang-tc-asan' -c '$(BOOTSTRAP_ROOT)/modules/clang-tc-asan/'$$name.pcm -o '$(BOOTSTRAP_ROOT)/modules/clang-tc-asan/'$$name.o || exit 1; \
	done
	@tc_obj=''; for pair in $(CAP_TC_SAN_MODULES); do name=$${pair%%:*}; tc_obj="$$tc_obj $(BOOTSTRAP_ROOT)/modules/clang-tc-asan/$$name.o"; done; \
	for suite in $(CAP_TC_SAN_SUITES); do \
	  $(CLANG) -std=c++26 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -fprebuilt-module-path='$(BOOTSTRAP_ROOT)/modules/clang-tc-asan' 'projects/cap-toolchain/tests/'$$suite'_test.cpp' $$tc_obj -o "$(BOOTSTRAP_ROOT)/sanitize/asan-tc-$$suite" || exit 1; \
	done
	@tar_tool=$$(command -v tar); zstd_tool=$$(command -v zstd); \
	"$(BOOTSTRAP_ROOT)/sanitize/asan-tc-ed25519"; \
	"$(BOOTSTRAP_ROOT)/sanitize/asan-tc-bundle"; \
	"$(BOOTSTRAP_ROOT)/sanitize/asan-tc-catalog"; \
	"$(BOOTSTRAP_ROOT)/sanitize/asan-tc-archive"; \
	"$(BOOTSTRAP_ROOT)/sanitize/asan-tc-store" "$$tar_tool" "$$zstd_tool"; \
	"$(BOOTSTRAP_ROOT)/sanitize/asan-tc-capabilities" '$(CXX)' '$(CLANG)'
	@printf '%s\n' "sanitize-toolchain: ASan+UBSan+LeakSanitizer passed for $(words $(CAP_TC_SAN_SUITES)) cap-toolchain suites (ed25519, bundle, catalog, archive, store, capabilities)." "sanitize-toolchain: TSan not run — the cap-toolchain lifecycle is single-threaded (no threads/async/mutex)." "sanitize-toolchain: store/capabilities spawn uninstrumented subprocesses (tar/zstd/compiler); ASan instruments the parent only."

# Module coverage: instrumented -fprofile-arcs build, gcovr report,
# no-regression baseline gate (projects/cap-core/COVERAGE-WAIVER.md).
# gcovr replaces lcov (see the GCOVR comment above); the run loop covers
# every CAP_CORE_TESTS suite dynamically.
core-coverage: prerequisites
	@test -x '$(GCOVR)' || { echo 'ERROR: gcovr not found at $(GCOVR); create the pinned venv install (see GCOVR comment)' >&2; exit 1; }
	@rm -rf '$(BOOTSTRAP_ROOT)/coverage'
	@mkdir -p '$(BOOTSTRAP_ROOT)/coverage'
	@for module in $(CAP_CORE_MODULES); do \
	  (cd '$(BOOTSTRAP_ROOT)/coverage' && $(CXX) -std=c++26 -O1 -fprofile-arcs -ftest-coverage -fmodules -x c++ -c '$(CURDIR)/projects/cap-core/'$$module.cppm -o $$module.o) || exit 1; \
	done
	@for src in $(CAP_CORE_TESTS); do \
	  name=$${src##*/}; name=$${name%.cpp}; \
	  (cd '$(BOOTSTRAP_ROOT)/coverage' && $(CXX) -std=c++26 -O1 -fprofile-arcs -ftest-coverage -fmodules -I'$(CURDIR)/projects/cap-core/include' -I'$(CURDIR)/projects/cap-core/tests' -c '$(CURDIR)/'$$src -o $$name.o) || exit 1; \
	done
	@for obj in '$(BOOTSTRAP_ROOT)/coverage'/*.o; do \
	  name=$${obj##*/}; name=$${name%.o}; \
	  if test -f "projects/cap-core/tests/$$name.cpp"; then \
	    $(CXX) -O1 -fprofile-arcs $$obj $(addprefix $(BOOTSTRAP_ROOT)/coverage/,$(addsuffix .o,$(CAP_CORE_MODULES))) -o "$(BOOTSTRAP_ROOT)/coverage/cov-$$name" || exit 1; \
	  fi; \
	done
	@for name in $(notdir $(patsubst %.cpp,%,$(CAP_CORE_TESTS))); do \
	  if [ "$$name" = "diagnostic_test" ]; then \
	    "$(BOOTSTRAP_ROOT)/coverage/cov-$$name" '$(CAP_CORE_TEST_GOLDEN)'; \
	  else \
	    "$(BOOTSTRAP_ROOT)/coverage/cov-$$name"; \
	  fi; \
	done
	@$(GCOVR) '$(BOOTSTRAP_ROOT)/coverage' --filter 'projects/cap-core/[^/]*\.cppm' --gcov-executable '$(GCovTool)' --txt --print-summary --html-details '$(BOOTSTRAP_ROOT)/coverage/html.html' > '$(BOOTSTRAP_ROOT)/coverage/summary.txt'
	@cat '$(BOOTSTRAP_ROOT)/coverage/summary.txt'
	@awk -F'[:%]' '/^lines:/ {gsub(/[^0-9.]/,"",$$2); l=$$2} /^branches:/ {gsub(/[^0-9.]/,"",$$2); b=$$2} END { printf "coverage gate: lines=%s%% branches=%s%% (baseline >=%s%% / >=%s%%)\n", l, b, MINL, MINB; exit !(l+0 >= MINL+0 && b+0 >= MINB+0) }' MINL='$(CAP_COV_BASELINE_LINE)' MINB='$(CAP_COV_BASELINE_BRANCH)' '$(BOOTSTRAP_ROOT)/coverage/summary.txt' \
	  || { echo 'ERROR: cap-core coverage regressed below the recorded baseline; see projects/cap-core/COVERAGE-WAIVER.md' >&2; exit 1; }
	@awk 'BEGIN { found = 0 } /cap-core\/digest\.cppm/ { found = 1; v = $$4; gsub(/[^0-9.]/, "", v); if (v + 0 < 95) { printf "digest coverage %s%% below the 95%% critical-algorithm threshold\n", v > "/dev/stderr"; bad = 1 } } END { if (!found) { print "digest.cppm missing from the coverage report" > "/dev/stderr"; bad = 1 } exit bad }' '$(BOOTSTRAP_ROOT)/coverage/summary.txt' \
	  || { echo 'ERROR: digest critical-algorithm coverage gate failed' >&2; exit 1; }
	@echo 'core-coverage: report at .bootstrap/coverage/html.html'

# Coverage corpus (G5 gate measurement): a full instrumented build where
# every test binary runs under its OWN GCOV_PREFIX ($COV_ROOT/<bin>), so
# libgcov cannot drop per-binary contributions when one module object is
# linked into many binaries — the shared-.gcda merge failure that made the
# run4 baseline undercount multi-binary modules (proved: action_key_test
# covers cap-build/action_key line 208 in isolation; the shared corpus
# lost it). cov-sync-gcno.sh then places each .gcno beside its .gcda
# copies; measure with:
#   .bootstrap/venv/bin/gcovr ... or tools/checks/coverage-table.py --gcda-root $(COV_ROOT)
COV_ROOT ?= $(BOOTSTRAP_ROOT)/cov
coverage-corpus: prerequisites
	@test -x '$(GCOVR)' || { echo 'ERROR: gcovr not found at $(GCOVR); create the pinned venv install (see GCOVR comment)' >&2; exit 1; }
	@rm -rf '$(COV_ROOT)' && mkdir -p '$(COV_ROOT)'
	@printf '#!/bin/sh\nexec $(CXX) "$$@" --coverage\n' > '$(BOOTSTRAP_ROOT)/coverage-cxx.sh'; chmod +x '$(BOOTSTRAP_ROOT)/coverage-cxx.sh'
	@$(MAKE) --no-print-directory CC='$(CC)' CXX='$(BOOTSTRAP_ROOT)/coverage-cxx.sh' TEST_RUN='$(CURDIR)/tools/checks/cov-run.sh' COV_ROOT='$(COV_ROOT)' test
	@sh tools/checks/cov-sync-gcno.sh '$(COV_ROOT)' '$(TEST_MODULES_DIR)' '$(BOOTSTRAP_ROOT)/modules/gcc-normal'
	@printf 'coverage-corpus: per-binary .gcda trees under %s\n' '$(COV_ROOT)'
	@printf 'measure: python3 tools/checks/coverage-table.py --gcda-root %s\n' '$(COV_ROOT)'

# cap-toolchain local coverage check (T06): reports per-module line /
# branch / logic coverage for the managed-toolchain modules against the T06
# bar (85% line / 75% branch; 95% for critical algorithms — ed25519). Reads
# the corpus data produced by `make coverage-corpus`. This is a REPORTING
# target, not a hard gate: the current branch-coverage remainders are
# classified with a waiver proposal in docs/COVERAGE-PROPOSALS.md pending
# the owner decision, so flipping this to a failing gate (or the 95/95
# release --gate) is a separate, owner-controlled step.
COV_TC_MODULES := \
  projects/cap-toolchain/ed25519.cppm projects/cap-toolchain/bundle.cppm \
  projects/cap-toolchain/catalog.cppm projects/cap-toolchain/archive.cppm \
  projects/cap-toolchain/store.cppm projects/cap-toolchain/provision.cppm \
  projects/cap-toolchain/capabilities.cppm projects/cap-toolchain/anchor.cppm \
  projects/cap-toolchain/host.cppm

coverage-toolchain: prerequisites
	@test -d '$(COV_ROOT)' || { echo 'ERROR: no coverage corpus; run make coverage-corpus first' >&2; exit 1; }
	@printf 'coverage-toolchain: T06 bar = 85%% line / 75%% branch; 95%% critical (ed25519). Gap classification + waiver proposal: docs/COVERAGE-PROPOSALS.md (pending owner).\n'
	@python3 tools/checks/coverage-table.py --gcda-root '$(COV_ROOT)' $(COV_TC_MODULES)

# Stage-0 bootstrap: the pinned compiler builds the driver, which compiles
# and verifies the stage-1 executable against the installed Boost.
# M0 exit criterion: stage-1 executable produced without an external build
# system. Stage-2 self-hosting is a later milestone (self-host target).
bootstrap: boost-build
	@sh bootstrap/boost-install.sh verify '$(BOOTSTRAP_ROOT)' '$(BOOST_PREFIX)' '$(BOOST_VERSION)' '$(BOOST_COMMIT)'
	@test -f '$(CAP_BOOTSTRAP_SRC)' || { echo 'ERROR: $(CAP_BOOTSTRAP_SRC) missing' >&2; exit 1; }
	@mkdir -p '$(BOOTSTRAP_ROOT)/bin' '$(BOOTSTRAP_ROOT)/modules/bootstrap'
	@cd '$(BOOTSTRAP_ROOT)/modules/bootstrap' && $(CXX) -std=c++26 -O2 -Wall -Wextra -fmodules -x c++ -c '$(CURDIR)/projects/cap-core/diagnostic.cppm' -o diagnostic.o
	@cd '$(BOOTSTRAP_ROOT)/modules/bootstrap' && $(CXX) -std=c++26 -O2 -Wall -Wextra -fmodules -x c++ -c '$(CURDIR)/projects/cap-core/filesystem.cppm' -o filesystem.o
	@cd '$(BOOTSTRAP_ROOT)/modules/bootstrap' && $(CXX) -std=c++26 -O2 -Wall -Wextra -fmodules -x c++ -c '$(CURDIR)/projects/cap-core/stop_token.cppm' -o stop_token.o
	@cd '$(BOOTSTRAP_ROOT)/modules/bootstrap' && $(CXX) -std=c++26 -O2 -Wall -Wextra -fmodules -x c++ -c '$(CURDIR)/projects/cap-core/sync.cppm' -o sync.o
	@cd '$(BOOTSTRAP_ROOT)/modules/bootstrap' && $(CXX) -std=c++26 -O2 -Wall -Wextra -fmodules -x c++ -c '$(CURDIR)/projects/cap-core/process.cppm' -o process.o
	@cd '$(BOOTSTRAP_ROOT)/modules/bootstrap' && $(CXX) -std=c++26 -O2 -Wall -Wextra -fmodules -x c++ -c '$(CURDIR)/bootstrap/path_io.cppm' -o path_io.cppm.o
	@cd '$(BOOTSTRAP_ROOT)/modules/bootstrap' && $(CXX) -std=c++26 -O2 -Wall -Wextra -fmodules -x c++ -c '$(CURDIR)/bootstrap/path_io.cpp' -o path_io.cpp.o
	@cd '$(BOOTSTRAP_ROOT)/modules/bootstrap' && $(CXX) -std=c++26 -O2 -Wall -Wextra -fmodules -I'$(BOOST_PREFIX)/include' -x c++ -c '$(CURDIR)/bootstrap/stage_status.cppm' -o stage_status.cppm.o
	@cd '$(BOOTSTRAP_ROOT)/modules/bootstrap' && $(CXX) -std=c++26 -O2 -Wall -Wextra -fmodules -I'$(BOOST_PREFIX)/include' -x c++ -c '$(CURDIR)/bootstrap/stage_status.cpp' -o stage_status.cpp.o
	@cd '$(BOOTSTRAP_ROOT)/modules/bootstrap' && $(CXX) -std=c++26 -O2 -Wall -Wextra -fmodules -I'$(BOOST_PREFIX)/include' -I'$(CURDIR)/projects/cap-core/include' '$(abspath $(CAP_BOOTSTRAP_SRC))' diagnostic.o stop_token.o sync.o filesystem.o process.o path_io.cppm.o path_io.cpp.o stage_status.cppm.o stage_status.cpp.o -L'$(BOOST_PREFIX)/lib' -lboost_filesystem -lboost_program_options -lboost_json -o '$(CAP_BOOTSTRAP_BIN)'
	@'$(CAP_BOOTSTRAP_BIN)' --boost-prefix '$(BOOST_PREFIX)' --source-root '$(CURDIR)' --output-dir '$(BOOTSTRAP_ROOT)/bin'
	@test -x '$(BOOTSTRAP_ROOT)/bin/cap-stage1' || { echo 'ERROR: stage-1 executable not produced' >&2; exit 1; }
	@'$(BOOTSTRAP_ROOT)/bin/cap-stage1' --boost-prefix '$(BOOST_PREFIX)'

self-host:
	@echo 'ERROR: self-host stage-2 build and stage comparison are not implemented.' >&2
	@exit 1

# ---------------------------------------------------------------------------
# Local verification runner.
# Owner direction 2026-12-08: GitHub Actions CI is disabled (see
# .github/workflows-disabled/); every check runs locally on the exact
# candidate. See docs/QUALITY.md and docs/GOAL-linux-pm-release.md.
# The pinned toolchain paths are host-specific; override on the command
# line, e.g.:  make CC=/usr/bin/gcc CXX=/usr/bin/g++ test
# ---------------------------------------------------------------------------
# Tool paths passed to tests must be absolute (the toolchain probe rejects
# relative names); resolve through PATH at parse time.
CLANGD ?= $(shell command -v clangd 2>/dev/null)
AR_TOOL ?= $(shell command -v ar 2>/dev/null)
BOOST_INC := $(abspath $(BOOST_PREFIX))/include
BOOST_JSON_LIB := $(abspath $(BOOST_PREFIX))/lib/libboost_json.a
TEST_DIR := $(BOOTSTRAP_ROOT)/test
TEST_MODULES_DIR := $(TEST_DIR)/modules
TEST_BIN := $(TEST_DIR)/bin
# Per-binary execution wrapper for the coverage corpus (coverage-corpus
# target): each test binary runs under its own GCOV_PREFIX so libgcov
# cannot drop per-binary contributions when one module object is linked
# into many binaries (the shared-.gcda merge failure). Empty by default:
# normal make test behaviour is unchanged.
TEST_RUN ?=
WS_FIXTURE := $(CURDIR)/projects/cap-compdb/fixtures/workspace
ACTIONS_FIXTURE := $(CURDIR)/projects/cap-build/tests/fixtures/actions-smoke
DIAMOND_FIXTURE := $(CURDIR)/projects/cap-build/tests/fixtures/link-diamond
NATIVE_BIN_FIXTURE := $(CURDIR)/projects/cap-build/tests/fixtures/native-binary
STANDALONE_FIXTURE := $(CURDIR)/projects/cap-cli/tests/fixtures/native-standalone

# zlib SDK operand for the link-diamond fixtures; leaf_left.c calls
# zlibVersion, so the link needs a real zlib. Override on other hosts.
ZLIB_SDK ?= $(firstword $(wildcard /usr/lib/libz.so /lib/x86_64-linux-gnu/libz.so /usr/lib/x86_64-linux-gnu/libz.so))

# Order matters: GCC requires each module interface to be compiled after
# every module it imports (BMI must exist before the importer compiles).
# Object names are path-flattened (projects/<dir>/<name>.cppm ->
# <dir>__<name>.o) so distinct modules never collide on one object file.
CAP_TEST_MODULES := \
  projects/cap-core/diagnostic.cppm projects/cap-core/clock.cppm \
  projects/cap-core/stop_token.cppm projects/cap-core/digest.cppm \
  projects/cap-core/logger.cppm projects/cap-core/filesystem.cppm \
  projects/cap-core/sync.cppm projects/cap-core/process.cppm \
  projects/cap-cache/local_store.cppm \
  projects/cap-lock/lock_local.cppm projects/cap-resolver/resolver.cppm \
  projects/cap-sources/sources.cppm projects/cap-sources/coordinator.cppm \
  projects/cap-manifest/manifest.cppm \
  projects/cap-manifest/sources.cppm projects/cap-workspace/workspace.cppm \
  projects/cap-workspace/dependencies.cppm projects/cap-lock/project.cppm \
  projects/cap-toolchain/anchor.cppm \
  projects/cap-toolchain/ed25519.cppm \
  projects/cap-toolchain/bundle.cppm projects/cap-toolchain/catalog.cppm \
  projects/cap-toolchain/archive.cppm projects/cap-toolchain/store.cppm \
  projects/cap-toolchain/provision.cppm \
  projects/cap-toolchain/host.cppm \
  projects/cap-toolchain/capabilities.cppm \
  projects/cap-test/test.cppm \
  projects/cap-build/actions.cppm projects/cap-build/action_key.cppm \
  projects/cap-build/modules.cppm \
  projects/cap-build/depfile.cppm projects/cap-build/plan.cppm \
  projects/cap-build/scheduler.cppm projects/cap-build/native_binary.cppm \
  projects/cap-compdb/src/compdb.cppm \
  projects/cap-cli/toolchain_source.cppm \
  projects/cap-cli/build_options.cppm projects/cap-cli/workspace_targets.cppm \
  projects/cap-cli/pipeline.cppm projects/cap-cli/test_command.cppm \
  projects/cap-cli/standalone.cppm projects/cap-cli/install_command.cppm \
  projects/cap-cli/scaffold.cppm projects/cap-cli/toolchain_command.cppm
CAP_TEST_OBJECT_NAMES := \
  $(addsuffix .o,$(subst /,__,$(patsubst projects/%.cppm,%,$(CAP_TEST_MODULES))))
CAP_TEST_OBJECTS := $(addprefix $(TEST_MODULES_DIR)/,$(CAP_TEST_OBJECT_NAMES))

# Compile one test translation unit against the shared module cache (the
# BMI cache is cwd-relative, exactly like core-test) and link it.
define cap_test_build
cd '$(TEST_MODULES_DIR)' && $(CXX) -std=c++26 -Wall -Wextra -Werror -fmodules -isystem '$(BOOST_INC)' '$(CURDIR)/$(1)' $(CAP_TEST_OBJECTS) '$(BOOST_JSON_LIB)' -o '$(TEST_BIN)/$(2)'
endef

test-modules: prerequisites
	@test -f '$(BOOST_STAMP)' && test -f '$(BOOST_JSON_LIB)' || { echo 'ERROR: verified pinned Boost install missing; run make boost-build with the verified BOOST_VERSION/BOOST_COMMIT pin first' >&2; exit 1; }
	@mkdir -p '$(TEST_MODULES_DIR)' '$(TEST_BIN)' '$(TEST_DIR)/scratch'
	@cd '$(TEST_MODULES_DIR)' && for src in $(CAP_TEST_MODULES); do \
	  obj=$$(echo "$$src" | sed -e 's|^projects/||' -e 's|/|__|g' -e 's|\.cppm$$|.o|'); \
	  $(CXX) -std=c++26 -Wall -Wextra -Werror -fmodules '-DCAP_TOOLCHAIN_ANCHOR_HEX="$(CAP_TOOLCHAIN_ANCHOR)"' '-DCAP_TOOLCHAIN_ANCHORS_HEX="$(CAP_TOOLCHAIN_ANCHORS_HEX)"' -isystem '$(BOOST_INC)' -x c++ -c '$(CURDIR)/'$$src -o "$$obj" || exit 1; \
	done
	@echo 'test-modules: built $(words $(CAP_TEST_MODULES)) module interfaces in $(TEST_MODULES_DIR)'

test-core: core-test

test-bootstrap: test-modules bootstrap-probes
	@set -eu; \
	cd '$(TEST_MODULES_DIR)' && $(CXX) -std=c++26 -Wall -Wextra -Werror -fmodules -isystem '$(BOOST_INC)' -x c++ -c '$(CURDIR)/bootstrap/stage_status.cppm' -o stage_status.cppm.o; \
	cd '$(TEST_MODULES_DIR)' && $(CXX) -std=c++26 -Wall -Wextra -Werror -fmodules -isystem '$(BOOST_INC)' -c '$(CURDIR)/bootstrap/stage_status.cpp' -o stage_status.cpp.o; \
	cd '$(TEST_MODULES_DIR)' && $(CXX) -std=c++26 -Wall -Wextra -Werror -fmodules -isystem '$(BOOST_INC)' '$(CURDIR)/projects/cap-bootstrap/tests/stage_status_test.cpp' stage_status.cppm.o stage_status.cpp.o '$(BOOST_JSON_LIB)' -o '$(TEST_BIN)/stage_status_test'; \
	$(TEST_RUN) '$(TEST_BIN)/stage_status_test'; \
	printf 'PASS cap-bootstrap: stage_status_test (module_probe via bootstrap-probes)\n'

test-manifest: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-manifest/tests/manifest_test.cpp,manifest_test); \
	$(TEST_RUN) '$(TEST_BIN)/manifest_test' '$(WS_FIXTURE)'; \
	printf 'PASS cap-manifest: manifest_test\n'; \
	$(call cap_test_build,projects/cap-manifest/tests/sources_test.cpp,sources_test); \
	scratch=$$(mktemp -d '$(TEST_DIR)/scratch/manifest.XXXXXXXX'); \
	$(TEST_RUN) '$(TEST_BIN)/sources_test' "$$scratch" '$(WS_FIXTURE)'; \
	printf 'PASS cap-manifest: sources_test\n'

test-workspace: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-workspace/tests/workspace_test.cpp,workspace_test); \
	root=$$(mktemp -u '$(TEST_DIR)/scratch/ws-root.XXXXXXXX'); \
	$(TEST_RUN) '$(TEST_BIN)/workspace_test' "$$root" '$(WS_FIXTURE)'; \
	printf 'PASS cap-workspace: workspace_test\n'; \
	$(call cap_test_build,projects/cap-workspace/tests/dependencies_test.cpp,dependencies_test); \
	root=$$(mktemp -u '$(TEST_DIR)/scratch/deps-root.XXXXXXXX'); \
	$(TEST_RUN) '$(TEST_BIN)/dependencies_test' "$$root" '$(WS_FIXTURE)'; \
	printf 'PASS cap-workspace: dependencies_test\n'

test-lock: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-lock/tests/lock_local_test.cpp,lock_local_test); \
	$(TEST_RUN) '$(TEST_BIN)/lock_local_test'; \
	printf 'PASS cap-lock: lock_local_test\n'

test-lock-project: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-lock/tests/lock_project_test.cpp,lock_project_test); \
	$(TEST_RUN) '$(TEST_BIN)/lock_project_test' \
	  '$(CURDIR)/projects/cap-compdb/fixtures/workspace'; \
	printf 'PASS cap-lock project: lock_project_test\n'

test-resolver: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-resolver/tests/resolver_test.cpp,resolver_test); \
	$(TEST_RUN) '$(TEST_BIN)/resolver_test'; \
	printf 'PASS cap-resolver: resolver_test\n'

test-sources: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-sources/tests/sources_test.cpp,sources_test); \
	$(TEST_RUN) '$(TEST_BIN)/sources_test'; \
	printf 'PASS cap-sources: sources_test\n'

test-coordinator: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-sources/tests/coordinator_test.cpp,coordinator_test); \
	$(TEST_RUN) '$(TEST_BIN)/coordinator_test'; \
	printf 'PASS cap-sources: coordinator_test\n'

test-cache-local: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-cache/tests/local_store_test.cpp,cache_local_store_test); \
	$(TEST_RUN) '$(TEST_BIN)/cache_local_store_test'; \
	printf 'PASS cap-cache: local_store_test\n'

test-cache-action: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-cache/tests/action_store_test.cpp,cache_action_store_test); \
	$(TEST_RUN) '$(TEST_BIN)/cache_action_store_test'; \
	printf 'PASS cap-cache: action_store_test\n'

test-pipeline: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-cli/tests/pipeline_test.cpp,pipeline_test); \
	$(TEST_RUN) '$(TEST_BIN)/pipeline_test'; \
	printf 'PASS cap-cli: pipeline_test\n'

test-cap-test: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-test/tests/runner_test.cpp,cap_test_runner_test); \
	$(TEST_RUN) '$(TEST_BIN)/cap_test_runner_test' '$(CXX)'; \
	printf 'PASS cap-test: runner_test\n'

test-depfile: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-build/tests/depfile_test.cpp,depfile_test); \
	$(TEST_RUN) '$(TEST_BIN)/depfile_test' '$(CXX)'; \
	printf 'PASS cap-build: depfile_test\n'

test-plan: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-build/tests/plan_test.cpp,plan_test); \
	$(TEST_RUN) '$(TEST_BIN)/plan_test'; \
	printf 'PASS cap-build: plan_test\n'

test-scheduler: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-build/tests/scheduler_test.cpp,scheduler_test); \
	$(TEST_RUN) '$(TEST_BIN)/scheduler_test'; \
	printf 'PASS cap-build: scheduler_test\n'

test-fixture1: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-cli/tests/fixture1_test.cpp,fixture1_test); \
	$(TEST_RUN) '$(TEST_BIN)/fixture1_test'; \
	printf 'PASS cap-cli: fixture1_test\n'

test-toolchain: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-toolchain/tests/ed25519_test.cpp,ed25519_test); \
	$(TEST_RUN) '$(TEST_BIN)/ed25519_test'; \
	printf 'PASS cap-toolchain: ed25519_test\n'; \
	$(call cap_test_build,projects/cap-toolchain/tests/bundle_test.cpp,bundle_test); \
	$(TEST_RUN) '$(TEST_BIN)/bundle_test'; \
	printf 'PASS cap-toolchain: bundle_test\n'; \
	$(call cap_test_build,projects/cap-toolchain/tests/catalog_test.cpp,catalog_test); \
	$(TEST_RUN) '$(TEST_BIN)/catalog_test'; \
	printf 'PASS cap-toolchain: catalog_test\n'; \
	$(call cap_test_build,projects/cap-toolchain/tests/archive_test.cpp,archive_test); \
	$(TEST_RUN) '$(TEST_BIN)/archive_test'; \
	printf 'PASS cap-toolchain: archive_test\n'; \
	$(call cap_test_build,projects/cap-toolchain/tests/store_test.cpp,store_test); \
	$(TEST_RUN) '$(TEST_BIN)/store_test' "$$(command -v tar)" "$$(command -v zstd)"; \
	printf 'PASS cap-toolchain: store_test\n'; \
	$(call cap_test_build,projects/cap-toolchain/tests/capabilities_test.cpp,capabilities_test); \
	$(TEST_RUN) '$(TEST_BIN)/capabilities_test' '$(CXX)' '$(CLANG)'; \
	printf 'PASS cap-toolchain: capabilities_test\n'; \
	$(call cap_test_build,projects/cap-toolchain/tests/host_test.cpp,host_test); \
	$(TEST_RUN) '$(TEST_BIN)/host_test' '$(CC)' '$(CXX)' '$(AR_TOOL)'; \
	printf 'PASS cap-toolchain: host_test\n'; \
	$(call cap_test_build,projects/cap-toolchain/tests/system_libraries_test.cpp,system_libraries_test); \
	out=$$(mktemp -u '$(TEST_DIR)/scratch/syslib-out.XXXXXXXX'); \
	$(TEST_RUN) '$(TEST_BIN)/system_libraries_test' '$(CC)' '$(CXX)' '$(AR_TOOL)' "$$out"; \
	printf 'PASS cap-toolchain: system_libraries_test\n'

# M0 pipeline driver (dev harness for the cap-toolchain lifecycle): links
# the cap-toolchain M0 modules with static libstdc++/libgcc so it runs on
# qualified target distros (Debian 13 class) without a host toolchain.
toolchain-m0-driver: test-modules
	@mkdir -p '$(BOOTSTRAP_ROOT)/bin'
	@cd '$(TEST_MODULES_DIR)' && $(CXX) -std=c++26 -O2 -Wall -Wextra -Werror -fmodules -static-libstdc++ -static-libgcc -isystem '$(BOOST_INC)' '$(CURDIR)/tools/toolchain/m0-driver.cpp' $(CAP_TEST_OBJECTS) '$(BOOST_JSON_LIB)' -o '$(BOOTSTRAP_ROOT)/bin/m0-driver'
	@printf 'm0-driver: %s/bin/m0-driver\n' '$(BOOTSTRAP_ROOT)'

# --- Toolchain bundle pipeline (tools/toolchain; humans: docs/TOOLCHAIN-BUILDS.md) ---
# Dev signing keypair + anchor (generated on first use — DEV ONLY per
# ADR-0028; production keys move to CI secrets before the first public
# release). The archive dirs are what `cap toolchain install`, the M0 driver
# and the toolchain-server upload consume.
TOOLCHAIN_KEYS := $(BOOTSTRAP_ROOT)/toolchain-keys
TOOLCHAIN_JOBS ?= $(shell nproc)

toolchain-m0-bundle: ## synthetic bundle — proves the pack+sign pipeline end to end (seconds, no source build)
	sh '$(CURDIR)/tools/toolchain/make-m0-bundle.sh' --keys $(TOOLCHAIN_KEYS) --out '$(BOOTSTRAP_ROOT)/toolchain-archive-m0'
	@printf 'toolchain-m0-bundle: %s/toolchain-archive-m0\n' '$(BOOTSTRAP_ROOT)'

toolchain-gcc-bundle: ## REAL Linux GCC bundle: upstream source build in a debian:13 container (HOURS; qualified 2026-12-09)
	sh '$(CURDIR)/tools/toolchain/build-gcc-bundle.sh' --keys $(TOOLCHAIN_KEYS) --out '$(BOOTSTRAP_ROOT)/toolchain-archive-gcc' --jobs $(TOOLCHAIN_JOBS)

toolchain-llvm-bundle: ## REAL Linux LLVM/Clang bundle: upstream source build in a debian:13 container (HOURS; first run = qualification)
	sh '$(CURDIR)/tools/toolchain/build-llvm-bundle.sh' --keys $(TOOLCHAIN_KEYS) --out '$(BOOTSTRAP_ROOT)/toolchain-archive-llvm' --jobs $(TOOLCHAIN_JOBS)

test-build: test-modules
	@set -eu; \
	test -n '$(ZLIB_SDK)' && test -f '$(ZLIB_SDK)' || { echo 'ERROR: no zlib SDK found for the link-diamond fixtures; set ZLIB_SDK' >&2; exit 1; }; \
	test -n '$(AR_TOOL)' && test -x '$(AR_TOOL)' || { echo 'ERROR: archiver not found; set AR_TOOL to an absolute path' >&2; exit 1; }; \
	test -n '$(CLANGD)' && test -x '$(CLANGD)' || { echo 'ERROR: clangd not found; set CLANGD to an absolute path' >&2; exit 1; }; \
	s='$(TEST_DIR)/scratch'; \
	$(call cap_test_build,projects/cap-build/tests/actions_test.cpp,actions_test); \
	$(TEST_RUN) '$(TEST_BIN)/actions_test'; printf 'PASS cap-build: actions_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/link_inputs_test.cpp,link_inputs_test); \
	$(TEST_RUN) '$(TEST_BIN)/link_inputs_test'; printf 'PASS cap-build: link_inputs_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/modules_test.cpp,modules_test); \
	$(TEST_RUN) '$(TEST_BIN)/modules_test'; printf 'PASS cap-build: modules_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/native_archive_test.cpp,native_archive_test); \
	$(TEST_RUN) '$(TEST_BIN)/native_archive_test'; printf 'PASS cap-build: native_archive_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/native_binary_test.cpp,native_binary_test); \
	$(TEST_RUN) '$(TEST_BIN)/native_binary_test'; printf 'PASS cap-build: native_binary_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/actions_smoke_test.cpp,actions_smoke_test); \
	$(TEST_RUN) '$(TEST_BIN)/actions_smoke_test' '$(CXX)' '$(CC)' '$(AR_TOOL)' '$(ACTIONS_FIXTURE)'; \
	printf 'PASS cap-build: actions_smoke_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/link_diamond_test.cpp,link_diamond_test); \
	$(TEST_RUN) '$(TEST_BIN)/link_diamond_test' '$(CC)' '$(AR_TOOL)' '$(DIAMOND_FIXTURE)' '$(ZLIB_SDK)'; \
	printf 'PASS cap-build: link_diamond_test\n'; \
	scan=$$(mktemp -d "$$s/scan.XXXXXXXX"); \
	(cd "$$scan" && $(CXX) -std=c++26 -fmodules -x c++ -c '$(WS_FIXTURE)/lib/src/fixture.cpp' -o provider.o); \
	(cd "$$scan" && $(CXX) -std=c++26 -fmodules -x c++ -M -MF /dev/null -fdeps-format=p1689r5 -fdeps-target="$$scan/provider.o" -fdeps-file="$$scan/provider.json" '$(WS_FIXTURE)/lib/src/fixture.cpp'); \
	(cd "$$scan" && $(CXX) -std=c++26 -fmodules -M -MF /dev/null -fdeps-format=p1689r5 -fdeps-target="$$scan/second.o" -fdeps-file="$$scan/importer.json" '$(WS_FIXTURE)/app/src space/second.cpp'); \
	$(call cap_test_build,projects/cap-build/tests/modules_gcc_smoke_test.cpp,modules_gcc_smoke_test); \
	$(TEST_RUN) '$(TEST_BIN)/modules_gcc_smoke_test' "$$scan/provider.json" "$$scan/provider.o" "$$scan/importer.json" "$$scan/second.o"; \
	printf 'PASS cap-build: modules_gcc_smoke_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/module_mapper_gcc_smoke_test.cpp,module_mapper_gcc_smoke_test); \
	scratch=$$(mktemp -u "$$s/mapper.XXXXXXXX"); \
	$(TEST_RUN) '$(TEST_BIN)/module_mapper_gcc_smoke_test' '$(CXX)' '$(CLANGD)' '$(WS_FIXTURE)' "$$scratch"; \
	printf 'PASS cap-build: module_mapper_gcc_smoke_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/native_archive_gcc_smoke_test.cpp,native_archive_gcc_smoke_test); \
	dir=$$(mktemp -u "$$s/archive.XXXXXXXX"); \
	$(TEST_RUN) '$(TEST_BIN)/native_archive_gcc_smoke_test' '$(CC)' '$(CXX)' '$(AR_TOOL)' "$$dir" '$(STANDALONE_FIXTURE)'; \
	printf 'PASS cap-build: native_archive_gcc_smoke_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/native_binary_gcc_smoke_test.cpp,native_binary_gcc_smoke_test); \
	dir=$$(mktemp -u "$$s/native-bin.XXXXXXXX"); \
	$(TEST_RUN) '$(TEST_BIN)/native_binary_gcc_smoke_test' '$(CC)' '$(CXX)' "$$dir" '$(NATIVE_BIN_FIXTURE)'; \
	printf 'PASS cap-build: native_binary_gcc_smoke_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/native_binary_link_gcc_smoke_test.cpp,native_binary_link_gcc_smoke_test); \
	scratch=$$(mktemp -d "$$s/link.XXXXXXXX"); \
	$(TEST_RUN) '$(TEST_BIN)/native_binary_link_gcc_smoke_test' '$(CC)' '$(CXX)' '$(AR_TOOL)' '$(DIAMOND_FIXTURE)' '$(ZLIB_SDK)' "$$scratch"; \
	printf 'PASS cap-build: native_binary_link_gcc_smoke_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/native_workspace_modules_gcc_smoke_test.cpp,native_workspace_modules_gcc_smoke_test); \
	scratch=$$(mktemp -u "$$s/wsms.XXXXXXXX"); \
	$(TEST_RUN) '$(TEST_BIN)/native_workspace_modules_gcc_smoke_test' '$(CC)' '$(CXX)' '$(AR_TOOL)' '$(CLANGD)' '$(WS_FIXTURE)' "$$scratch"; \
	printf 'PASS cap-build: native_workspace_modules_gcc_smoke_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/scheduled_native_test.cpp,scheduled_native_test); \
	sched=$$(mktemp -d "$$s/sched.XXXXXXXX"); \
	$(TEST_RUN) '$(TEST_BIN)/scheduled_native_test' '$(CXX)' '$(AR_TOOL)' "$$sched"; \
	printf 'PASS cap-build: scheduled_native_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/action_key_test.cpp,action_key_test); \
	$(TEST_RUN) '$(TEST_BIN)/action_key_test'; \
	printf 'PASS cap-build: action_key_test\n'; \
	$(call cap_test_build,projects/cap-build/tests/action_cache_test.cpp,action_cache_test); \
	cache=$$(mktemp -d "$$s/acache.XXXXXXXX"); \
	$(TEST_RUN) '$(TEST_BIN)/action_cache_test' '$(CXX)' "$$cache"; \
	printf 'PASS cap-build: action_cache_test\n'

test-cli: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-cli/tests/build_options_test.cpp,build_options_test); \
	root=$$(mktemp -u '$(TEST_DIR)/scratch/bo-root.XXXXXXXX'); \
	$(TEST_RUN) '$(TEST_BIN)/build_options_test' '$(WS_FIXTURE)' "$$root"; \
	printf 'PASS cap-cli: build_options_test\n'; \
	$(call cap_test_build,projects/cap-cli/tests/standalone_test.cpp,standalone_test); \
	$(TEST_RUN) '$(TEST_BIN)/standalone_test' '$(CC)' '$(CXX)' '$(AR_TOOL)'; \
	printf 'PASS cap-cli: standalone_test\n'; \
	$(call cap_test_build,projects/cap-cli/tests/install_test.cpp,install_test); \
	$(TEST_RUN) '$(TEST_BIN)/install_test' '$(CC)' '$(CXX)' '$(AR_TOOL)'; \
	printf 'PASS cap-cli: install_test\n'; \
	$(call cap_test_build,projects/cap-cli/tests/test_command_test.cpp,test_command_test); \
	$(TEST_RUN) '$(TEST_BIN)/test_command_test' '$(CXX)'; \
	printf 'PASS cap-cli: test_command_test\n'; \
	$(call cap_test_build,projects/cap-cli/tests/scaffold_test.cpp,scaffold_test); \
	$(TEST_RUN) '$(TEST_BIN)/scaffold_test'; \
	printf 'PASS cap-cli: scaffold_test\n'; \
	$(call cap_test_build,projects/cap-cli/tests/toolchain_command_test.cpp,toolchain_command_test); \
	$(TEST_RUN) '$(TEST_BIN)/toolchain_command_test' "$$(command -v openssl)" "$$(command -v tar)" "$$(command -v zstd)"; \
	printf 'PASS cap-cli: toolchain_command_test\n'; \
	$(call cap_test_build,projects/cap-cli/tests/toolchain_source_test.cpp,toolchain_source_test); \
	$(TEST_RUN) '$(TEST_BIN)/toolchain_source_test'; \
	printf 'PASS cap-cli: toolchain_source_test\n'; \
	$(call cap_test_build,projects/cap-cli/tests/workspace_targets_test.cpp,workspace_targets_test); \
	$(TEST_RUN) '$(TEST_BIN)/workspace_targets_test' '$(WS_FIXTURE)'; \
	printf 'PASS cap-cli: workspace_targets_test\n'

# Fixture 7 stress fixture (CONTRACTS.md "Frozen G4 slice — stress
# fixture"): the generated >=50-member graph, cancellation and recovery
# on the normal (uninstrumented) module set.
test-stress: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-cli/tests/stress_test.cpp,stress_test); \
	$(TEST_RUN) '$(TEST_BIN)/stress_test' '$(CC)' '$(CXX)' '$(AR_TOOL)'; \
	printf 'PASS cap-cli: stress_test\n'

# The same fixture under TSan. The whole module set is recompiled with
# -fsanitize=thread into a SEPARATE directory (the stale-BMI rule:
# instrumented builds never share the module cache); the test TU keeps
# its includes before its imports (probe-verified TSan requirement).
TSAN_MODULES_DIR := $(TEST_DIR)/tsan-modules
test-stress-tsan: prerequisites
	@test -f '$(BOOST_STAMP)' && test -f '$(BOOST_JSON_LIB)' || { echo 'ERROR: verified pinned Boost install missing; run make boost-build with the verified BOOST_VERSION/BOOST_COMMIT pin first' >&2; exit 1; }
	@mkdir -p '$(TSAN_MODULES_DIR)' '$(TEST_BIN)'
	@cd '$(TSAN_MODULES_DIR)' && for src in $(CAP_TEST_MODULES); do \
	  obj=$$(echo "$$src" | sed -e 's|^projects/||' -e 's|/|__|g' -e 's|\.cppm$$|.o|'); \
	  $(CXX) -std=c++26 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -fmodules -isystem '$(BOOST_INC)' -x c++ -c '$(CURDIR)/'$$src -o "$$obj" || exit 1; \
	done
	@cd '$(TSAN_MODULES_DIR)' && $(CXX) -std=c++26 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -fmodules -isystem '$(BOOST_INC)' '$(CURDIR)/projects/cap-cli/tests/stress_test.cpp' $(CAP_TEST_OBJECT_NAMES) '$(BOOST_JSON_LIB)' -o '$(TEST_BIN)/stress_test_tsan'
	@'$(TEST_BIN)/stress_test_tsan' '$(CC)' '$(CXX)' '$(AR_TOOL)'
	@printf 'PASS cap-cli: stress_test_tsan (no TSan reports)\n'

test-compdb: test-modules
	@set -eu; \
	$(call cap_test_build,projects/cap-compdb/tests/export_test.cpp,export_test); \
	$(TEST_RUN) '$(TEST_BIN)/export_test'; \
	printf 'PASS cap-compdb: export_test\n'; \
	$(call cap_test_build,projects/cap-compdb/tests/publication_test.cpp,publication_test); \
	empty=$$(mktemp -d '$(TEST_DIR)/scratch/pub.XXXXXXXX'); \
	$(TEST_RUN) '$(TEST_BIN)/publication_test' "$$empty"; \
	printf 'PASS cap-compdb: publication_test\n'; \
	$(call cap_test_build,projects/cap-compdb/tests/planned_fixture_test.cpp,planned_fixture_test); \
	CAP_TEST_CXX='$(CXX)' CAP_TEST_CLANGD='$(CLANGD)' $(TEST_RUN) python3 '$(CURDIR)/projects/cap-compdb/tests/planned_fixture_test.py' '$(TEST_BIN)/planned_fixture_test'; \
	printf 'PASS cap-compdb: planned_fixture_test (generator + compile + clangd check)\n'; \
	CAP_TEST_CXX='$(CXX)' CAP_TEST_AR='$(AR_TOOL)' python3 '$(CURDIR)/projects/cap-compdb/fixtures/fixture_test.py'; \
	printf 'PASS cap-compdb: reference fixture harness\n'

test: test-core test-bootstrap test-manifest test-workspace test-toolchain test-lock test-lock-project test-resolver test-sources test-coordinator test-cache-local test-cache-action test-pipeline test-fixture1 test-cap-test test-build test-depfile test-plan test-scheduler test-cli test-compdb test-stress
	@printf 'test: all local suites passed\n'

check: test test-stress-tsan
	@sh tools/checks/no-blocking-sync.sh
	@printf 'check: local tests complete. Sanitizer jobs: cap-core (make sanitize) and the cap-toolchain pure-logic suites (make sanitize-toolchain); coverage jobs still cover cap-core only (make core-coverage) — whole-module coverage extension is pending under GOAL-linux-pm-release.md G1+.\n'

bench: bench-core bench-parser bench-scheduler bench-toolchain

bench-core: prerequisites
	@set -eu; \
	dir='$(BOOTSTRAP_ROOT)/bench/core'; mkdir -p "$$dir/modules" "$$dir/bin"; \
	cd "$$dir/modules" && for module in diagnostic stop_token sync digest process; do \
	  $(CXX) -std=c++26 -O2 -Wall -Wextra -Werror -fmodules -x c++ -c '$(CURDIR)/projects/cap-core/'$$module.cppm -o $$module.o || exit 1; \
	done; \
	$(CXX) -std=c++26 -O2 -Wall -Wextra -Werror -fmodules '$(CURDIR)/projects/cap-core/benchmarks/core_bench.cpp' diagnostic.o stop_token.o sync.o digest.o process.o -o "$$dir/bin/core_bench"; \
	"$$dir/bin/core_bench"

# cap-toolchain hot-path benchmark (T08). The module closure spans
# cap-core + cap-toolchain, so it is listed as name:src pairs in
# TOPOLOGICAL order (each module's imports compile before it; GCC writes
# BMIs to gcm.cache/ in the cwd). -O2 without -pg for clean timing;
# profile-toolchain does the separate -pg build.
CAP_TC_BENCH_MODULES := \
  diagnostic:projects/cap-core/diagnostic.cppm \
  stop_token:projects/cap-core/stop_token.cppm \
  sync:projects/cap-core/sync.cppm \
  ed25519:projects/cap-toolchain/ed25519.cppm \
  digest:projects/cap-core/digest.cppm \
  filesystem:projects/cap-core/filesystem.cppm \
  bundle:projects/cap-toolchain/bundle.cppm \
  process:projects/cap-core/process.cppm \
  capabilities:projects/cap-toolchain/capabilities.cppm \
  store:projects/cap-toolchain/store.cppm

bench-toolchain: prerequisites
	@set -eu; \
	dir='$(BOOTSTRAP_ROOT)/bench/toolchain'; mkdir -p "$$dir/modules" "$$dir/bin"; \
	cd "$$dir/modules" && for pair in $(CAP_TC_BENCH_MODULES); do \
	  name=$${pair%%:*}; src=$${pair##*:}; \
	  $(CXX) -std=c++26 -O2 -Wall -Wextra -Werror -fmodules -x c++ -c '$(CURDIR)/'$$src -o $$name.o || exit 1; \
	done; \
	objs=''; for pair in $(CAP_TC_BENCH_MODULES); do objs="$$objs $${pair%%:*}.o"; done; \
	$(CXX) -std=c++26 -O2 -Wall -Wextra -Werror -fmodules '$(CURDIR)/projects/cap-toolchain/benchmarks/toolchain_bench.cpp' $$objs -o "$$dir/bin/toolchain_bench"; \
	"$$dir/bin/toolchain_bench" '$(CXX)' "$$(command -v tar)" "$$(command -v zstd)"

bench-parser: prerequisites
	@set -eu; \
	dir='$(BOOTSTRAP_ROOT)/bench/parser'; mkdir -p "$$dir/modules" "$$dir/bin" "$$dir/run"; \
	cd "$$dir/modules" && for module in diagnostic; do \
	  $(CXX) -std=c++26 -O2 -pg -Wall -Wextra -Werror -fmodules -x c++ -c '$(CURDIR)/projects/cap-core/'$$module.cppm -o $$module.o || exit 1; \
	done; \
	$(CXX) -std=c++26 -O2 -pg -Wall -Wextra -Werror -fmodules -x c++ -c '$(CURDIR)/projects/cap-manifest/manifest.cppm' -o manifest.o; \
	$(CXX) -std=c++26 -O2 -pg -Wall -Wextra -Werror -fmodules '$(CURDIR)/projects/cap-manifest/benchmarks/parser_bench.cpp' diagnostic.o manifest.o -o "$$dir/bin/parser_bench"; \
	cd "$$dir/run" && "$$dir/bin/parser_bench" '$(WS_FIXTURE)/app/cap.toml'

bench-scheduler: prerequisites
	@set -eu; \
	dir='$(BOOTSTRAP_ROOT)/bench/scheduler'; mkdir -p "$$dir/modules" "$$dir/bin"; \
	cd "$$dir/modules" && for module in diagnostic stop_token; do \
	  $(CXX) -std=c++26 -O2 -Wall -Wextra -Werror -fmodules -x c++ -c '$(CURDIR)/projects/cap-core/'$$module.cppm -o $$module.o || exit 1; \
	done; \
	$(CXX) -std=c++26 -O2 -Wall -Wextra -Werror -fmodules -x c++ -c '$(CURDIR)/projects/cap-build/actions.cppm' -o actions.o; \
	$(CXX) -std=c++26 -O2 -Wall -Wextra -Werror -fmodules -x c++ -c '$(CURDIR)/projects/cap-build/plan.cppm' -o plan.o; \
	$(CXX) -std=c++26 -O2 -Wall -Wextra -Werror -fmodules -x c++ -c '$(CURDIR)/projects/cap-build/scheduler.cppm' -o scheduler.o; \
	$(CXX) -std=c++26 -O2 -Wall -Wextra -Werror -fmodules '$(CURDIR)/projects/cap-build/benchmarks/scheduler_bench.cpp' diagnostic.o stop_token.o actions.o plan.o scheduler.o -o "$$dir/bin/scheduler_bench"; \
	"$$dir/bin/scheduler_bench"

profile: profile-core profile-parser profile-toolchain

profile-core: prerequisites
	@set -eu; \
	dir='$(BOOTSTRAP_ROOT)/profile/core'; mkdir -p "$$dir/modules" "$$dir/bin" "$$dir/run"; \
	cd "$$dir/modules" && for module in diagnostic stop_token sync digest process; do \
	  $(CXX) -std=c++26 -O2 -pg -Wall -Wextra -Werror -fmodules -x c++ -c '$(CURDIR)/projects/cap-core/'$$module.cppm -o $$module.o || exit 1; \
	done; \
	$(CXX) -std=c++26 -O2 -pg -Wall -Wextra -Werror -fmodules '$(CURDIR)/projects/cap-core/benchmarks/core_bench.cpp' diagnostic.o stop_token.o sync.o digest.o process.o -o "$$dir/bin/core_bench"; \
	cd "$$dir/run" && "$$dir/bin/core_bench" && test -s gmon.out && gprof -b "$$dir/bin/core_bench" gmon.out > "$$dir/gprof-core.txt"; \
	printf 'profile: core gprof report at %s/gprof-core.txt\n' "$$dir"

profile-toolchain: prerequisites
	@set -eu; \
	dir='$(BOOTSTRAP_ROOT)/profile/toolchain'; mkdir -p "$$dir/modules" "$$dir/bin" "$$dir/run"; \
	cd "$$dir/modules" && for pair in $(CAP_TC_BENCH_MODULES); do \
	  name=$${pair%%:*}; src=$${pair##*:}; \
	  $(CXX) -std=c++26 -O2 -pg -Wall -Wextra -Werror -fmodules -x c++ -c '$(CURDIR)/'$$src -o $$name.o || exit 1; \
	done; \
	objs=''; for pair in $(CAP_TC_BENCH_MODULES); do objs="$$objs $${pair%%:*}.o"; done; \
	$(CXX) -std=c++26 -O2 -pg -Wall -Wextra -Werror -fmodules '$(CURDIR)/projects/cap-toolchain/benchmarks/toolchain_bench.cpp' $$objs -o "$$dir/bin/toolchain_bench"; \
	cd "$$dir/run" && "$$dir/bin/toolchain_bench" '$(CXX)' "$$(command -v tar)" "$$(command -v zstd)" && test -s gmon.out && gprof -b "$$dir/bin/toolchain_bench" gmon.out > "$$dir/gprof-toolchain.txt"; \
	printf 'profile: toolchain gprof report at %s/gprof-toolchain.txt\n' "$$dir"

profile-parser: bench-parser
	@set -eu; \
	dir='$(BOOTSTRAP_ROOT)/bench/parser'; \
	cd "$$dir/run" && test -s gmon.out && gprof -b "$$dir/bin/parser_bench" gmon.out > "$$dir/gprof-parser.txt"; \
	printf 'profile: parser gprof report at %s/gprof-parser.txt\n' "$$dir"

coverage install: bootstrap
	@echo 'NOT IMPLEMENTED: $@ will delegate to the bootstrapped cap binary.' >&2
	@exit 1

boost-clean:
	@rm -rf '$(BOOST_SRC)' '$(BOOST_PREFIX)' '$(BOOTSTRAP_ROOT)/boost-commit.txt' '$(BOOTSTRAP_ROOT)/boost-version.txt' '$(BOOTSTRAP_ROOT)/boost-submodules.txt'
clean:
	@rm -rf '$(BOOTSTRAP_ROOT)'
