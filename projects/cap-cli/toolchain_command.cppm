// cap-cli toolchain command: `cap toolchain install|list` (M1 catalog CLI
// wiring, ADR-0028 §7). install fetches a signed catalog from a local
// archive folder, verifies the ed25519 signature against the EMBEDDED
// anchor (cap.toolchain.anchor), then fetches/verifies/installs every
// catalog entry into the content-addressed store via the frozen M0
// lifecycle (cap.toolchain.archive/catalog/store). list reports installed
// toolchains (digest + manifest identity).
//
// The core operations take the anchor, store root and tool paths as
// parameters (dependency-injected for tests); the CLI entry resolves them:
// anchor = embedded; store = --store → $CAP_TOOLCHAIN_STORE →
// $HOME/.cap/toolchains; tar/zstd = --tar/--zstd → /usr/bin defaults (the
// store runner uses an empty environment, so absolute paths are required).
module;

#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.cli.toolchain_command;

import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;
import cap.toolchain.anchor;
import cap.toolchain.archive;
import cap.toolchain.bundle;
import cap.toolchain.catalog;
import cap.toolchain.store;

export namespace cap::cli {

/// Owned report lines of a toolchain command invocation.
struct ToolchainCommandOutput {
  std::vector<std::string> lines;
};

/// Install every catalog entry of an archive folder into the store.
/// @param[in] archive_dir const std::string& — Local archive folder
///        (catalog.toml + catalog.toml.minisig + bundles).
/// @param[in] store_root const std::string& — Content-addressed store root
///        (created if missing).
/// @param[in] anchor std::span<const std::byte> — 32-byte trusted ed25519
///        public key; empty → invalid_input (fail closed).
/// @param[in] tar_tool, zstd_tool const std::string& — Absolute extraction
///        tool paths.
/// @param[in] filesystem const core::IFileSystem& — Byte IO seam.
/// @param[in] runner const core::IProcessRunner& — Extraction seam.
/// @param[in] io const cap::toolchain::IStoreIo& — Directory seam.
/// @return core::Result<ToolchainCommandOutput> — One "installed:" line per
///         entry, or the original diagnostic.
/// @throws std::bad_alloc If result storage cannot allocate.
core::Result<ToolchainCommandOutput> toolchain_install(
    const std::string &archive_dir, const std::string &store_root,
    std::span<const std::byte> anchor, const std::string &tar_tool,
    const std::string &zstd_tool, const core::IFileSystem &filesystem,
    const core::IProcessRunner &runner,
    const cap::toolchain::IStoreIo &io);

/// List installed toolchains (digest + manifest identity, sorted by digest).
/// @param[in] store_root const std::string& — Store root (may be absent).
/// @param[in] filesystem const core::IFileSystem& — Byte IO seam.
/// @param[in] io const cap::toolchain::IStoreIo& — Directory seam.
/// @return core::Result<ToolchainCommandOutput> — Report lines.
/// @throws std::bad_alloc If result storage cannot allocate.
core::Result<ToolchainCommandOutput> toolchain_list(
    const std::string &store_root, const core::IFileSystem &filesystem,
    const cap::toolchain::IStoreIo &io);

/// Runs the toolchain command.
/// @param[in] args std::span<const std::string_view> — Arguments after
///        "toolchain": install <archive-dir> | list, with [--store DIR],
///        [--tar PATH], [--zstd PATH].
/// @return core::Result<ToolchainCommandOutput> — Report or diagnostic.
/// @throws std::bad_alloc If result storage cannot allocate.
core::Result<ToolchainCommandOutput> run_toolchain_command(
    std::span<const std::string_view> args);

/// Return the toolchain command usage text without performing IO.
/// @return std::string_view — Static text valid for the process lifetime.
std::string_view toolchain_help();

} // namespace cap::cli

namespace cap::cli {
namespace {

/// Builds an invalid-input diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity invalid_input diagnostic.
core::Diagnostic toolchain_cmd_invalid(std::string message) {
  return {core::ErrorCode::invalid_input, core::Severity::error,
          std::move(message), {}, {}, {}};
}

/// Resolve the store root: explicit flag → $CAP_TOOLCHAIN_STORE →
/// $HOME/.cap/toolchains.
/// @param[in] flag const std::string* — --store value, when given.
/// @return core::Result<std::string> — Absolute store root or diagnostic.
core::Result<std::string> resolve_store_root(const std::string *flag) {
  if (flag != nullptr && !flag->empty())
    return *flag;
  if (const char *env = std::getenv("CAP_TOOLCHAIN_STORE");
      env != nullptr && *env != '\0')
    return std::string(env);
  if (const char *home = std::getenv("HOME"); home != nullptr && *home != '\0')
    return std::string(home) + "/.cap/toolchains";
  return std::unexpected(toolchain_cmd_invalid(
      "no store root: pass --store DIR or set CAP_TOOLCHAIN_STORE or HOME"));
}

/// Read + parse the manifest.toml of one installed entry.
/// @param[in] root const std::string& — Installed toolchain root.
/// @param[in] filesystem const core::IFileSystem& — Byte IO seam.
/// @return std::string — One report line.
std::string list_entry_line(const std::string &root,
                            const core::IFileSystem &filesystem) {
  auto bytes = filesystem.read(root + "/manifest.toml");
  const std::string digest = root.substr(root.rfind('/') + 1);
  if (!bytes)
    return digest + "  (unreadable manifest)";
  std::string text(reinterpret_cast<const char *>(bytes->data()),
                   bytes->size());
  auto manifest = cap::toolchain::parse_bundle_manifest(
      text, root + "/manifest.toml");
  if (!manifest)
    return digest + "  (invalid manifest)";
  return digest + "  " + manifest->family + " " + manifest->version + " " +
         manifest->target + "  " + root;
}

/// Resolve a user-supplied path: canonical when it exists, absolute
/// otherwise (relative argv paths are user-friendly; the archive adapter
/// and the store require absolute paths).
/// @param[in] p const std::string& — Path.
/// @return std::string — Resolved path.
std::string resolve_path(const std::string &p) {
  std::error_code ec;
  const auto canonical = std::filesystem::canonical(p, ec);
  if (!ec)
    return canonical.string();
  return std::filesystem::absolute(p).string();
}

} // namespace

core::Result<ToolchainCommandOutput> toolchain_install(
    const std::string &archive_dir, const std::string &store_root,
    std::span<const std::byte> anchor, const std::string &tar_tool,
    const std::string &zstd_tool, const core::IFileSystem &filesystem,
    const core::IProcessRunner &runner,
    const cap::toolchain::IStoreIo &io) {
  if (anchor.empty() || anchor.size() % 32 != 0)
    return std::unexpected(toolchain_cmd_invalid(
        "no trust anchor: this cap build has no embedded toolchain anchor "
        "(build with .bootstrap/toolchain-keys/anchor.pub present)"));
  cap::toolchain::LocalFolderArchive archive(archive_dir, filesystem);
  auto catalog_bytes = archive.fetch_catalog();
  if (!catalog_bytes)
    return std::unexpected(catalog_bytes.error());
  auto sig_bytes = archive.fetch_signature();
  if (!sig_bytes)
    return std::unexpected(sig_bytes.error());
  const std::string sig_text(reinterpret_cast<const char *>(sig_bytes->data()),
                             sig_bytes->size());
  const std::span<const std::byte> catalog_span(
      catalog_bytes->data(), catalog_bytes->size());
  auto verified = cap::toolchain::verify_catalog_signature(
      catalog_span, sig_text, anchor);
  if (!verified)
    return std::unexpected(verified.error());
  auto catalog = cap::toolchain::parse_catalog(
      std::string_view(reinterpret_cast<const char *>(catalog_bytes->data()),
                       catalog_bytes->size()),
      "catalog.toml");
  if (!catalog)
    return std::unexpected(catalog.error());
  if (catalog->entries.empty())
    return std::unexpected(toolchain_cmd_invalid(
        "catalog has no toolchain entries"));

  ToolchainCommandOutput out;
  for (const auto &entry : catalog->entries) {
    auto bundle = archive.fetch_bundle(entry.path);
    if (!bundle)
      return std::unexpected(bundle.error());
    auto installed = cap::toolchain::install_verified_bundle(
        store_root, std::span<const std::byte>(bundle->data(), bundle->size()),
        entry.sha256, tar_tool, zstd_tool, filesystem, runner, io);
    if (!installed)
      return std::unexpected(installed.error());
    out.lines.push_back("installed: " + entry.id + " " + installed->digest +
                        " " + installed->root);
  }
  return out;
}

core::Result<ToolchainCommandOutput> toolchain_list(
    const std::string &store_root, const core::IFileSystem &filesystem,
    const cap::toolchain::IStoreIo &io) {
  ToolchainCommandOutput out;
  out.lines.push_back("store: " + store_root);
  if (!io.exists(store_root)) {
    out.lines.push_back("(no toolchains installed)");
    return out;
  }
  auto listing = io.list_tree(store_root);
  if (!listing)
    return std::unexpected(listing.error());
  std::vector<std::string> digests;
  for (const auto &entry : listing.value()) {
    // Top-level directories only (the store's content-addressed entries).
    const std::string rel = entry.path.substr(store_root.size() + 1);
    if (entry.is_dir && rel.find('/') == std::string::npos &&
        !rel.starts_with(".staging-"))
      digests.push_back(entry.path);
  }
  // list_tree returns sorted paths; digests inherit that order.
  for (const auto &root : digests)
    out.lines.push_back(list_entry_line(root, filesystem));
  if (digests.empty())
    out.lines.push_back("(no toolchains installed)");
  return out;
}

core::Result<ToolchainCommandOutput> run_toolchain_command(
    std::span<const std::string_view> args) {
  if (args.empty())
    return std::unexpected(toolchain_cmd_invalid(
        "expected 'cap toolchain install <archive-dir>' or "
        "'cap toolchain list'; try 'cap toolchain --help'"));
  const std::string_view subcommand = args[0];
  std::string archive_dir;
  std::optional<std::string> store_flag;
  std::string tar_tool = "/usr/bin/tar";
  std::string zstd_tool = "/usr/bin/zstd";
  bool have_positional = false;
  // args[0] is the subcommand; flags/positionals start at args[1].
  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (arg == "--store") {
      if (++i == args.size() || args[i].empty())
        return std::unexpected(
            toolchain_cmd_invalid("missing or invalid value: --store"));
      store_flag = std::string(args[i]);
      continue;
    }
    if (arg == "--tar") {
      if (++i == args.size() || args[i].empty())
        return std::unexpected(
            toolchain_cmd_invalid("missing or invalid value: --tar"));
      tar_tool = std::string(args[i]);
      continue;
    }
    if (arg == "--zstd") {
      if (++i == args.size() || args[i].empty())
        return std::unexpected(
            toolchain_cmd_invalid("missing or invalid value: --zstd"));
      zstd_tool = std::string(args[i]);
      continue;
    }
    if (!arg.empty() && arg.front() == '-')
      return std::unexpected(
          toolchain_cmd_invalid("unknown flag: " + std::string(arg)));
    if (have_positional)
      return std::unexpected(
          toolchain_cmd_invalid("unexpected argument: " + std::string(arg)));
    if (subcommand != "install")
      return std::unexpected(toolchain_cmd_invalid(
          "toolchain " + std::string(subcommand) +
          " takes no arguments; try 'cap toolchain --help'"));
    archive_dir = std::string(arg);
    have_positional = true;
  }

  core::LocalFileSystem filesystem;
  core::LocalProcessRunner runner;
  cap::toolchain::LocalStoreIo io;

  if (subcommand == "list") {
    auto root = resolve_store_root(store_flag ? &*store_flag : nullptr);
    if (!root)
      return std::unexpected(root.error());
    return toolchain_list(resolve_path(*root), filesystem, io);
  }
  if (subcommand == "install") {
    if (!have_positional)
      return std::unexpected(toolchain_cmd_invalid(
          "install requires <archive-dir>; try 'cap toolchain --help'"));
    auto root = resolve_store_root(store_flag ? &*store_flag : nullptr);
    if (!root)
      return std::unexpected(root.error());
    return toolchain_install(resolve_path(archive_dir), resolve_path(*root),
                             cap::toolchain::embedded_anchors(), tar_tool,
                             zstd_tool, filesystem, runner, io);
  }
  return std::unexpected(toolchain_cmd_invalid(
      "unknown toolchain subcommand: " + std::string(subcommand) +
      "; expected install or list"));
}

std::string_view toolchain_help() {
  return "Manage cap's verified toolchain store (ADR-0028):\n"
         "\n"
         "Usage: cap toolchain install <archive-dir> [--store DIR] "
         "[--tar PATH] [--zstd PATH]\n"
         "       cap toolchain list [--store DIR]\n"
         "\n"
         "  install  Verify the signed catalog (embedded ed25519 anchor),\n"
         "           then fetch + verify + install every entry into the\n"
         "           content-addressed store.\n"
         "  list     Report installed toolchains (digest + identity).\n"
         "  --store DIR   Store root (default: CAP_TOOLCHAIN_STORE, else\n"
         "                ~/.cap/toolchains).\n"
         "  --tar/--zstd  Absolute extraction tools (default /usr/bin).\n"
         "\n"
         "The trust anchor is embedded at build time; a build without it\n"
         "refuses to install (fail closed).\n";
}

} // namespace cap::cli
