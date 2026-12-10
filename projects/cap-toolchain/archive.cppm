// cap-toolchain archive: the injected catalog/bundle source seam (T01
// "M0 archive source"). M0 sources are a local folder (plain absolute path
// or file:// URL); the identical verification pipeline runs unchanged when
// the same format is later served from the remote archive (no client
// change — a future HTTPS adapter implements the same interface).
// Missing/unreachable resources yield missing_resource diagnostics — never
// a silent fallthrough to the system toolchain.
module;

#include <cstddef>
#include <chrono>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.toolchain.archive;

import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;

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

/// HTTP(S) remote archive source: fetches the catalog, signature and
/// bundles from a remote base URL through the curl CLI. Bytes are captured
/// from curl's stdout (the runner's capture is binary-safe), so no temp
/// files are needed; curl `--fail` maps HTTP >= 400 to a nonzero exit
/// (surfaced as a transient_io diagnostic). The runner and curl references
/// must outlive this object.
///
/// shortcut: the bundle is fully buffered in memory (stdout capture, then
/// install); stream to a file instead if remote archives ever serve
/// multi-GB toolchains.
class HttpArchive final : public IToolchainArchive {
public:
  /// Construct from a remote base URL (http:// or https://).
  /// @param[in] base_url std::string — Remote archive base (trailing
  ///        slashes trimmed; each resource is fetched as base + "/" + path).
  /// @param[in] runner const core::IProcessRunner& — curl process seam; must
  ///        outlive this object.
  /// @param[in] curl_binary std::string — Trusted absolute curl path.
  /// @throws std::bad_alloc If storage cannot allocate.
  HttpArchive(std::string base_url, const core::IProcessRunner &runner,
              std::string curl_binary);

  core::Result<std::vector<std::byte>> fetch_catalog() const override;
  core::Result<std::vector<std::byte>> fetch_signature() const override;
  core::Result<std::vector<std::byte>>
  fetch_bundle(const std::string &entry_path) const override;

private:
  /// Download one URL through curl and return its stdout bytes.
  /// @param[in] url const std::string& — Full resource URL.
  /// @return core::Result<std::vector<std::byte>> — The bytes, or a
  ///         diagnostic (invalid_input for a non-http(s) URL, transient_io
  ///         for a download failure).
  core::Result<std::vector<std::byte>>
  fetch_url(const std::string &url) const;

  std::string base_url_;
  const core::IProcessRunner &runner_;
  std::string curl_;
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

HttpArchive::HttpArchive(std::string base_url,
                         const core::IProcessRunner &runner,
                         std::string curl_binary)
    : base_url_(std::move(base_url)), runner_(runner),
      curl_(std::move(curl_binary)) {
  while (base_url_.size() > 1 && base_url_.back() == '/')
    base_url_.pop_back();
}

core::Result<std::vector<std::byte>>
HttpArchive::fetch_url(const std::string &url) const {
  if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0)
    return std::unexpected(archive_invalid(
        "remote archive URL must be http:// or https://: " + url));
  core::ProcessSpec spec;
  spec.argv = {curl_, "--fail", "--silent", "--show-error", "--location",
               "--max-time", "300", url};
  // CURL_CA_BUNDLE lets an operator point curl at the CA that signs a
  // private/self-signed archive server's TLS cert (the server's ed25519
  // catalog signature is validated separately against cap's embedded
  // trusted-anchor list; this is transport trust only).
  spec.env_allowlist = {"PATH", "HOME", "CURL_CA_BUNDLE"};
  spec.timeout = std::chrono::milliseconds(310000);
  auto result = runner_.run(spec);
  if (!result)
    return std::unexpected(result.error());
  if (result->exit_code != 0 || result->timed_out)
    return std::unexpected(core::Diagnostic{
        core::ErrorCode::transient_io, core::Severity::error,
        "remote archive download failed (curl exit " +
            std::to_string(result->exit_code) + "): " + url,
        {}, {}, {}});
  std::vector<std::byte> bytes(result->stdout_text.size());
  for (std::size_t i = 0; i < bytes.size(); ++i)
    bytes[i] = static_cast<std::byte>(
        static_cast<unsigned char>(result->stdout_text[i]));
  return bytes;
}

core::Result<std::vector<std::byte>> HttpArchive::fetch_catalog() const {
  return fetch_url(base_url_ + "/catalog.toml");
}

core::Result<std::vector<std::byte>> HttpArchive::fetch_signature() const {
  return fetch_url(base_url_ + "/catalog.toml.minisig");
}

core::Result<std::vector<std::byte>>
HttpArchive::fetch_bundle(const std::string &entry_path) const {
  if (!archive_safe_path(entry_path))
    return std::unexpected(
        archive_invalid("unsafe bundle path: " + entry_path));
  return fetch_url(base_url_ + "/" + entry_path);
}

} // namespace cap::toolchain
