module;
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.cli.build_options;
import cap.core.diagnostic;
import cap.workspace;
import cap.manifest;

export namespace cap::cli {
struct BuildOptions {
  std::string cc, cxx, ar;
  std::optional<std::string> manifest_path, build_root, package, bin;
  /// Optional absolute git/curl executable paths (required only when the
  /// build has git/registry dependency requests — CONTRACTS.md
  /// "Standalone refinement").
  std::optional<std::string> git, curl;
  /// Optional registry index file path (required only for Registry-kind
  /// declarations).
  std::optional<std::string> registry_index;
  /// Optional cross-compilation platform (`cap build --platform`): one of
  /// linux (host, the default), windows, freebsd, macos, wasm. The name
  /// vocabulary is validated by the build entry against
  /// cap.toolchain.host's platform_cross_target.
  std::optional<std::string> platform;
  bool workspace = false, lib = false, help = false;
};
struct TargetId {
  std::size_t member;
  std::optional<std::size_t> bin;
  bool operator==(const TargetId &) const = default;
};
core::Result<BuildOptions>
parse_build_options(std::span<const std::string_view> args);
core::Result<std::vector<TargetId>>
select_build_targets(const workspace::Workspace &workspace,
                     const BuildOptions &options);
/// Return the standalone build usage text without performing IO.
/// @return std::string_view — Static text valid for the process lifetime.
/// @note No failure result; does not throw.
std::string_view build_help();
} // namespace cap::cli

namespace cap::cli {
namespace {
core::Diagnostic invalid(std::string message) {
  return {core::ErrorCode::invalid_input,
          core::Severity::error,
          std::move(message),
          {},
          {},
          {}};
}
} // namespace

std::string_view build_help() {
  return "Build standalone targets or selected workspace targets:\n"
         "[--cc PATH] [--cxx PATH] [--ar PATH] [--manifest-path PATH] "
         "[--build-root PATH] [--package NAME] "
         "[--bin NAME | --lib] [--workspace] "
         "[--platform linux|windows|freebsd|macos|wasm]\n"
         "Tools resolve from flags, else .cap/config.local.toml "
         "[toolchain]; the project is discovered from the working "
         "directory.\n"
         "--platform cross-compiles for another platform (default linux): "
         "windows/freebsd/macos/wasm\n"
         "need a cross toolchain — a dedicated one (its own default target "
         "is the platform)\n"
         "or a clang-based one (cap injects --target=<triple>).\n"
         "Workspace builds include required local static libraries.\n"
         "Dependency builds add: [--git PATH --curl PATH "
         "--registry-index PATH]\n"
         "--help\n";
}

core::Result<BuildOptions>
parse_build_options(std::span<const std::string_view> args) {
  BuildOptions out;
  if (args.size() == 1 && args[0] == "--help") {
    out.help = true;
    return out;
  }
  for (std::size_t i = 0; i < args.size(); ++i) {
    auto flag = args[i];
    if (flag == "--workspace" || flag == "--lib") {
      bool &value = flag == "--workspace" ? out.workspace : out.lib;
      if (value)
        return std::unexpected(invalid("repeated flag: " + std::string(flag)));
      value = true;
      continue;
    }
    std::string *tool = nullptr;
    std::optional<std::string> *value = nullptr;
    if (flag == "--cc")
      tool = &out.cc;
    else if (flag == "--cxx")
      tool = &out.cxx;
    else if (flag == "--ar")
      tool = &out.ar;
    else if (flag == "--manifest-path")
      value = &out.manifest_path;
    else if (flag == "--build-root")
      value = &out.build_root;
    else if (flag == "--package")
      value = &out.package;
    else if (flag == "--bin")
      value = &out.bin;
    else if (flag == "--git")
      value = &out.git;
    else if (flag == "--curl")
      value = &out.curl;
    else if (flag == "--registry-index")
      value = &out.registry_index;
    else if (flag == "--platform")
      value = &out.platform;
    else
      return std::unexpected(invalid("unknown flag: " + std::string(flag)));
    if ((tool && !tool->empty()) || (value && value->has_value()))
      return std::unexpected(invalid("repeated flag: " + std::string(flag)));
    if (++i == args.size() || args[i].empty() ||
        args[i].find('\0') != std::string_view::npos ||
        args[i].starts_with("--"))
      return std::unexpected(
          invalid("missing or invalid value: " + std::string(flag)));
    if (tool) {
      if (!std::filesystem::path(args[i]).is_absolute())
        return std::unexpected(
            invalid("tool path must be absolute: " + std::string(flag)));
      *tool = args[i];
    } else {
      *value = std::string(args[i]);
      // git/curl are tool paths: absolute like --cc/--cxx/--ar.
      if ((flag == "--git" || flag == "--curl") &&
          !std::filesystem::path(args[i]).is_absolute())
        return std::unexpected(
            invalid("tool path must be absolute: " + std::string(flag)));
    }
  }
  // --cc/--cxx/--ar are optional here: cap.cli.toolchain_source resolves
  // them from flags or .cap/config.local.toml; the build entry enforces
  // that all three resolve (cargo-UX #3).
  if ((out.package && out.workspace) || (out.bin && out.lib))
    return std::unexpected(invalid("incompatible selectors"));
  return out;
}

core::Result<std::vector<TargetId>>
select_build_targets(const workspace::Workspace &workspace,
                     const BuildOptions &options) {
  if (options.help)
    return std::unexpected(invalid("help does not select targets"));
  std::optional<std::string_view> name;
  if (options.package)
    name = *options.package;
  auto selected =
      workspace::select_packages(workspace, name, options.workspace);
  if (!selected)
    return std::unexpected(selected.error());
  std::vector<TargetId> targets;
  std::size_t next = 0;
  for (std::size_t i = 0; i < workspace.members.size(); ++i) {
    const auto &member = workspace.members[i];
    if (next == selected->size() || (*selected)[next].root != member.root)
      continue;
    ++next;
    if (!options.bin && member.manifest.library)
      targets.push_back({i, std::nullopt});
    if (!options.lib)
      for (std::size_t j = 0; j < member.manifest.bins.size(); ++j)
        if (!options.bin || member.manifest.bins[j].name == *options.bin)
          targets.push_back({i, j});
  }
  if (targets.empty())
    return std::unexpected(invalid("no matching build targets"));
  if (options.bin && targets.size() != 1)
    return std::unexpected(invalid("ambiguous binary: " + *options.bin));
  return targets;
}
} // namespace cap::cli
