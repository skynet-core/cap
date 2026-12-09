// cap-toolchain archive: the injected catalog/bundle source seam (T01
// "M0 archive source"). M0 sources are a local folder (plain absolute path
// or file:// URL); the identical verification pipeline runs unchanged when
// the same format is later served from the remote archive (no client
// change — a future HTTPS adapter implements the same interface).
// Missing/unreachable resources yield missing_resource diagnostics — never
// a silent fallthrough to the system toolchain.
module;

#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.toolchain.archive;

import cap.core.diagnostic;
import cap.core.filesystem;

export namespace cap::toolchain {

/// Narrow catalog/bundle source seam.
class IToolchainArchive {
public:
  virtual ~IToolchainArchive() = default;

  /// Fetch the exact catalog.toml bytes.
  /// @return core::Result<std::vector<std::byte>> — Owned bytes or a
  ///         diagnostic (missing_resource when absent/unreachable).
  virtual core::Result<std::vector<std::byte>> fetch_catalog() const = 0;

  /// Fetch the exact catalog.toml.minisig bytes.
  /// @return core::Result<std::vector<std::byte>> — Owned bytes or a
  ///         diagnostic.
  virtual core::Result<std::vector<std::byte>> fetch_signature() const = 0;

  /// Fetch a bundle archive by its catalog entry path (relative, safe).
  /// @param[in] entry_path const std::string& — Catalog `path` value.
  /// @return core::Result<std::vector<std::byte>> — Owned bytes or a
  ///         diagnostic.
  virtual core::Result<std::vector<std::byte>>
  fetch_bundle(const std::string &entry_path) const = 0;
};

/// Local-folder archive source (M0).
///
/// The root is a plain absolute directory path or a `file://` URL naming
/// one (normalized at construction; validated at fetch time with
/// invalid_input diagnostics). The filesystem adapter reference must outlive
/// the archive.
class LocalFolderArchive final : public IToolchainArchive {
public:
  /// Construct from a root path or file:// URL.
  /// @param[in] root std::string — Directory path (file:// prefix accepted
  ///        and stripped; trailing slashes trimmed).
  /// @param[in] filesystem const core::IFileSystem& — Read seam; must
  ///        outlive this object.
  /// @throws std::bad_alloc If path storage cannot allocate.
  LocalFolderArchive(std::string root, const core::IFileSystem &filesystem);

  core::Result<std::vector<std::byte>> fetch_catalog() const override;
  core::Result<std::vector<std::byte>> fetch_signature() const override;
  core::Result<std::vector<std::byte>>
  fetch_bundle(const std::string &entry_path) const override;

private:
  std::string root_;
  const core::IFileSystem &filesystem_;
};

} // namespace cap::toolchain

namespace cap::toolchain {
namespace {

/// Builds an invalid-input diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity invalid_input diagnostic.
core::Diagnostic archive_invalid(std::string message) {
  return {core::ErrorCode::invalid_input, core::Severity::error,
          std::move(message), {}, {}, {}};
}

/// Read one file through the seam, mapping a missing path to a
/// missing_resource diagnostic with the full path context.
/// @param[in] path const std::string& — File to read.
/// @param[in] filesystem const core::IFileSystem& — Read seam.
/// @return core::Result<std::vector<std::byte>> — Owned bytes or diagnostic.
core::Result<std::vector<std::byte>>
archive_read(const std::string &path, const core::IFileSystem &filesystem) {
  auto bytes = filesystem.read(path);
  if (!bytes)
    return std::unexpected(bytes.error());
  return std::move(*bytes);
}

/// Relative-path safety for bundle entries: non-empty, no leading '/', no
/// '..' component, no backslash, no NUL.
/// @param[in] s std::string_view — Candidate.
/// @return bool — True when safe.
bool archive_safe_path(std::string_view s) {
  if (s.empty() || s.front() == '/' || s.find('\\') != std::string_view::npos ||
      s.find('\0') != std::string_view::npos)
    return false;
  std::size_t pos = 0;
  while (pos <= s.size()) {
    const std::size_t slash = s.find('/', pos);
    const std::string_view part =
        s.substr(pos, slash == std::string_view::npos ? std::string_view::npos
                                                      : slash - pos);
    if (part == "..")
      return false;
    if (slash == std::string_view::npos)
      break;
    pos = slash + 1;
  }
  return true;
}

} // namespace

/// Validate the normalized root for a fetch.
/// @param[in] root const std::string& — Normalized root.
/// @return core::Result<std::string> — The root, or an invalid_input
///         diagnostic.
core::Result<std::string> archive_validate_root(const std::string &root) {
  if (root.empty() || root.front() != '/' ||
      root.find('\0') != std::string::npos)
    return std::unexpected(
        archive_invalid("archive root must be an absolute path"));
  return root;
}

LocalFolderArchive::LocalFolderArchive(std::string root,
                                       const core::IFileSystem &filesystem)
    : root_(std::move(root)), filesystem_(filesystem) {
  if (root_.starts_with("file://"))
    root_ = root_.substr(std::string_view("file://").size());
  while (root_.size() > 1 && root_.back() == '/')
    root_.pop_back();
}

core::Result<std::vector<std::byte>> LocalFolderArchive::fetch_catalog() const {
  auto root = archive_validate_root(root_);
  if (!root)
    return std::unexpected(root.error());
  return archive_read(*root + "/catalog.toml", filesystem_);
}

core::Result<std::vector<std::byte>>
LocalFolderArchive::fetch_signature() const {
  auto root = archive_validate_root(root_);
  if (!root)
    return std::unexpected(root.error());
  return archive_read(*root + "/catalog.toml.minisig", filesystem_);
}

core::Result<std::vector<std::byte>>
LocalFolderArchive::fetch_bundle(const std::string &entry_path) const {
  if (!archive_safe_path(entry_path))
    return std::unexpected(
        archive_invalid("unsafe bundle path: " + entry_path));
  auto root = archive_validate_root(root_);
  if (!root)
    return std::unexpected(root.error());
  return archive_read(*root + "/" + entry_path, filesystem_);
}

} // namespace cap::toolchain
