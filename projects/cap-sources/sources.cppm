// cap-sources: source acquisition for resolved dependencies.
// Normative contract: projects/cap-sources/CONTRACTS.md ("Frozen G2
// slice — source adapters and fetch pipeline", 2026-12-08; fetch_async
// refinement and tree digest v1 recorded there).
// This slice: the injected awaitable ISourceFetcher interface, the path
// source (workspace containment + exact member-manifest digest, the lock
// checksum input) and the canonical tree digest v1. Git and registry
// fetchers arrive in later G2 slices; this slice reports them as
// unsupported_capability.
module;

#include <algorithm>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

export module cap.sources;

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.core.stop_token;
import cap.core.sync;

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

namespace detail {

/// One in-flight fetch operation's shared completion state.
///
/// The owner (fetcher call) publishes result, then completed (release),
/// then flag.notify(); the awaitable consumes the handoff through the
/// lock-free EventFlag protocol.
struct FetchSession {
  /// True once result holds the final outcome.
  std::atomic<bool> completed{false};
  /// Final outcome; written before completed.
  Result<FetchResult> result;
  /// Completion handoff (lock-free park/unpark).
  cap::core::EventFlag flag;
};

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

/// Appends \p value as 8 little-endian bytes.
/// @param[in,out] out Destination buffer.
/// @param[in] value Value to encode.
inline void append_u64_le(std::vector<std::byte> &out,
                          std::uint64_t value) {
  for (int shift = 0; shift < 8; shift += 1)
    out.push_back(static_cast<std::byte>(
        static_cast<unsigned char>((value >> (8 * shift)) & 0xFFu)));
}

} // namespace detail

/// Single-use awaitable yielding the result of one fetch_async operation.
///
/// Completes when the operation published its outcome. Callers that are
/// not coroutines may poll await_ready() and take the result with
/// await_resume(); the owner must not destroy the operation while an
/// underlying detached waiter might still be unwinding (the G3 executor
/// owns that quiescence; G2 tests retain awaitables until exit).
class FetchAwaitable {
public:
  /// Ready when the operation already completed.
  /// @return bool \c true when \c await_resume may run immediately.
  [[nodiscard]] bool await_ready() const noexcept {
    return session_ != nullptr &&
           session_->completed.load(std::memory_order_acquire);
  }

  /// Suspends the coroutine until completion unless the operation already
  /// finished or a notification raced the park (then continues
  /// synchronously).
  /// @param[in] handle The suspended coroutine's handle.
  /// @return bool \c true when the coroutine parks (completion resumes it);
  ///         \c false when it continues synchronously with the result ready.
  /// @note Never blocks and never throws.
  bool await_suspend(std::coroutine_handle<> handle) noexcept {
    if (session_ == nullptr ||
        session_->completed.load(std::memory_order_acquire))
      return false; // invalid awaiter (outside contract) or already completed
    auto wake = session_->flag.await(); // snapshot before parking
    return wake.await_suspend(handle);  // true = park; false = continue
  }

  /// Completes the await and yields the operation result.
  /// @return Result<FetchResult> The moved-out result; the awaiter is spent
  ///         afterwards (single use).
  /// @note Never blocks and never throws.
  Result<FetchResult> await_resume() noexcept {
    if (session_ == nullptr)
      return detail::source_error<FetchResult>(
          ErrorCode::internal, "invalid fetch awaitable",
          "use a fetcher to create operations");
    return std::move(session_->result);
  }

private:
  /// Owning reference to the operation session; created by fetchers.
  std::shared_ptr<detail::FetchSession> session_;

  FetchAwaitable() = default;

  friend class PathSourceFetcher;
};

/// Fetches one resolved dependency and returns its verified digest.
///
/// Implementations are injected (no hidden globals); fetches verify their
/// content before the artifact counts as available. The interface is
/// awaitable-first (ADR-0027): process-based fetchers suspend on the
/// process waiter; bounded local work (path fetches) completes eagerly.
/// StopToken cancellation is honored at entry (and, for process-based
/// fetchers, mid-operation).
class ISourceFetcher {
public:
  /// Destroys the interface object.
  /// @return No value.
  virtual ~ISourceFetcher() = default;

  /// Starts the fetch of \p request's pinned source.
  /// @param[in] request Fetch request; borrowed for the call.
  /// @param[in] stop Cancellation token; observed at entry (and mid-
  ///        operation by process-based fetchers).
  /// @return FetchAwaitable Single-use awaitable yielding
  ///         Result<FetchResult>; validation, infrastructure, exec,
  ///        containment and cancellation failures surface as the
  ///        awaitable's diagnostic result, never as an exception or a
  ///        failed start.
  /// @throws std::bad_alloc, std::length_error While building the
  ///         operation state.
  virtual FetchAwaitable fetch_async(const FetchRequest &request,
                                     const cap::core::StopToken &stop) const = 0;
};

/// Path source fetcher: workspace containment plus the exact member
/// manifest digest.
///
/// The declared path must be workspace-relative with valid components
/// (no empty, `.`, `..`, leading/trailing separators); the canonicalized
/// member directory must remain inside the canonicalized workspace root
/// (an escaping symlink is an integrity failure — ADR-0020 fails closed).
/// The manifest digest is SHA-256 over the exact bytes of
/// `<member>/cap.toml` read through the injected filesystem. Path fetches
/// are bounded local file I/O and complete eagerly inside fetch_async.
class PathSourceFetcher final : public ISourceFetcher {
public:
  /// Binds the fetcher to a filesystem adapter and workspace root.
  /// @param[in] fs Injected filesystem adapter; borrowed for the fetcher's
  ///        lifetime and must outlive it.
  /// @param[in] root Workspace root path (may be relative; canonicalized
  ///        per fetch).
  PathSourceFetcher(const cap::core::IFileSystem &fs, std::string root)
      : fs_(&fs), root_(std::move(root)) {}

  /// Fetches the path pin eagerly and returns the completed awaitable.
  /// @param[in] request Fetch request with a Path pin.
  /// @param[in] stop Cancellation token; observed at entry.
  /// @return FetchAwaitable Completed awaitable yielding the verified
  ///         manifest digest, or the documented diagnostics. Git/Registry
  ///         pins are unsupported_capability in this slice.
  /// @throws std::bad_alloc, std::length_error While building the result.
  FetchAwaitable fetch_async(const FetchRequest &request,
                             const cap::core::StopToken &stop) const override {
    auto session = std::make_shared<detail::FetchSession>();
    session->result = fetch_path(request, stop);
    session->completed.store(true, std::memory_order_release);
    FetchAwaitable awaitable;
    awaitable.session_ = std::move(session);
    return awaitable;
  }

private:
  /// Validates and hashes the path pin synchronously.
  /// @param[in] request Fetch request with a Path pin.
  /// @param[in] stop Cancellation token; observed at entry.
  /// @return Result<FetchResult> The verified manifest digest, or the
  ///         documented diagnostics.
  Result<FetchResult> fetch_path(const FetchRequest &request,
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

    auto manifest = fs_->read(*member + "/cap.toml");
    if (!manifest)
      return std::unexpected<Diagnostic>(manifest.error());

    FetchResult result;
    result.manifest_digest = cap::core::Digest::from_bytes(*manifest);
    return result;
  }

  /// Borrowed filesystem adapter.
  const cap::core::IFileSystem *fs_;
  /// Borrowed workspace root.
  std::string root_;
};

/// Canonical content digest of a directory tree (tree digest v1, see
/// CONTRACTS.md): SHA-256 over the concatenation, for every regular file
/// in unsigned bytewise lexicographic order of its root-relative path, of
/// an 8-byte little-endian path length, the path bytes, an 8-byte
/// little-endian content length and the content bytes.
///
/// Traversal reads through the injected filesystem: regular files (read
/// follows file symlinks) contribute content; directories recurse under a
/// canonical-path alias guard (a revisited directory is an integrity
/// failure); dangling symlinks and non-regular entries fail closed with
/// the filesystem diagnostic. The caller guarantees the root's workspace
/// containment. The whole-tree buffer is a fixture-scale simplification;
/// the G3 store introduces streaming.
/// @param[in] fs Injected filesystem adapter; borrowed for the call.
/// @param[in] root Directory to digest; must exist.
/// @return Result<cap::core::Digest> The tree digest, or the propagated /
///         documented diagnostics.
/// @throws std::bad_alloc, std::length_error While building the result.
Result<cap::core::Digest> tree_digest(const cap::core::IFileSystem &fs,
                                      const std::string &root);

namespace detail {

/// Collects the root-relative paths of all regular files under \p dir.
/// @param[in] fs Injected filesystem adapter.
/// @param[in] dir Current directory (may be a symlinked directory).
/// @param[in] prefix Relative prefix of \p dir ("" at the root).
/// @param[out] out Accumulated relative file paths.
/// @param[in,out] visited Canonical directory paths already visited (alias
///            guard).
/// @return Status Success, or the propagated/documented diagnostic.
Result<std::vector<std::string>> collect_tree_files(
    const cap::core::IFileSystem &fs, const std::string &dir,
    const std::string &prefix, std::vector<std::string> &out,
    std::unordered_set<std::string> &visited);

} // namespace detail

} // namespace cap::sources

namespace cap::sources::detail {

Result<std::vector<std::string>> collect_tree_files(
    const cap::core::IFileSystem &fs, const std::string &dir,
    const std::string &prefix, std::vector<std::string> &out,
    std::unordered_set<std::string> &visited) {
  auto children = fs.enumerate(dir);
  if (!children)
    return std::unexpected<Diagnostic>(children.error());
  for (const std::string &child : *children) {
    const std::string child_path = dir + "/" + child;
    const std::string rel = prefix.empty() ? child : prefix + "/" + child;
    auto content = fs.read(child_path);
    if (content) {
      out.push_back(rel); // regular file (symlinks resolved by read)
      continue;
    }
    if (content.error().code != ErrorCode::unsupported_capability)
      return std::unexpected<Diagnostic>(content.error());
    auto nested = fs.enumerate(child_path);
    if (!nested)
      // Non-regular, non-directory entry: fail closed with the read
      // diagnostic.
      return std::unexpected<Diagnostic>(content.error());
    auto canonical = fs.canonicalize(child_path);
    if (!canonical)
      return std::unexpected<Diagnostic>(canonical.error());
    if (!visited.insert(*canonical).second)
      return source_error<std::vector<std::string>>(
          ErrorCode::integrity_failure,
          "directory alias inside tree: " + rel,
          "remove the aliasing symlink; the tree digest v1 visits each "
          "canonical directory once");
    auto deeper = collect_tree_files(fs, child_path, rel, out, visited);
    if (!deeper)
      return std::unexpected<Diagnostic>(deeper.error());
  }
  return {};
}

} // namespace cap::sources::detail

namespace cap::sources {

Result<cap::core::Digest> tree_digest(const cap::core::IFileSystem &fs,
                                      const std::string &root) {
  auto canonical_root = fs.canonicalize(root);
  if (!canonical_root)
    return std::unexpected<Diagnostic>(canonical_root.error());
  std::unordered_set<std::string> visited{*canonical_root};
  std::vector<std::string> relpaths;
  auto collected = detail::collect_tree_files(fs, root, "", relpaths, visited);
  if (!collected)
    return std::unexpected<Diagnostic>(collected.error());
  std::sort(relpaths.begin(), relpaths.end());

  std::vector<std::byte> buffer;
  for (const std::string &relpath : relpaths) {
    auto content = fs.read(root + "/" + relpath);
    if (!content)
      return std::unexpected<Diagnostic>(content.error());
    detail::append_u64_le(buffer, relpath.size());
    for (char c : relpath)
      buffer.push_back(static_cast<std::byte>(
          static_cast<unsigned char>(c)));
    detail::append_u64_le(buffer, content->size());
    buffer.insert(buffer.end(), content->begin(), content->end());
  }
  return cap::core::Digest::from_bytes(buffer);
}

} // namespace cap::sources
