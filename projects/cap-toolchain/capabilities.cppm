// cap-toolchain capabilities: M3 target-capability probing (ADR-0028
// "M3 — target capabilities: compiler capability probes"). cap's build
// pipeline compiles EVERY C++ translation unit with `-fmodules` and
// P1689R5 dependency scanning (`-fdeps-format`/`-fdeps-target`/
// `-fdeps-file` with `-MD`/`-MF` — projects/cap-build/actions.cppm); a
// compiler lacking any of them (Debian 13's default g++ 14, clang's
// missing `-fdeps-*`) currently fails mid-build with a raw compiler
// error. This module probes the resolved C++ compiler's acceptance of
// those features BEFORE any build work and fails early with a structured
// unsupported_capability diagnostic.
//
// Probe invocations (grounded on GCC 16.2.1 / clang 23 / g++ 14,
// 2026-12-10): each feature is probed independently with a minimal
// syntax-only invocation over an empty TU — no writable outputs
// (/dev/null deps targets), no -std (flag acceptance is standard-
// independent):
//   fmodules: <cxx> -fmodules -fsyntax-only -x c++ /dev/null
//   deps:     <cxx> -fdeps-format=p1689r5 -fdeps-target=/dev/null
//             -fdeps-file=/dev/null -MD -MF /dev/null -fsyntax-only
//             -x c++ /dev/null
// A non-zero exit reports the feature absent (fail-closed); runner
// infrastructure failures propagate. Direct argv, empty environment,
// bounded 10-second invocations — the house probe rules.
module;

#include <chrono>
#include <expected>
#include <string>
#include <vector>

export module cap.toolchain.capabilities;

import cap.core.diagnostic;
import cap.core.process;

export namespace cap::toolchain {

/// A C++ compiler's cap-required build capabilities.
struct BuildCapabilities {
  /// True when the compiler accepts `-fmodules` (cap compiles every C++
  /// TU with it).
  bool fmodules = false;
  /// True when the compiler accepts cap's P1689R5 dependency scanning
  /// (`-fdeps-format=p1689r5` + `-fdeps-target`/`-fdeps-file` with
  /// `-MD`/`-MF`).
  bool deps_format = false;
};

/// Probe a C++ compiler's capabilities with minimal invocations.
/// @param[in] cxx const std::string& — Trusted absolute C++ compiler path
///        (the resolved toolchain's cxx).
/// @param[in] runner const core::IProcessRunner& — Process seam.
/// @return core::Result<BuildCapabilities> — The probed capabilities, or
///         the runner's diagnostic when a probe could not run at all.
/// @throws std::bad_alloc If probing storage cannot allocate.
core::Result<BuildCapabilities> probe_build_capabilities(
    const std::string &cxx, const core::IProcessRunner &runner);

/// Enforce cap's required capabilities on a probed compiler.
/// `-fmodules` is always required. The P1689R5 dependency scan is required
/// only when `needs_scan` (the default): builds with C++ module (.cppm)
/// sources need it for module ordering; module-free builds (including the
/// cross `--platform` clang-family toolchains, which lack -fdeps-format)
/// run with the scan disabled.
/// @param[in] caps const BuildCapabilities& — Probed capabilities.
/// @param[in] cxx const std::string& — Compiler path for the diagnostic.
/// @param[in] needs_scan bool — Require the P1689R5 dependency scan.
/// @return core::Status — Success when the required features are present;
///         unsupported_capability naming the missing flags, the compiler
///         and the GCC-16-class requirement otherwise.
/// @throws std::bad_alloc If constructing the diagnostic fails.
core::Status require_build_capabilities(const BuildCapabilities &caps,
                                         const std::string &cxx,
                                         bool needs_scan = true);

} // namespace cap::toolchain

namespace cap::toolchain {
namespace {

/// Per-probe bound (house rule: bounded invocations).
constexpr std::chrono::milliseconds k_probe_timeout{10000};

/// Run one probe invocation; true when the compiler exited zero.
/// @param[in] cxx const std::string& — Compiler path.
/// @param[in] flags const std::vector<std::string>& — Probe flags.
/// @param[in] runner const core::IProcessRunner& — Process seam.
/// @param[out] error core::Diagnostic& — Set when the runner itself
///         failed (infrastructure, not a compiler rejection).
/// @return bool — True when the invocation ran and exited zero.
bool probe_run(const std::string &cxx,
               const std::vector<std::string> &flags,
               const core::IProcessRunner &runner,
               core::Diagnostic &error) {
  core::ProcessSpec spec;
  spec.argv = flags;
  spec.argv.insert(spec.argv.begin(), cxx);
  spec.env_allowlist = {};
  spec.timeout = k_probe_timeout;
  auto result = runner.run(spec);
  if (!result) {
    error = result.error();
    return false;
  }
  return result->exit_code == 0;
}

} // namespace

core::Result<BuildCapabilities> probe_build_capabilities(
    const std::string &cxx, const core::IProcessRunner &runner) {
  BuildCapabilities caps;
  core::Diagnostic error;
  // Feature 1: -fmodules (independent: accepted without the deps flags).
  if (probe_run(cxx, {"-fmodules", "-fsyntax-only", "-x", "c++", "/dev/null"},
                runner, error))
    caps.fmodules = true;
  else if (error.message.empty())
    caps.fmodules = false; // a compiler rejection, not an infra failure
  else
    return std::unexpected(error);
  // Feature 2: P1689R5 dependency scanning (independent of -fmodules).
  error = {};
  if (probe_run(cxx,
                {"-fdeps-format=p1689r5", "-fdeps-target=/dev/null",
                 "-fdeps-file=/dev/null", "-MD", "-MF", "/dev/null",
                 "-fsyntax-only", "-x", "c++", "/dev/null"},
                runner, error))
    caps.deps_format = true;
  else if (error.message.empty())
    caps.deps_format = false;
  else
    return std::unexpected(error);
  return caps;
}

core::Status require_build_capabilities(const BuildCapabilities &caps,
                                         const std::string &cxx,
                                         bool needs_scan) {
  if (caps.fmodules && (caps.deps_format || !needs_scan))
    return {};
  std::string missing;
  if (!caps.fmodules)
    missing += "-fmodules";
  if (!caps.deps_format && needs_scan) {
    if (!missing.empty())
      missing += " and ";
    missing += "-fdeps-format=p1689r5 (P1689R5 dependency scanning)";
  }
  return std::unexpected(core::Diagnostic{
      core::ErrorCode::unsupported_capability, core::Severity::error,
      "C++ compiler does not support cap's required build features: " +
          missing + " (compiler: " + cxx +
          "; cap requires a GCC 16-class compiler — see "
          "docs/GETTING-STARTED.md 'Compiler requirement')",
      {}, {}, {}});
}

} // namespace cap::toolchain
