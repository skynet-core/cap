// cap-test: Go-style test discovery and execution (G4 first slice).
// Normative contract: projects/cap-test/CONTRACTS.md ("Frozen G4 slice —
// cap test runner", 2026-12-08). Fixture 4 observable: run a consumer's
// *_test.cpp targets (including host-platform-suffixed ones), report
// per-target pass/fail, exit non-zero on any failure, workspace-wide.
// Test targets are discovered by convention — no manifest grammar
// change. Framework-neutral: test binaries are the repo's assert-based
// main style (or any framework whose exit code signals the result).
module;

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.test;

import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;
import cap.core.stop_token;
import cap.manifest;
import cap.workspace;

export namespace cap::test {

using cap::core::Result;

/// One discovered test source.
struct DiscoveredTest {
  /// Owning member's package name (qualification for the report).
  std::string member;
  /// Absolute source path.
  std::string path;
  /// File stem without ".cpp" (the test name).
  std::string name;
};

/// Discovers the workspace's test sources (CONTRACTS.md frozen G4
/// slice): under every package-bearing member root, regular .cpp sources
/// whose stem ends with "_test", optionally followed by host-accepted
/// platform suffixes (arch first: _x86_64/_amd64 accepted, _arm64
/// skipped; then OS: _linux accepted, others skipped). Source-file and
/// directory aliases are rejected fail-closed (the canonicalized child
/// must equal its lexical path); member-root subdirectories are not
/// descended (each member's tests are discovered once, under that
/// member). Results are deterministic: member order, then bytewise path
/// order.
/// @param[in] workspace const cap::workspace::Workspace& — Loaded
///        workspace; borrowed for the call.
/// @param[in] filesystem const cap::core::IFileSystem& — Injected
///        adapter; borrowed for the call.
/// @return Result<std::vector<DiscoveredTest>> — The tests in discovery
///         order, or the propagated/rejected diagnostic.
/// @throws std::bad_alloc, std::length_error While building the result.
Result<std::vector<DiscoveredTest>> discover_tests(
    const cap::workspace::Workspace &workspace,
    const cap::core::IFileSystem &filesystem);

/// One executed test outcome.
struct TestResult {
  /// Owning member's package name.
  std::string member;
  /// File stem without ".cpp" (the test name).
  std::string name;
  /// Binary path (empty when the build failed).
  std::string binary;
  /// True when the binary built and exited zero within the bound.
  bool passed = false;
  /// Captured build failure or test stdout+stderr.
  std::string output;
};

/// Discovers, builds and runs every test (CONTRACTS.md frozen G4
/// slice). Each test is one self-contained translation unit: a single
/// driver invocation `{cxx, -std=<member language.cpp or c++26>,
/// [-fsanitize=<name>...], <source>, -o,
/// <build_dir>/cap-test/<member>-<name>}`; each binary runs with a fixed
/// 60-second bound through the injected runner (exit zero = passed). A
/// build failure marks that target failed and does not stop the others;
/// results follow discovery order.
/// @param[in] workspace const cap::workspace::Workspace& — Loaded
///        workspace; borrowed for the call.
/// @param[in] cxx const std::string& — Absolute trusted C++ driver.
/// @param[in] build_dir const std::string& — Build root; tests build
///        under <build_dir>/cap-test (created before any test runs).
/// @param[in] filesystem const cap::core::IFileSystem& — Injected
///        adapter; borrowed for the call.
/// @param[in] runner const cap::core::IProcessRunner& — Injected process
///        adapter; borrowed for the call.
/// @param[in] sanitizers const std::vector<std::string>& — Sanitizer
///        names (the CLI vocabulary: address, undefined, thread, memory,
///        leak); each becomes a `-fsanitize=<name>` flag on every test
///        build (enable + link in the one driver invocation). Empty =
///        unsanitized. A toolchain without the sanitizer runtime fails
///        that target's build (the compiler's diagnostic surfaces).
/// @return Result<std::vector<TestResult>> — One result per discovered
///         test, or the discovery/driver diagnostic (a per-target build
///         or run failure is a result, not an error).
/// @throws std::bad_alloc, std::length_error While building the result.
Result<std::vector<TestResult>> run_tests(
    const cap::workspace::Workspace &workspace, const std::string &cxx,
    const std::string &build_dir, const cap::core::IFileSystem &filesystem,
    const cap::core::IProcessRunner &runner,
    const std::vector<std::string> &sanitizers = {});

} // namespace cap::test

namespace cap::test {
namespace {

/// Builds a failed value result carrying one diagnostic.
/// @tparam T Result value type.
/// @param[in] code Diagnostic error code.
/// @param[in] message Stable reason text.
/// @param[in] fix One-line remedy.
/// @return Result<T> Failed result carrying the diagnostic.
template <typename T>
Result<T> test_error(cap::core::ErrorCode code, std::string message,
                     std::string fix) {
  cap::core::Diagnostic diagnostic;
  diagnostic.code = code;
  diagnostic.severity = cap::core::Severity::error;
  diagnostic.message = std::move(message);
  diagnostic.remediation = std::move(fix);
  return std::unexpected<cap::core::Diagnostic>(std::move(diagnostic));
}

/// The host-accepted architecture suffixes (mirroring the manifest
/// selector's canonical order: architecture first, then OS).
constexpr std::string_view k_arch_suffixes[] = {"_x86_64", "_amd64",
                                                "_arm64"};
/// The host-accepted OS suffixes (only linux on the fixed host).
constexpr std::string_view k_os_suffixes[] = {"_linux", "_windows",
                                              "_darwin", "_freebsd"};

/// Returns the test stem when \p stem is a host-accepted test name.
///
/// Accepts "<base>_test" and "<base>_test" followed by one host-
/// accepted architecture suffix (_x86_64/_amd64; _arm64 is skipped)
/// and/or one OS suffix (_linux accepted; others skipped) in the
/// selector's canonical arch-then-OS order.
/// @param[in] stem std::string_view — File stem without the extension.
/// @return std::string_view — The stem unchanged (the report name keeps
///         the full spelling), or empty when the stem is not a test.
std::string_view test_stem(std::string_view stem) {
  if (stem.ends_with("_test"))
    return stem;
  std::size_t end = stem.size();
  // Architecture suffix (canonical first).
  for (const auto suffix : k_arch_suffixes) {
    if (end >= suffix.size() && stem.ends_with(suffix)) {
      if (suffix == "_arm64")
        return {};
      end -= suffix.size();
      break;
    }
  }
  // OS suffix.
  for (const auto suffix : k_os_suffixes) {
    if (end >= suffix.size() &&
        stem.substr(end - suffix.size(), suffix.size()) == suffix) {
      if (suffix != "_linux")
        return {};
      end -= suffix.size();
      break;
    }
  }
  if (end >= 5 && stem.substr(end - 5, 5) == "_test")
    return stem;
  return {};
}

} // namespace

Result<std::vector<DiscoveredTest>> discover_tests(
    const cap::workspace::Workspace &workspace,
    const cap::core::IFileSystem &filesystem) {
  // Member roots are never descended into by another member's walk.
  std::set<std::string> member_roots;
  for (const auto &member : workspace.members)
    if (member.manifest.package)
      member_roots.insert(member.root);

  std::vector<DiscoveredTest> tests;
  for (const auto &member : workspace.members) {
    if (!member.manifest.package)
      continue; // a virtual root owns no tests
    const std::string &root = member.root;
    // Deterministic walk: stack of directories, children in the
    // filesystem's sorted order.
    std::vector<std::string> directories{root};
    std::vector<DiscoveredTest> member_tests;
    while (!directories.empty()) {
      const std::string directory = directories.back();
      directories.pop_back();
      auto children = filesystem.enumerate(directory);
      if (!children)
        return std::unexpected<
            cap::core::Diagnostic>(children.error());
      for (const std::string &child : *children) {
        const std::string path = directory + "/" + child;
        // Fail-closed alias guard: the canonical path must equal the
        // lexical path (no aliases conceal or duplicate a test).
        auto canonical = filesystem.canonicalize(path);
        if (!canonical)
          return std::unexpected<cap::core::Diagnostic>(
              canonical.error());
        if (*canonical != path)
          return test_error<std::vector<DiscoveredTest>>(
              cap::core::ErrorCode::invalid_input,
              "source alias inside test tree: " + path,
              "remove the aliasing symlink; tests are discovered by "
              "canonical lexical path");
        auto nested = filesystem.enumerate(path);
        if (nested) {
          // A directory: descend unless it is another member's root.
          if (!member_roots.count(path))
            directories.push_back(path);
          continue;
        }
        if (nested.error().code != cap::core::ErrorCode::invalid_input)
          return std::unexpected<cap::core::Diagnostic>(
              nested.error());
        // A file: apply the test grammar (.cpp + accepted stem).
        if (!path.ends_with(".cpp"))
          continue;
        const std::size_t slash = path.find_last_of('/');
        const std::size_t stem_start =
            slash == std::string::npos ? 0 : slash + 1;
        const std::string file_stem =
            path.substr(stem_start, path.size() - 4 - stem_start);
        if (test_stem(file_stem).empty())
          continue;
        member_tests.push_back(
            DiscoveredTest{member.manifest.package->name, path,
                           file_stem});
      }
    }
    // Deterministic order: member order first, then bytewise path
    // order within each member.
    std::sort(member_tests.begin(), member_tests.end(),
              [](const DiscoveredTest &left, const DiscoveredTest &right) {
                return left.path < right.path;
              });
    tests.insert(tests.end(), member_tests.begin(), member_tests.end());
  }
  return tests;
}

Result<std::vector<TestResult>> run_tests(
    const cap::workspace::Workspace &workspace, const std::string &cxx,
    const std::string &build_dir, const cap::core::IFileSystem &filesystem,
    const cap::core::IProcessRunner &runner,
    const std::vector<std::string> &sanitizers) {
  auto tests = discover_tests(workspace, filesystem);
  if (!tests)
    return std::unexpected<
        cap::core::Diagnostic>(tests.error());

  const std::string cap_test_dir = build_dir + "/cap-test";
  std::error_code ec;
  std::filesystem::create_directories(cap_test_dir, ec);
  if (ec)
    return test_error<std::vector<TestResult>>(
        cap::core::ErrorCode::transient_io,
        "cannot create the test build directory",
        "check the build directory permissions");

  std::vector<TestResult> results;
  results.reserve(tests->size());
  const cap::core::StopToken stop;
  for (const auto &test : *tests) {
    TestResult result;
    result.member = test.member;
    result.name = test.name;
    result.binary =
        cap_test_dir + "/" + test.member + "-" + test.name;

    // The member's declared C++ standard (c++26 when undeclared).
    std::string standard = "c++26";
    for (const auto &member : workspace.members)
      if (member.manifest.package &&
          member.manifest.package->name == test.member &&
          member.manifest.language.cpp)
        standard = *member.manifest.language.cpp;

    // Build: one self-contained driver invocation. Sanitizers (the
    // CLI-validated vocabulary) are enabled AND linked here; UBSan
    // recovers by default, so `undefined` also gets
    // -fno-sanitize-recover — a UB report must fail the test.
    cap::core::ProcessSpec build_spec;
    build_spec.argv = {cxx, "-std=" + standard};
    for (const auto &sanitizer : sanitizers)
      build_spec.argv.push_back("-fsanitize=" + sanitizer);
    if (std::ranges::find(sanitizers, std::string_view("undefined")) !=
        sanitizers.end())
      build_spec.argv.push_back("-fno-sanitize-recover");
    build_spec.argv.insert(build_spec.argv.end(),
                           {test.path, "-o", result.binary});
    build_spec.cwd = cap_test_dir;
    build_spec.env_allowlist = {"PATH", "HOME"};
    build_spec.timeout = std::chrono::minutes(2);
    auto built = runner.run(build_spec);
    if (!built) {
      result.output = built.error().message;
      results.push_back(std::move(result));
      continue;
    }
    if (built->exit_code != 0 || built->timed_out) {
      result.output = built->stdout_text + built->stderr_text;
      if (result.output.empty())
        result.output = "build exited " +
                        std::to_string(built->exit_code) +
                        (built->timed_out ? " (timed out)" : "");
      results.push_back(std::move(result));
      continue;
    }

    // Run: fixed 60-second bound; exit zero passes.
    cap::core::ProcessSpec run_spec;
    run_spec.argv = {result.binary};
    run_spec.cwd = cap_test_dir;
    run_spec.env_allowlist = {"PATH", "HOME"};
    run_spec.timeout = std::chrono::seconds(60);
    auto ran = runner.run(run_spec);
    if (!ran) {
      result.output = ran.error().message;
      results.push_back(std::move(result));
      continue;
    }
    result.passed = ran->exit_code == 0 && !ran->timed_out;
    result.output = ran->stdout_text + ran->stderr_text;
    if (ran->timed_out)
      result.output += "\n(timed out)";
    results.push_back(std::move(result));
  }
  return results;
}

} // namespace cap::test
