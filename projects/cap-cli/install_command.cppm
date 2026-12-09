// cap-cli install command: `cap install` (G4 Fixture 5).
// Normative contract: projects/cap-cli/CONTRACTS.md ("Frozen G4 slice —
// install command", 2026-12-08). Extracts the install-specific flags,
// builds through cap.cli.standalone, then publishes every binary target
// into <root>/bin/<name> with staged validation and byte-identity
// verification. Root precedence: --root → CAP_INSTALL_ROOT → $HOME/.local.
module;

#include <cstdlib>
#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <unistd.h>

export module cap.cli.install_command;

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.core.stop_token;
import cap.cli.standalone;

export namespace cap::cli {

/// Owned result of one `cap install` invocation.
struct InstallCommandOutput {
  /// std::vector<std::string> — One report line per installed binary
  /// ("installed: <dest>") or the no-binaries note.
  std::vector<std::string> lines;
  /// std::vector<std::string> — The built artifact path per installed
  /// binary, parallel to the `installed:` lines (CONTRACTS.md install
  /// slice amendment 2026-12-09); empty for the help/no-binaries
  /// reports.
  std::vector<std::string> sources;
};

/// Runs the install command.
/// @param[in] args std::span<const std::string_view> — Command arguments
///        after "install" (--standalone optional no-value; --root DIR
///        optional; all other arguments pass through to the build).
/// @return core::Result<InstallCommandOutput> — The report or a
///         diagnostic.
/// @throws std::bad_alloc If constructing results fails.
/// @throws std::length_error If owned storage exceeds its maximum size.
/// @throws std::filesystem::filesystem_error If path operations throw.
core::Result<InstallCommandOutput> run_install_command(
    std::span<const std::string_view> args,
    const core::StopToken *stop = nullptr);

} // namespace cap::cli

namespace cap::cli {
namespace {

/// Builds an invalid-input diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity invalid_input diagnostic.
core::Diagnostic install_invalid(std::string message) {
  return {core::ErrorCode::invalid_input, core::Severity::error,
          std::move(message), {}, {}, {}};
}

} // namespace

core::Result<InstallCommandOutput> run_install_command(
    std::span<const std::string_view> args, const core::StopToken *stop) {
  // 1. Extract the install-specific flags; everything else passes
  //    through to the build parser unchanged.
  std::optional<std::string> root_flag;
  bool standalone_seen = false;
  std::vector<std::string> passthrough;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const auto flag = args[i];
    if (flag == "--standalone") {
      if (standalone_seen)
        return std::unexpected(install_invalid("repeated flag: --standalone"));
      standalone_seen = true;
      continue;
    }
    if (flag == "--root") {
      if (root_flag)
        return std::unexpected(install_invalid("repeated flag: --root"));
      if (++i == args.size() || args[i].empty() ||
          args[i].find('\0') != std::string_view::npos)
        return std::unexpected(
            install_invalid("missing or invalid value: --root"));
      root_flag = std::string(args[i]);
      continue;
    }
    passthrough.push_back(std::string(flag));
  }

  // 2. Build (the full pipeline; --help passes through untouched).
  std::vector<std::string_view> build_views;
  build_views.reserve(passthrough.size());
  for (const auto &arg : passthrough)
    build_views.emplace_back(arg);
  auto built = run_standalone(build_views, stop);
  if (!built)
    return std::unexpected(built.error());
  InstallCommandOutput output;
  if (!built->help.empty()) {
    output.lines.emplace_back(built->help);
    return output;
  }

  // 3. Root precedence: --root → CAP_INSTALL_ROOT → $HOME/.local.
  std::string root;
  if (root_flag && !root_flag->empty())
    root = *root_flag;
  if (root.empty())
    if (const char *env = std::getenv("CAP_INSTALL_ROOT"); env && *env)
      root = env;
  if (root.empty())
    if (const char *home = std::getenv("HOME"); home && *home)
      root = std::string(home) + "/.local";
  if (root.empty())
    return std::unexpected(install_invalid(
        "no install root: pass --root DIR or set CAP_INSTALL_ROOT or HOME"));

  // 4. Collect the binary targets (libraries are deferred scope).
  std::vector<const BuiltArtifact *> binaries;
  std::set<std::string> names;
  for (const auto &artifact : built->built) {
    if (artifact.library)
      continue;
    if (!names.insert(artifact.name).second)
      return std::unexpected(install_invalid(
          "duplicate install name: " + artifact.name));
    binaries.push_back(&artifact);
  }
  if (binaries.empty()) {
    output.lines.emplace_back("(no installable binaries)");
    return output;
  }

  namespace fs = std::filesystem;
  const std::string bin_dir = root + "/bin";
  std::error_code ec;
  fs::create_directories(bin_dir, ec);
  if (ec)
    return std::unexpected(
        install_invalid("cannot create install bin directory: " + ec.message()));

  // 5. Destination pre-checks before anything is staged or moved.
  for (const auto *binary : binaries) {
    const std::string dest = bin_dir + "/" + binary->name;
    std::error_code type_ec;
    const auto status = fs::symlink_status(dest, type_ec);
    if (!type_ec && status.type() != fs::file_type::not_found &&
        !fs::is_regular_file(status))
      return std::unexpected(install_invalid(
          "install destination is not a regular file: " + dest));
  }

  // 6. Stage and validate every binary under a fresh staging directory.
  std::string staging_template = root + "/.cap-install-staging-XXXXXX";
  std::vector<char> staging_buffer(staging_template.begin(),
                                   staging_template.end());
  staging_buffer.push_back('\0');
  if (::mkdtemp(staging_buffer.data()) == nullptr)
    return std::unexpected(install_invalid(
        "cannot create the install staging directory"));
  const std::string staging = staging_buffer.data();
  struct Staged {
    std::string name;
    std::string staged_path;
    std::string dest;
    std::string source;
  };
  std::vector<Staged> staged;
  core::LocalFileSystem filesystem;
  auto cleanup_and_fail = [&staging](core::Diagnostic diagnostic) {
    std::error_code remove_ec;
    fs::remove_all(staging, remove_ec);
    return std::unexpected<core::Diagnostic>(std::move(diagnostic));
  };
  for (const auto *binary : binaries) {
    auto bytes = filesystem.read(binary->path);
    if (!bytes)
      return cleanup_and_fail(bytes.error());
    if (bytes->empty())
      return cleanup_and_fail(
          install_invalid("built artifact is empty: " + binary->path));
    const auto expected = core::Digest::from_bytes(*bytes).hex();
    const std::string staged_path = staging + "/" + binary->name;
    auto written = filesystem.write_atomic(staged_path, *bytes);
    if (!written)
      return cleanup_and_fail(written.error());
    std::error_code perm_ec;
    fs::permissions(staged_path, fs::perms::owner_exec | fs::perms::group_exec |
                                       fs::perms::others_exec,
                    fs::perm_options::add, perm_ec);
    if (perm_ec)
      return cleanup_and_fail(install_invalid("cannot mark the staged file "
                                             "executable: " +
                                             perm_ec.message()));
    auto verified = filesystem.read(staged_path);
    if (!verified)
      return cleanup_and_fail(verified.error());
    if (core::Digest::from_bytes(*verified).hex() != expected)
      return cleanup_and_fail(
          install_invalid("staged bytes differ from the built artifact: " +
                          binary->path));
    staged.push_back(
        Staged{binary->name, staged_path, bin_dir + "/" + binary->name,
               binary->path});
  }

  // 7. All validations passed: move into place (same filesystem: atomic).
  for (const auto &item : staged) {
    fs::rename(item.staged_path, item.dest, ec);
    if (ec)
      return cleanup_and_fail(
          install_invalid("cannot install " + item.name + ": " + ec.message()));
    output.lines.push_back("installed: " + item.dest);
    output.sources.push_back(item.source);
  }
  std::error_code remove_ec;
  fs::remove_all(staging, remove_ec);
  return output;
}

} // namespace cap::cli
