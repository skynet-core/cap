// cap-sources: source acquisition for resolved dependencies.
// Normative contract: projects/cap-sources/CONTRACTS.md ("Frozen G2
// slice — source adapters and fetch pipeline", 2026-12-08).
// This slice: the injected ISourceFetcher interface and the path source
// (workspace containment + exact member-manifest digest, the lock
// checksum input). Git and registry fetchers arrive in later G2 slices;
// this slice reports them as unsupported_capability. Tree digests for the
// content-addressed store arrive with the G3 cache integration.
module;

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.sources;

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.core.stop_token;

export namespace cap::sources {

using cap::core::Diagnostic;
using cap::core::ErrorCode;
using cap::core::Result;
using cap::core::Severity;

/// Source pin kinds acquirable by a fetcher.
///
/// Workspace members live in the workspace tree and are not fetched;
/// their digests are computed by the same path machinery.
enum class SourcePinKind {
  /// Workspace-relative directory (declared path pin).
  Path,
  /// Git url + declared rev (fetcher: later G2 slice).
  Git,
  /// Registry name + resolved version (fetcher: later G2 slice).
  Registry,
};

/// One source pin of a resolved dependency.
struct SourcePin {
  /// Pin kind.
  SourcePinKind kind = SourcePinKind::Path;
  /// Declared workspace-relative directory (Path).
  std::string path;
  /// Git url (Git).
  std::string git_url;
  /// Declared git rev (Git).
  std::string git_rev;
  /// Registry name (Registry).
  std::string registry;
  /// Resolved version (Registry).
  std::string version;
};

/// One fetch request: dependency identity plus its source pin.
struct FetchRequest {
  /// Declared dependency name (appears in diagnostics).
  std::string name;
  /// Source pin to acquire.
  SourcePin pin;
};

/// Verified fetch outcome.
struct FetchResult {
  /// SHA-256 of the exact member manifest bytes (the lock `checksum`
  /// input for path sources; ADR-0020 checksum rule).
  cap::core::Digest manifest_digest;
};

/// Fetches one resolved dependency and returns its verified digest.
///
/// Implementations are injected (no hidden globals); fetches verify their
/// content before the artifact counts as available. StopToken cancellation
/// is honored at entry (and, for process-based fetchers, mid-operation).
class ISourceFetcher {
public:
  /// Destroys the interface object.
  /// @return No value.
  virtual ~ISourceFetcher() = default;

  /// Fetches the pinned source of \p request.
  /// @param[in] request Fetch request; borrowed for the call.
  /// @param[in] stop Cancellation token; observed at entry.
  /// @return Result<FetchResult> The verified digest, or invalid_input /
  ///         missing_resource / unsupported_capability / integrity_failure
  ///         / cancellation with a stable reason naming the dependency.
  /// @throws std::bad_alloc, std::length_error While building the result.
  virtual Result<FetchResult>
  fetch(const FetchRequest &request, const cap::core::StopToken &stop) const = 0;
};

/// Path source fetcher: workspace containment plus the exact member
/// manifest digest.
///
/// The declared path must be workspace-relative with valid components
/// (no empty, `.`, `..`, leading/trailing separators); the canonicalized
/// member directory must remain inside the canonicalized workspace root
/// (an escaping symlink is an integrity failure — ADR-0020 fails closed).
/// The manifest digest is SHA-256 over the exact bytes of
/// `<member>/cap.toml` read through the injected filesystem.
class PathSourceFetcher final : public ISourceFetcher {
public:
  /// Binds the fetcher to a filesystem adapter and workspace root.
  /// @param[in] fs Injected filesystem adapter; borrowed for the fetcher's
  ///        lifetime and must outlive it.
  /// @param[in] root Workspace root path (may be relative; canonicalized
  ///        per fetch).
  PathSourceFetcher(const cap::core::IFileSystem &fs, std::string root)
      : fs_(&fs), root_(std::move(root)) {}

  /// Fetches the path pin: validates containment and returns the exact
  /// member manifest digest.
  /// @param[in] request Fetch request with a Path pin.
  /// @param[in] stop Cancellation token; observed at entry.
  /// @return Result<FetchResult> The verified manifest digest, or the
  ///         documented diagnostics. Git/Registry pins are
  ///         unsupported_capability in this slice.
  /// @throws std::bad_alloc, std::length_error While building the result.
  Result<FetchResult>
  fetch(const FetchRequest &request,
        const cap::core::StopToken &stop) const override;

private:
  /// Borrowed filesystem adapter.
  const cap::core::IFileSystem *fs_;
  /// Borrowed workspace root.
  std::string root_;
};

} // namespace cap::sources

namespace cap::sources::detail {

/// Builds a failed value result carrying one diagnostic.
/// @tparam T Result value type.
/// @param[in] code Diagnostic error code.
/// @param[in] message Stable reason text.
/// @param[in] fix One-line remedy.
/// @return Result<T> Failed result carrying the diagnostic.
template <typename T>
Result<T> source_error(ErrorCode code, std::string message, std::string fix) {
  Diagnostic d;
  d.code = code;
  d.severity = Severity::error;
  d.message = std::move(message);
  d.remediation = std::move(fix);
  return std::unexpected<Diagnostic>(std::move(d));
}

/// True when the declared workspace-relative path has valid components:
/// nonempty, no leading/trailing '/', no empty, '.' or '..' components.
/// @param[in] path Candidate relative path.
/// @return bool True when the grammar holds.
inline bool valid_relative_path(std::string_view path) noexcept {
  if (path.empty() || path.front() == '/' || path.back() == '/')
    return false;
  std::size_t start = 0;
  while (start < path.size()) {
    const std::size_t slash = path.find('/', start);
    const std::size_t end =
        slash == std::string_view::npos ? path.size() : slash;
    const std::string_view component = path.substr(start, end - start);
    if (component.empty() || component == "." || component == "..")
      return false;
    start = (slash == std::string_view::npos) ? path.size() : slash + 1;
  }
  return true;
}

} // namespace cap::sources::detail

namespace cap::sources {

Result<FetchResult>
PathSourceFetcher::fetch(const FetchRequest &request,
                         const cap::core::StopToken &stop) const {
  if (stop.is_stop_requested())
    return detail::source_error<FetchResult>(
        ErrorCode::cancellation,
        "fetch cancelled for dependency " + request.name,
        "clear the stop request and retry");
  if (request.pin.kind != SourcePinKind::Path)
    return detail::source_error<FetchResult>(
        ErrorCode::unsupported_capability,
        "git/registry fetchers arrive in later G2 slices (dependency " +
            request.name + ")",
        "use a path pin with this fetcher");
  if (!detail::valid_relative_path(request.pin.path))
    return detail::source_error<FetchResult>(
        ErrorCode::invalid_input,
        "workspace-relative path malformed for dependency " + request.name,
        "use /-separated components without empty, . or .. entries");

  auto root = fs_->canonicalize(root_);
  if (!root)
    return std::unexpected<Diagnostic>(root.error());
  const std::string canonical_root = *root;

  auto member = fs_->canonicalize(canonical_root + "/" + request.pin.path);
  if (!member)
    return detail::source_error<FetchResult>(
        ErrorCode::missing_resource,
        "member directory not found for dependency " + request.name,
        "declare an existing workspace-relative directory");
  if (member->size() <= canonical_root.size() ||
      member->compare(0, canonical_root.size(), canonical_root) != 0 ||
      (*member)[canonical_root.size()] != '/')
    return detail::source_error<FetchResult>(
        ErrorCode::integrity_failure,
        "member path escapes the workspace root for dependency " +
            request.name,
        "the declared path resolves outside the workspace; remove the "
        "aliasing symlink or declaration");

  auto manifest =
      fs_->read(*member + "/cap.toml");
  if (!manifest)
    return std::unexpected<Diagnostic>(manifest.error());

  FetchResult result;
  result.manifest_digest = cap::core::Digest::from_bytes(*manifest);
  return result;
}

} // namespace cap::sources
