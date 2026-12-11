// cap-toolchain capabilities test: M3 pre-flight probing — the host GCC
// accepts cap's required module/dependency flags; the host clang accepts
// -fmodules but rejects the GCC-specific P1689R5 dependency flags (the
// real-world negative case that motivated the probe); the enforcement
// policy names the missing flags; runner infrastructure failures
// propagate instead of masquerading as capability gaps.
#include <cassert>
#include <cstdio>
#include <expected>
#include <string>

import cap.core.diagnostic;
import cap.core.process;
import cap.toolchain.capabilities;

namespace {

/// A runner whose invocations always fail at the infrastructure level.
struct FailingRunner final : cap::core::IProcessRunner {
  cap::core::Result<cap::core::ProcessResult>
  run(const cap::core::ProcessSpec &) const override {
    cap::core::Diagnostic d;
    d.code = cap::core::ErrorCode::transient_io;
    d.message = "injected runner failure";
    return std::unexpected(d);
  }
};

} // namespace

/// @param[in] argc int — Must equal three.
/// @param[in] argv char** — Program name, absolute C++ compiler, absolute
///        clang++ path.
/// @return int — Zero when all checks pass.
/// @throws std::exception If allocation fails.
int main(int argc, char **argv) {
  assert(argc == 3);
  const std::string cxx = argv[1], clang = argv[2];
  cap::core::LocalProcessRunner runner;

  // --- host GCC: both required features present ---
  auto gcc_caps = cap::toolchain::probe_build_capabilities(cxx, runner);
  assert(gcc_caps.has_value());
  assert(gcc_caps->fmodules);
  assert(gcc_caps->deps_format);
  auto enforced = cap::toolchain::require_build_capabilities(*gcc_caps, cxx);
  assert(enforced.has_value());

  // --- host clang: -fmodules accepted, P1689R5 deps rejected ---
  // (Pins today's clang behavior: -fdeps-* are GCC-specific; a clang
  // that ever adopts them would fail here and deserve review.)
  auto clang_caps = cap::toolchain::probe_build_capabilities(clang, runner);
  assert(clang_caps.has_value());
  assert(clang_caps->fmodules);
  assert(!clang_caps->deps_format);

  // --- enforcement policy ---
  {
    auto ok = cap::toolchain::require_build_capabilities({true, true}, "x");
    assert(ok.has_value());
  }
  {
    auto r = cap::toolchain::require_build_capabilities({true, false},
                                                        "/path/to/cxx");
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::unsupported_capability);
    assert(r.error().message.find("-fdeps-format") != std::string::npos);
    assert(r.error().message.find("/path/to/cxx") != std::string::npos);
    assert(r.error().message.find("GCC 16-class") != std::string::npos);
  }
  {
    // needs_scan=false (module-free builds — the cross --platform
    // clang-family path): -fmodules alone suffices; the scan format is
    // not required (and not reported as missing).
    auto ok =
        cap::toolchain::require_build_capabilities({true, false}, "x", false);
    assert(ok.has_value());
    auto r =
        cap::toolchain::require_build_capabilities({false, false}, "c", false);
    assert(!r.has_value());
    assert(r.error().message.find("-fmodules") != std::string::npos);
    assert(r.error().message.find("-fdeps-format") == std::string::npos);
  }
  {
    auto r = cap::toolchain::require_build_capabilities({false, true}, "c");
    assert(!r.has_value());
    assert(r.error().message.find("-fmodules") != std::string::npos);
  }
  {
    auto r = cap::toolchain::require_build_capabilities({false, false}, "c");
    assert(!r.has_value());
    assert(r.error().message.find("-fmodules") != std::string::npos);
    assert(r.error().message.find("-fdeps-format") != std::string::npos);
  }

  // --- runner infrastructure failure propagates (not a capability gap) ---
  {
    FailingRunner failing;
    auto r = cap::toolchain::probe_build_capabilities(cxx, failing);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::transient_io);
  }

  std::printf("cap-toolchain capabilities: all checks passed\n");
  return 0;
}
