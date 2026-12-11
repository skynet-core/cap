module;

#include <chrono>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.toolchain.host;

import cap.core.diagnostic;
import cap.core.process;

export namespace cap::toolchain {

/// Owned paths to caller-selected host executables.
/// The caller supplies trusted absolute paths; this value does not establish
/// executable identity or retain a process-adapter lifetime.
struct HostTools {
  /// Trusted absolute path to the C compiler executable.
  std::string c_compiler;
  /// Trusted absolute path to the C++ compiler executable.
  std::string cpp_compiler;
  /// Trusted absolute path to the archiver executable.
  std::string archiver;
};

/// Host tools whose C and C++ drivers reported the same supported triple.
/// The strings are owned copies; this value does not authenticate the tools.
struct HostToolchain {
  /// Owned executable paths supplied for probing.
  HostTools tools;
  /// Exact supported target string reported by both compiler drivers.
  std::string host_triple;
};

/// Probe explicit host tools without filesystem or network discovery.
/// @param[in] tools const HostTools& — Trusted absolute, NUL-free executable
///            paths, copied into the result on success.
/// @param[in] runner const cap::core::IProcessRunner& — Borrowed adapter,
///            which must outlive the call; it is not retained.
/// @return cap::core::Result<HostToolchain> — Validated tools and common
///         supported target, or a structured diagnostic. All paths are checked
///         before any process invocation.
/// @throws std::bad_alloc — If owned strings or diagnostics cannot allocate.
/// @throws std::length_error — If an owned string exceeds its maximum size.
/// @throws Any exception from IProcessRunner::run — If the injected adapter
///         throws; adapter exceptions are not caught.
cap::core::Result<HostToolchain>
probe_host_toolchain(const HostTools &tools,
                     const cap::core::IProcessRunner &runner);

/// A cap build `--platform` cross-compilation target: the platform name and
/// the canonical triple cap validates/injects for it (x86_64 hosts only in
/// v1; the Windows triple is the mingw-w64/gnu ABI — the MSVC ABI needs
/// Microsoft libraries and is not buildable from Linux).
struct CrossPlatformTarget {
  /// Platform name as spelled on the command line.
  std::string name;
  /// Canonical target triple for the platform.
  std::string triple;
};

/// Map a cap build `--platform` name to its cross-compilation target.
/// "linux" (the host — no cross target) and unknown names map to nullopt;
/// callers validate the name vocabulary before mapping.
/// @param[in] platform std::string_view — The --platform name.
/// @return std::optional<CrossPlatformTarget> — The target or nullopt.
/// @throws std::bad_alloc If the optional cannot allocate.
std::optional<CrossPlatformTarget>
platform_cross_target(std::string_view platform);

/// Result of probing explicit tools for cross compilation.
struct CrossToolchainProbe {
  /// Validated tools plus the triple the build targets: the
  /// driver-reported triple for a dedicated cross toolchain, the requested
  /// triple when cap injects --target into a clang-based toolchain.
  HostToolchain host;
  /// The triple cap injects as `--target=<triple>` into compile/link
  /// actions; empty for a dedicated cross toolchain, whose default target
  /// already IS the platform (GCC-family drivers reject the flag).
  std::string inject_target;
};

/// Probe explicit tools for cross compilation against one platform triple.
/// A clang-based C++ driver (its --version says "clang") may target any
/// triple: cap injects `--target=<triple>` and the requested triple becomes
/// the build target. Any other driver must be a dedicated cross toolchain:
/// both compilers' -dumpmachine must agree and match the platform's triple
/// family (windows/freebsd/apple-darwin/wasm32), with no flag injected.
/// Tool paths and the archiver are validated exactly as probe_host_toolchain
/// validates them; all paths are checked before any process invocation.
/// @param[in] tools const HostTools& — Trusted absolute, NUL-free executable
///            paths, copied into the result on success.
/// @param[in] runner const cap::core::IProcessRunner& — Borrowed adapter,
///            which must outlive the call; it is not retained.
/// @param[in] triple const std::string& — Nonempty NUL-free platform triple
///            (cap.toolchain.host's platform_cross_target vocabulary).
/// @return cap::core::Result<CrossToolchainProbe> — The probe or a
///         structured diagnostic.
/// @throws std::bad_alloc — If owned strings or diagnostics cannot allocate.
/// @throws std::length_error — If an owned string exceeds its maximum size.
/// @throws Any exception from IProcessRunner::run — If the injected adapter
///         throws; adapter exceptions are not caught.
cap::core::Result<CrossToolchainProbe>
probe_cross_toolchain(const HostTools &tools,
                      const cap::core::IProcessRunner &runner,
                      const std::string &triple);

/// Resolve ordered logical SDK library names using the selected C++ driver.
/// @param[in] host const HostToolchain& — Host with selected trusted C++
///            driver and supported triple; neither is re-probed here.
/// @param[in] names const std::vector<std::string>& — Ordered names matching
///            ASCII `[A-Za-z0-9_+][A-Za-z0-9_+-]*`; hyphens may occur anywhere
///            except first. Empty is valid after host/driver validation and
///            causes no process invocation.
/// @param[in] runner const cap::core::IProcessRunner& — Borrowed adapter,
///            which must outlive the call and is not retained.
/// @return cap::core::Result<std::vector<std::string>> — Absolute operands in
///         input order, preserving duplicates. `.so` is queried before `.a`;
///         `.a` is queried only if `.so` echoes its candidate. Driver output
///         acceptance does not verify file existence, inspect a linker script,
///         or execute a library. Failure returns no partial vector.
/// @throws std::bad_alloc — If owned strings, vectors, or diagnostics cannot
///         allocate.
/// @throws std::length_error — If owned strings or vectors exceed maximum size.
/// @throws Any exception from IProcessRunner::run — If the injected adapter
///         throws; adapter exceptions are not caught.
cap::core::Result<std::vector<std::string>>
resolve_system_libraries(const HostToolchain &host,
                         const std::vector<std::string> &names,
                         const cap::core::IProcessRunner &runner);

/// The host OS family and CPU architecture — the platform this cap binary
/// targets. Detected at compile time from the compiler's target macros:
/// cap is built for the host it runs on, so this needs no runtime probe or
/// external tool and works before any managed toolchain exists (the
/// bootstrap toolchain that compiles cap targets the host).
struct HostPlatform {
  /// OS family: "linux", "freebsd", "macos", "windows" or "unknown".
  std::string os;
  /// CPU architecture: "x86_64", "aarch64" or "unknown".
  std::string arch;
};

/// Detect the host platform (OS family + CPU architecture) at compile time.
/// @return HostPlatform — The host OS family and architecture.
/// @throws std::bad_alloc If storage cannot allocate.
HostPlatform host_platform();

/// A toolchain preference: the default compiler family and target triple for
/// a platform. The version is NOT encoded here — it is selected as the
/// latest stable from the archive catalog (cap.toolchain.catalog's
/// select_latest_stable).
struct ToolchainPreference {
  /// Default compiler family ("gcc", "clang", "msvc").
  std::string family;
  /// Default target triple for the platform/architecture.
  std::string target;
};

/// Map a platform (OS family + architecture) to its default toolchain
/// family and target triple. Linux defaults to gcc, FreeBSD and macOS to
/// clang, Windows to MSVC (the platform-default rule). Only x86_64 and
/// aarch64 have defined defaults; anything else yields nullopt.
/// @param[in] os std::string_view — OS family (from host_platform().os).
/// @param[in] arch std::string_view — CPU architecture (from
///        host_platform().arch).
/// @return std::optional<ToolchainPreference> — The preference, or nullopt
///         for an unknown OS or architecture.
/// @throws std::bad_alloc If storage cannot allocate.
std::optional<ToolchainPreference>
default_toolchain_preference(std::string_view os, std::string_view arch);

} // namespace cap::toolchain

namespace cap::toolchain {
namespace {
using cap::core::Diagnostic;
using cap::core::ErrorCode;
using cap::core::ProcessResult;
using cap::core::ProcessSpec;

/// Construct a diagnostic with the supplied code and owned message.
/// @param[in] code ErrorCode — Structured failure classification.
/// @param[in] message std::string — Diagnostic text, moved into the result.
/// @return Diagnostic — Owned diagnostic value.
/// @throws std::bad_alloc — If storing the owned message cannot allocate.
/// @throws std::length_error — If the message exceeds the string maximum size.
Diagnostic diagnostic(ErrorCode code, std::string message) {
  Diagnostic value;
  value.code = code;
  value.message = std::move(message);
  return value;
}

/// Run one explicit executable with bounded, empty-allowlist process settings.
/// @param[in] runner const cap::core::IProcessRunner& — Borrowed process
/// adapter.
/// @param[in] path const std::string& — Absolute, NUL-free executable path.
/// @param[in] args std::vector<std::string> — Arguments excluding argv[0].
/// @param[in] operation const char* — Static diagnostic operation label.
/// @return cap::core::Result<ProcessResult> — Process result or contextual
///         validation, runner, timeout, or nonzero-exit diagnostic.
/// @throws std::bad_alloc — If argv or diagnostic construction cannot allocate.
/// @throws std::length_error — If argv or diagnostic strings exceed maximum
/// size.
/// @throws Any exception from IProcessRunner::run — If the adapter throws.
cap::core::Result<ProcessResult> run(const cap::core::IProcessRunner &runner,
                                     const std::string &path,
                                     std::vector<std::string> args,
                                     const char *operation) {
  if (path.empty() || path.front() != '/' ||
      path.find('\0') != std::string::npos)
    return std::unexpected(diagnostic(
        ErrorCode::invalid_input,
        std::string(operation) + " executable must be an absolute path"));
  args.insert(args.begin(), path);
  ProcessSpec spec;
  spec.argv = std::move(args);
  spec.timeout = std::chrono::seconds(10);
  auto result = runner.run(spec);
  if (!result) {
    auto error = result.error();
    error.message = std::string(operation) + " " + path + ": " + error.message;
    return std::unexpected(std::move(error));
  }
  if (result->timed_out || result->exit_code != 0) {
    return std::unexpected(diagnostic(
        result->timed_out ? ErrorCode::transient_io
                          : ErrorCode::unsupported_capability,
        std::string(operation) + " " + path +
            (result->timed_out ? " timed out"
                               : " failed with exit code " +
                                     std::to_string(result->exit_code))));
  }
  return result;
}

/// Check whether a target exactly matches a supported local Linux triple.
/// @param[in] triple std::string_view — Target triple to compare.
/// @return bool — True for either supported x86-64 Linux spelling.
/// @note Does not throw.
bool supported(std::string_view triple) {
  return triple == "x86_64-linux-gnu" || triple == "x86_64-pc-linux-gnu";
}

/// Check whether a triple is a supported host target OR one of cap's
/// cross-compilation targets (the resolve_system_libraries gate): the
/// platform triples cap.toolchain.host's platform_cross_target injects,
/// plus the dedicated cross drivers' own spellings (the mingw-w64 GCC
/// drivers report x86_64-w64-mingw32; older wasi SDKs target wasm32-wasi).
/// @param[in] triple std::string_view — Target triple to compare.
/// @return bool — True for a supported host or cross target.
/// @note Does not throw.
bool supported_target(std::string_view triple) {
  return supported(triple) || triple == "x86_64-w64-windows-gnu" ||
         triple == "x86_64-w64-mingw32" ||
         triple == "x86_64-unknown-freebsd" ||
         triple == "x86_64-apple-darwin" || triple == "wasm32-wasip1" ||
         triple == "wasm32-wasi";
}

/// Check whether a driver-reported triple belongs to the platform of the
/// requested cross target. Driver spellings vary (mingw32 vs windows-gnu,
/// wasi vs wasip1), so the match is per platform family, not exact.
/// @param[in] reported std::string_view — The driver's -dumpmachine output.
/// @param[in] triple std::string_view — The requested cap cross target.
/// @return bool — True when both describe the same platform family.
/// @note Does not throw.
bool triple_matches_platform(std::string_view reported,
                             std::string_view triple) {
  if (triple.starts_with("wasm32"))
    return reported.starts_with("wasm32");
  if (triple.find("windows") != std::string_view::npos)
    // Both Windows ABI spellings count: the clang/msvc "windows" family
    // and the mingw-w64 GCC drivers' "mingw32" spelling.
    return reported.find("windows") != std::string_view::npos ||
           reported.find("mingw") != std::string_view::npos;
  if (triple.find("freebsd") != std::string_view::npos)
    return reported.find("freebsd") != std::string_view::npos;
  if (triple.find("apple-darwin") != std::string_view::npos)
    return reported.find("apple-darwin") != std::string_view::npos;
  return false;
}

/// Lexical validation of the three tool paths (no process invocation).
/// @param[in] tools const HostTools& — Paths to validate.
/// @return std::optional<cap::core::Diagnostic> — The first violation, or
///         nullopt when all three paths are absolute and NUL-free.
/// @note Does not throw.
std::optional<cap::core::Diagnostic>
tools_paths_diagnostic(const HostTools &tools) {
  for (const auto &[path, label] :
       {std::pair{&tools.c_compiler, "C compiler"},
        std::pair{&tools.cpp_compiler, "C++ compiler"},
        std::pair{&tools.archiver, "archiver"}}) {
    if (path->empty() || path->front() != '/' ||
        path->find('\0') != std::string::npos)
      return diagnostic(
          ErrorCode::invalid_input,
          std::string(label) + " executable must be an absolute path");
  }
  return std::nullopt;
}

/// Query one compiler's single-line -dumpmachine output WITHOUT the host
/// triple gate (the cross probe validates the reported triple itself).
/// @param[in] runner const cap::core::IProcessRunner& — Borrowed process
/// adapter.
/// @param[in] compiler const std::string& — Explicit compiler executable.
/// @param[in] label const char* — Static diagnostic label.
/// @return cap::core::Result<std::string> — The reported triple or a
///         diagnostic.
/// @throws std::bad_alloc — If output or diagnostic strings cannot allocate.
/// @throws std::length_error — If output or diagnostic strings exceed maximum
/// size.
/// @throws Any exception from IProcessRunner::run — If the adapter throws.
cap::core::Result<std::string> target_raw(const cap::core::IProcessRunner &runner,
                                          const std::string &compiler,
                                          const char *label) {
  auto result = run(runner, compiler, {"-dumpmachine"}, label);
  if (!result)
    return std::unexpected(result.error());
  const auto &output = result->stdout_text;
  if (output.size() < 2 || output.back() != '\n' ||
      output.find('\n') != output.size() - 1 ||
      output.find('\r') != std::string::npos)
    return std::unexpected(
        diagnostic(ErrorCode::unsupported_capability,
                   std::string(label) + " " + compiler +
                       " returned non-single-line target output"));
  return output.substr(0, output.size() - 1);
}

/// Query and validate one compiler's single-line target output.
/// @param[in] runner const cap::core::IProcessRunner& — Borrowed process
/// adapter.
/// @param[in] compiler const std::string& — Explicit compiler executable.
/// @param[in] label const char* — Static diagnostic label.
/// @return cap::core::Result<std::string> — Supported target or a diagnostic.
/// @throws std::bad_alloc — If output or diagnostic strings cannot allocate.
/// @throws std::length_error — If output or diagnostic strings exceed maximum
/// size.
/// @throws Any exception from IProcessRunner::run — If the adapter throws.
cap::core::Result<std::string> target(const cap::core::IProcessRunner &runner,
                                      const std::string &compiler,
                                      const char *label) {
  auto value = target_raw(runner, compiler, label);
  if (!value)
    return std::unexpected(value.error());
  if (!supported(*value))
    return std::unexpected(diagnostic(ErrorCode::unsupported_capability,
                                      std::string(label) + " " + compiler +
                                          " reports unsupported host target " +
                                          *value));
  return value;
}
} // namespace

cap::core::Result<HostToolchain>
probe_host_toolchain(const HostTools &tools,
                     const cap::core::IProcessRunner &runner) {
  if (auto paths = tools_paths_diagnostic(tools))
    return std::unexpected(*paths);
  auto c = target(runner, tools.c_compiler, "C compiler target probe");
  if (!c)
    return std::unexpected(c.error());
  auto cpp = target(runner, tools.cpp_compiler, "C++ compiler target probe");
  if (!cpp)
    return std::unexpected(cpp.error());
  if (*c != *cpp)
    return std::unexpected(diagnostic(
        ErrorCode::unsupported_capability,
        "C and C++ compiler host targets differ: " + *c + " vs " + *cpp));
  auto ar =
      run(runner, tools.archiver, {"--version"}, "archiver version check");
  if (!ar)
    return std::unexpected(ar.error());
  if (ar->stdout_text.empty() && ar->stderr_text.empty())
    return std::unexpected(diagnostic(ErrorCode::unsupported_capability,
                                      "archiver " + tools.archiver +
                                          " returned no version output"));
  return HostToolchain{tools, *c};
}

cap::core::Result<CrossToolchainProbe>
probe_cross_toolchain(const HostTools &tools,
                      const cap::core::IProcessRunner &runner,
                      const std::string &triple) {
  if (auto paths = tools_paths_diagnostic(tools))
    return std::unexpected(*paths);
  if (triple.empty() || triple.find('\0') != std::string::npos)
    return std::unexpected(diagnostic(
        ErrorCode::invalid_input,
        "cross target triple must be nonempty and NUL-free"));
  // A clang-based C++ driver can be pointed at ANY triple: cap injects
  // --target=<triple> and the requested triple becomes the build target.
  // Any other driver must be a dedicated cross toolchain whose reported
  // triple matches the platform family (GCC-family drivers reject the
  // flag, so nothing is injected for them).
  auto version = run(runner, tools.cpp_compiler, {"--version"},
                     "cross compiler version probe");
  if (!version)
    return std::unexpected(version.error());
  const std::string version_text = version->stdout_text + version->stderr_text;
  CrossToolchainProbe out;
  if (version_text.find("clang") != std::string::npos) {
    out.host = HostToolchain{tools, triple};
    out.inject_target = triple;
  } else {
    auto c = target_raw(runner, tools.c_compiler, "C compiler target probe");
    if (!c)
      return std::unexpected(c.error());
    auto cpp = target_raw(runner, tools.cpp_compiler,
                          "C++ compiler target probe");
    if (!cpp)
      return std::unexpected(cpp.error());
    if (*c != *cpp)
      return std::unexpected(diagnostic(
          ErrorCode::unsupported_capability,
          "C and C++ compiler cross targets differ: " + *c + " vs " + *cpp));
    if (!triple_matches_platform(*c, triple))
      return std::unexpected(diagnostic(
          ErrorCode::unsupported_capability,
          "the toolchain does not target " + triple +
              ": the compiler reports " + *c +
              "; --platform needs a dedicated cross toolchain for the "
              "platform or a clang-based toolchain (cap injects --target)"));
    out.host = HostToolchain{tools, *c};
    out.inject_target = "";
  }
  auto ar =
      run(runner, tools.archiver, {"--version"}, "archiver version check");
  if (!ar)
    return std::unexpected(ar.error());
  if (ar->stdout_text.empty() && ar->stderr_text.empty())
    return std::unexpected(diagnostic(ErrorCode::unsupported_capability,
                                      "archiver " + tools.archiver +
                                          " returned no version output"));
  return out;
}

cap::core::Result<std::vector<std::string>>
resolve_system_libraries(const HostToolchain &host,
                         const std::vector<std::string> &names,
                         const cap::core::IProcessRunner &runner) {
  const auto &driver = host.tools.cpp_compiler;
  if (driver.empty() || driver.front() != '/' ||
      driver.find('\0') != std::string::npos)
    return std::unexpected(diagnostic(ErrorCode::invalid_input,
                                      "C++ compiler must be an absolute path"));
  if (!supported_target(host.host_triple))
    return std::unexpected(
        diagnostic(ErrorCode::unsupported_capability,
                   "unsupported host target " + host.host_triple));
  /// Accept characters allowed after a name's required non-hyphen prefix.
  const auto valid_char = [](char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '+';
  };
  for (const auto &name : names) {
    if (name.empty() || !valid_char(name.front()))
      return std::unexpected(
          diagnostic(ErrorCode::invalid_input, "invalid system library name"));
    for (char c : name)
      if (!valid_char(c) && c != '-')
        return std::unexpected(diagnostic(ErrorCode::invalid_input,
                                          "invalid system library name"));
  }
  std::vector<std::string> paths;
  for (const auto &name : names) {
    bool found = false;
    for (const char *suffix : {".so", ".a"}) {
      const auto candidate = "lib" + name + suffix;
      auto result = run(runner, driver, {"-print-file-name=" + candidate},
                        "system library lookup");
      if (!result)
        return std::unexpected(result.error());
      const auto &output = result->stdout_text;
      if (output.size() < 2 || output.back() != '\n' ||
          output.find('\n') != output.size() - 1 ||
          output.find('\0') != std::string::npos)
        return std::unexpected(
            diagnostic(ErrorCode::unsupported_capability,
                       "malformed lookup output for " + candidate));
      auto value = output.substr(0, output.size() - 1);
      if (value == candidate)
        continue;
      if (value.front() != '/')
        return std::unexpected(
            diagnostic(ErrorCode::unsupported_capability,
                       "malformed lookup output for " + candidate));
      paths.push_back(std::move(value));
      found = true;
      break;
    }
    if (!found)
      return std::unexpected(diagnostic(ErrorCode::missing_resource,
                                        "system library not found: " + name));
  }
  return paths;
}

HostPlatform host_platform() {
#if defined(__linux__)
  constexpr const char *k_os = "linux";
#elif defined(__FreeBSD__)
  constexpr const char *k_os = "freebsd";
#elif defined(__APPLE__)
  constexpr const char *k_os = "macos";
#elif defined(_WIN32)
  constexpr const char *k_os = "windows";
#else
  constexpr const char *k_os = "unknown";
#endif
#if defined(__x86_64__) || defined(_M_X64)
  constexpr const char *k_arch = "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  constexpr const char *k_arch = "aarch64";
#else
  constexpr const char *k_arch = "unknown";
#endif
  return HostPlatform{k_os, k_arch};
}

std::optional<ToolchainPreference>
default_toolchain_preference(std::string_view os, std::string_view arch) {
  if (arch != "x86_64" && arch != "aarch64")
    return std::nullopt;
  if (os == "linux")
    return ToolchainPreference{"gcc", std::string(arch) + "-linux-gnu"};
  if (os == "freebsd")
    return ToolchainPreference{"clang",
                               std::string(arch) + "-unknown-freebsd"};
  if (os == "macos")
    return ToolchainPreference{"clang", std::string(arch) + "-apple-darwin"};
  if (os == "windows")
    return ToolchainPreference{"msvc",
                               std::string(arch) + "-pc-windows-msvc"};
  return std::nullopt;
}

std::optional<CrossPlatformTarget>
platform_cross_target(std::string_view platform) {
  if (platform == "linux")
    return std::nullopt; // the host — no cross target
  if (platform == "windows")
    return CrossPlatformTarget{"windows", "x86_64-w64-windows-gnu"};
  if (platform == "freebsd")
    return CrossPlatformTarget{"freebsd", "x86_64-unknown-freebsd"};
  if (platform == "macos")
    return CrossPlatformTarget{"macos", "x86_64-apple-darwin"};
  if (platform == "wasm")
    return CrossPlatformTarget{"wasm", "wasm32-wasip1"};
  return std::nullopt;
}
} // namespace cap::toolchain
