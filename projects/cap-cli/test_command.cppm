// cap-cli test command: `cap test` (G4 Fixture 4).
// Normative contract: projects/cap-cli/CONTRACTS.md ("Frozen G4 slice —
// test command") + projects/cap-test/CONTRACTS.md ("Frozen G4 slice —
// cap test runner"). Parses the minimal option set (--cxx optional
// absolute; --manifest-path optional), loads the workspace, runs every
// discovered test through cap.test and renders one report line per
// target. The command exits zero only when every target passed.
module;

#include <algorithm>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

export module cap.cli.test_command;

import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;
import cap.test;
import cap.workspace;
import cap.toolchain.store;
import cap.cli.toolchain_source;

export namespace cap::cli {

/// Owned result of one `cap test` invocation.
struct TestCommandOutput {
  /// std::vector<std::string> — One report line per discovered target
  /// (PASS/FAIL + qualification + binary or failure output).
  std::vector<std::string> lines;
  /// bool — True only when every target passed (the exit-code source).
  bool all_passed = false;
};

/// Runs the test command.
/// @param[in] args std::span<const std::string_view> — Command arguments
///        after "test" (--cxx PATH optional absolute; --manifest-path
///        PATH optional; --sanitizer NAME[,NAME...] optional — the GCC/LLVM
///        sanitizer vocabulary {address, undefined, thread, memory, leak},
///        enabled AND linked on every test build; `undefined` also gets
///        -fno-sanitize-recover so a UB report fails the test). The C++
///        compiler resolves from the flag, else [toolchain] cxx in the
///        project's .cap/config.local.toml.
/// @return core::Result<TestCommandOutput> — The report or a diagnostic.
/// @throws std::bad_alloc If constructing results fails.
/// @throws std::length_error If owned storage exceeds its maximum size.
/// @throws std::filesystem::filesystem_error If path operations throw.
core::Result<TestCommandOutput> run_test_command(
    std::span<const std::string_view> args);

} // namespace cap::cli

namespace cap::cli {
namespace {

/// Builds an invalid-input diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity invalid_input diagnostic.
core::Diagnostic test_invalid(std::string message) {
  return {core::ErrorCode::invalid_input, core::Severity::error,
          std::move(message), {}, {}, {}};
}

} // namespace

core::Result<TestCommandOutput> run_test_command(
    std::span<const std::string_view> args) {
  std::optional<std::string> cxx;
  std::optional<std::string> manifest_path;
  std::vector<std::string> sanitizers;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const auto flag = args[i];
    if (flag == "--sanitizer") {
      // Comma-separated sanitizer list; each name validated against the
      // GCC/LLVM sanitizer vocabulary, deduplicated in order.
      if (!sanitizers.empty())
        return std::unexpected(test_invalid("repeated flag: --sanitizer"));
      if (++i == args.size() || args[i].empty() ||
          args[i].find('\0') != std::string_view::npos ||
          args[i].starts_with("--"))
        return std::unexpected(
            test_invalid("missing or invalid value: --sanitizer"));
      std::string_view list = args[i];
      for (;;) {
        const std::size_t comma = list.find(',');
        const std::string_view name =
            comma == std::string_view::npos ? list : list.substr(0, comma);
        if (name.empty())
          return std::unexpected(
              test_invalid("empty --sanitizer name (comma-separated list)"));
        if (name != "address" && name != "undefined" && name != "thread" &&
            name != "memory" && name != "leak")
          return std::unexpected(test_invalid(
              "unknown --sanitizer: " + std::string(name) +
              " (valid: address, undefined, thread, memory, leak)"));
        if (std::ranges::find(sanitizers, name) == sanitizers.end())
          sanitizers.emplace_back(name);
        if (comma == std::string_view::npos)
          break;
        list = list.substr(comma + 1);
      }
      continue;
    }
    std::optional<std::string> *value = nullptr;
    if (flag == "--cxx")
      value = &cxx;
    else if (flag == "--manifest-path")
      value = &manifest_path;
    else
      return std::unexpected(test_invalid("unknown flag: " +
                                          std::string(flag)));
    if (value->has_value())
      return std::unexpected(
          test_invalid("repeated flag: " + std::string(flag)));
    if (++i == args.size() || args[i].empty() ||
        args[i].find('\0') != std::string_view::npos ||
        args[i].starts_with("--"))
      return std::unexpected(
          test_invalid("missing or invalid value: " + std::string(flag)));
    *value = std::string(args[i]);
  }
  if (cxx && !cxx->starts_with("/"))
    return std::unexpected(
        test_invalid("tool path must be absolute: --cxx"));

  // The workspace root: the manifest path's directory (or file's
  // parent), else the invocation directory.
  namespace fs = std::filesystem;
  fs::path start = fs::current_path();
  if (manifest_path) {
    fs::path candidate(*manifest_path);
    start = candidate.filename() == "cap.toml" ? candidate.parent_path()
                                               : candidate;
  }
  core::LocalFileSystem filesystem;
  auto loaded = cap::workspace::load_workspace(start.string(), filesystem);
  if (!loaded)
    return std::unexpected(loaded.error());

  // cargo-UX #3 + M1 selection + M2 auto-provision: resolve the C++
  // compiler from the flag, the project's committed pin (managed store,
  // auto-provisioned from CAP_TOOLCHAIN_ARCHIVE when missing) or
  // .cap/config.local.toml; cap test requires cxx only.
  core::LocalProcessRunner runner;
  cap::toolchain::LocalStoreIo store_io;
  auto toolchain = resolve_project_toolchain(
      loaded->root, "", cxx ? *cxx : std::string_view(), "", filesystem,
      store_io, runner);
  if (!toolchain)
    return std::unexpected(toolchain.error());
  if (!toolchain->cxx)
    return std::unexpected(toolchain_not_configured("cxx"));

  auto results = cap::test::run_tests(*loaded, *toolchain->cxx,
                                      loaded->root + "/.cap", filesystem,
                                      runner, sanitizers);
  if (!results)
    return std::unexpected(results.error());

  TestCommandOutput output;
  output.all_passed = true;
  if (results->empty())
    output.lines.emplace_back("(no test targets)");
  std::string sanitizer_note;
  if (!sanitizers.empty()) {
    sanitizer_note = " [sanitizers: ";
    for (std::size_t i = 0; i < sanitizers.size(); ++i) {
      if (i != 0)
        sanitizer_note += ",";
      sanitizer_note += sanitizers[i];
    }
    sanitizer_note += "]";
  }
  for (const auto &result : *results) {
    if (result.passed) {
      output.lines.push_back("PASS " + result.member + "/" + result.name +
                             sanitizer_note + " (" + result.binary + ")");
    } else {
      output.all_passed = false;
      std::string detail = result.output;
      const auto newline = detail.find('\n');
      if (newline != std::string::npos) {
        const std::string_view first(detail.data(), newline);
        bool separator_only = !first.empty();
        for (char c : first)
          if (c != '=') {
            separator_only = false;
            break;
          }
        if (separator_only) {
          // Sanitizer reports (asan/lsan/tsan) open with a '=' separator
          // run; the informative line follows (e.g. the ERROR: line).
          const auto second_end = detail.find('\n', newline + 1);
          detail = detail.substr(
              newline + 1,
              second_end == std::string::npos
                  ? std::string::npos
                  : second_end - newline - 1);
        } else {
          detail.erase(newline);
        }
      }
      output.lines.push_back("FAIL " + result.member + "/" + result.name +
                             sanitizer_note +
                             (detail.empty() ? std::string()
                                             : ": " + detail));
    }
  }
  return output;
}

} // namespace cap::cli
