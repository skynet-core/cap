// cap-toolchain provision: M2 auto-provisioning — on-demand fetch of a
// pinned toolchain (ADR-0028 §1: "A requested toolchain that is not
// installed is auto-provisioned (installed on demand), matching rustup
// ergonomics").
//
// provision_pinned fetches the signed catalog from an archive source,
// verifies the ed25519 signature against the injected anchor, locates the
// entry matching the pinned identity, and installs it through the frozen
// M0 lifecycle (cap.toolchain.archive/catalog/store). Every verification
// step is identical to `cap toolchain install`; only the trigger differs
// (a missing pin resolution instead of an explicit command). Fail-closed:
// no anchor, no match, or any verification failure aborts the provision.
module;

#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

export module cap.toolchain.provision;

import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;
import cap.toolchain.archive;
import cap.toolchain.catalog;
import cap.toolchain.store;

export namespace cap::toolchain {

/// Auto-provision the toolchain matching an identity from an archive
/// source, then return the installed selection.
/// @param[in] archive_dir const std::string& — Local archive folder
///        (catalog.toml + catalog.toml.minisig + bundles).
/// @param[in] store_root const std::string& — Content-addressed store root
///        (created if missing).
/// @param[in] family, version, target std::string_view — Pinned identity
///        to locate in the catalog.
/// @param[in] anchor std::span<const std::byte> — 32-byte trusted ed25519
///        public key; empty → invalid_input (fail closed).
/// @param[in] tar_tool, zstd_tool const std::string& — Absolute extraction
///        tool paths (the runner environment is empty).
/// @param[in] filesystem const core::IFileSystem& — Byte IO seam.
/// @param[in] runner const core::IProcessRunner& — Extraction seam.
/// @param[in] io const IStoreIo& — Directory seam.
/// @return core::Result<SelectedToolchain> — The installed selection, or a
///         diagnostic (integrity_failure on any verification failure,
///         missing_resource when the catalog has no matching entry,
///         invalid_input on grammar/tool-path violations).
/// @throws std::bad_alloc If provisioning storage cannot allocate.
core::Result<SelectedToolchain> provision_pinned(
    const std::string &archive_dir, const std::string &store_root,
    std::string_view family, std::string_view version,
    std::string_view target, std::span<const std::byte> anchor,
    const std::string &tar_tool, const std::string &zstd_tool,
    const core::IFileSystem &filesystem, const core::IProcessRunner &runner,
    const IStoreIo &io);

} // namespace cap::toolchain

namespace cap::toolchain {
namespace {

/// Builds an invalid-input diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity invalid_input diagnostic.
core::Diagnostic provision_invalid(std::string message) {
  return {core::ErrorCode::invalid_input, core::Severity::error,
          std::move(message), {}, {}, {}};
}

} // namespace

core::Result<SelectedToolchain> provision_pinned(
    const std::string &archive_dir, const std::string &store_root,
    std::string_view family, std::string_view version,
    std::string_view target, std::span<const std::byte> anchor,
    const std::string &tar_tool, const std::string &zstd_tool,
    const core::IFileSystem &filesystem, const core::IProcessRunner &runner,
    const IStoreIo &io) {
  if (anchor.size() != 32)
    return std::unexpected(provision_invalid(
        "no trust anchor: cannot verify the archive catalog"));
  if (archive_dir.empty() || archive_dir.front() != '/' ||
      archive_dir.find('\0') != std::string::npos)
    return std::unexpected(
        provision_invalid("archive dir must be an absolute path"));

  const std::string identity =
      std::string(family) + " " + std::string(version) + " " +
      std::string(target);

  LocalFolderArchive archive(archive_dir, filesystem);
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

  auto verified = verify_catalog_signature(catalog_span, sig_text, anchor);
  if (!verified)
    return std::unexpected(verified.error());
  auto catalog = parse_catalog(
      std::string_view(reinterpret_cast<const char *>(catalog_bytes->data()),
                       catalog_bytes->size()),
      "catalog.toml");
  if (!catalog)
    return std::unexpected(catalog.error());

  const CatalogEntry *match = nullptr;
  std::string available;
  for (const auto &entry : catalog->entries) {
    if (!available.empty())
      available += ", ";
    available += entry.id;
    if (entry.family == family && entry.version == version &&
        entry.target == target)
      match = &entry;
  }
  if (match == nullptr)
    return std::unexpected(core::Diagnostic{
        core::ErrorCode::missing_resource, core::Severity::error,
        "archive " + archive_dir + " has no entry for pinned toolchain " +
            identity + "; catalog contains: " +
            (available.empty() ? std::string("(none)") : available),
        {}, {}, {}});

  auto bundle = archive.fetch_bundle(match->path);
  if (!bundle)
    return std::unexpected(bundle.error());
  auto installed = install_verified_bundle(
      store_root, std::span<const std::byte>(bundle->data(), bundle->size()),
      match->sha256, tar_tool, zstd_tool, filesystem, runner, io);
  if (!installed)
    return std::unexpected(installed.error());

  SelectedToolchain out;
  out.digest = installed->digest;
  out.root = installed->root;
  out.cc = installed->root + "/bin/cc";
  out.cxx = installed->root + "/bin/cxx";
  out.ar = installed->root + "/bin/ar";
  return out;
}

} // namespace cap::toolchain
