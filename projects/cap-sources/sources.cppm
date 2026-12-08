// cap-sources: source acquisition for resolved dependencies.
// Normative contract: projects/cap-sources/CONTRACTS.md ("Frozen G2
// slice — source adapters and fetch pipeline", 2026-12-08; fetch_async
// refinement, tree digest v1 and the git source recorded there).
// This slice: the injected awaitable ISourceFetcher interface, the path
// source (workspace containment + exact member-manifest digest, the lock
// checksum input), the canonical tree digest v1, the git source fetcher
// (clone/rev-parse/checkout over the awaitable process contract) and the
// read-only registry fetcher (curl download + declared-digest
// verification). Pins of the wrong kind on any fetcher report
// unsupported_capability.
module;

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <unistd.h> // ::getpid (staging directory scoping)

export module cap.sources;

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.core.process;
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
  /// Declared artifact content digest (Registry): the registry fetcher
  /// verifies the downloaded bytes against it before the artifact counts
  /// as available; absent is invalid_input.
  std::optional<cap::core::Digest> digest;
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
  /// input for path sources; ADR-0020 checksum rule). Unset for sources
  /// without a member manifest (git fetches).
  std::optional<cap::core::Digest> manifest_digest;
  /// Canonical tree digest v1 of the fetched content. Set by fetchers
  /// that check out content (git); unset for path fetches until the G3
  /// store introduces tree-hashed path artifacts.
  std::optional<cap::core::Digest> tree_digest;
  /// Staged artifact file (registry fetches): kept until the G3 store
  /// takes over placement; the path the fetcher verified.
  std::optional<std::string> artifact_path;
  /// Verified content digest of the artifact (registry fetches); equals
  /// the pin's declared digest by construction of the verification.
  std::optional<cap::core::Digest> artifact_digest;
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
  /// Driver frame holder (git fetches): keeps the coroutine task alive
  /// until the session is destroyed; destruction order follows the
  /// FetchAwaitable ownership rule (the G2 tests retain awaitables until
  /// exit; the G3 executor owns production quiescence).
  std::shared_ptr<void> driver;
};

/// Builds one structured diagnostic.
/// @param[in] code Diagnostic error code.
/// @param[in] message Stable reason text.
/// @param[in] fix One-line remedy.
/// @return Diagnostic The owned diagnostic.
inline Diagnostic make_diagnostic(ErrorCode code, std::string message,
                                  std::string fix) {
  Diagnostic d;
  d.code = code;
  d.severity = Severity::error;
  d.message = std::move(message);
  d.remediation = std::move(fix);
  return d;
}

/// Builds a failed value result carrying one diagnostic.
/// @tparam T Result value type.
/// @param[in] code Diagnostic error code.
/// @param[in] message Stable reason text.
/// @param[in] fix One-line remedy.
/// @return Result<T> Failed result carrying the diagnostic.
template <typename T>
Result<T> source_error(ErrorCode code, std::string message, std::string fix) {
  return std::unexpected<Diagnostic>(
      make_diagnostic(code, std::move(message), std::move(fix)));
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

/// Minimal coroutine task for internal fetch drivers (production-internal).
///
/// Suspends at start and at completion; the frame handle destroys with the
/// task, and tasks are held by their FetchSession until the documented
/// ownership quiescence.
struct FetchTask {
  /// Promise controlling suspension; drivers never throw.
  struct promise_type {
    /// Starts suspended so fetch_async controls the first resume.
    /// @return std::suspend_always Always suspends at start.
    std::suspend_always initial_suspend() const noexcept { return {}; }
    /// Suspends at completion so the frame stays valid until destroyed.
    /// @return std::suspend_always Always suspends at end.
    std::suspend_always final_suspend() const noexcept { return {}; }
    /// Records completion; there is no returned value.
    void return_void() noexcept {}
    /// Drivers never let exceptions escape; an escape terminates.
    void unhandled_exception() { std::terminate(); }
    /// Builds the task handle for the caller.
    /// @return FetchTask Handle to the started (suspended) frame.
    FetchTask get_return_object() {
      return FetchTask{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
  };
  /// Owning handle to the driver frame.
  std::coroutine_handle<promise_type> handle{nullptr};
  /// Takes ownership of \p h (used by the coroutine machinery).
  /// @param[in] h Frame handle to own.
  explicit FetchTask(std::coroutine_handle<promise_type> h) noexcept
      : handle(h) {}
  /// Destroys the frame when still suspended.
  ~FetchTask() {
    if (handle)
      handle.destroy();
  }
  /// Tasks are not copyable (one frame, one owner).
  FetchTask(const FetchTask &) = delete;
  /// Copy assignment deleted with the copy constructor.
  FetchTask &operator=(const FetchTask &) = delete;
  /// Moves the handle out of \p other (the source is left empty).
  /// @param[in,out] other Source task, emptied.
  FetchTask(FetchTask &&other) noexcept
      : handle(std::exchange(other.handle, nullptr)) {}
};

/// One git fetch operation's staging state.
struct GitOperation {
  /// Declared git url.
  std::string url;
  /// Declared rev (commit/tag/branch).
  std::string rev;
  /// Staging root (mkdtemp); removed on failure, kept on success until
  /// the G3 store takes over.
  std::string work_dir;
  /// Clone destination inside the staging root.
  std::string repo_dir;
};

/// Driver coroutine: clones the pinned url, resolves the declared rev to
/// an immutable full commit SHA, checks it out and publishes the verified
/// tree digest v1. Never throws; every failure publishes a diagnostic and
/// removes the staging root. Borrowed runner/filesystem/git/token must
/// outlive the operation (the fetcher and the caller's token rules).
/// @param[in] operation Staging state (frame-owned).
/// @param[in] session Completion state published on finish.
/// @param[in] runner Injected asynchronous process runner.
/// @param[in] fs Injected filesystem adapter (tree digest).
/// @param[in] git_binary Trusted git executable path.
/// @param[in] stop Cancellation token; must outlive the operation.
/// @return FetchTask Suspended driver task.
FetchTask git_driver(std::shared_ptr<GitOperation> operation,
                     std::shared_ptr<FetchSession> session,
                     const cap::core::IAsyncProcessRunner &runner,
                     const cap::core::IFileSystem &fs,
                     const std::string &git_binary,
                     const cap::core::StopToken &stop);

/// One registry fetch operation's staging state.
struct RegistryOperation {
  /// Artifact url (registry base + name + version + /artifact).
  std::string url;
  /// Staging root (mkdtemp); removed on failure, kept on success until
  /// the G3 store takes over.
  std::string work_dir;
  /// Staged artifact file path inside the staging root.
  std::string artifact_path;
  /// Declared content digest to verify the download against.
  cap::core::Digest digest;
};

/// Driver coroutine: downloads the artifact with the curl CLI, reads it
/// back through the injected filesystem and publishes the verified
/// content digest. Never throws; every failure publishes a diagnostic and
/// removes the staging root. Borrowed runner/filesystem/curl/token must
/// outlive the operation (the fetcher and the caller's token rules).
/// @param[in] operation Staging state (frame-owned).
/// @param[in] session Completion state published on finish.
/// @param[in] runner Injected asynchronous process runner.
/// @param[in] fs Injected filesystem adapter (artifact read-back).
/// @param[in] curl_binary Trusted curl executable path.
/// @param[in] stop Cancellation token; must outlive the operation.
/// @return FetchTask Suspended driver task.
FetchTask registry_driver(std::shared_ptr<RegistryOperation> operation,
                          std::shared_ptr<FetchSession> session,
                          const cap::core::IAsyncProcessRunner &runner,
                          const cap::core::IFileSystem &fs,
                          const std::string &curl_binary,
                          const cap::core::StopToken &stop);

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
  friend class GitSourceFetcher;
  friend class RegistrySourceFetcher;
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

/// Git source fetcher: clones the pinned url, resolves the declared rev
/// (commit/tag/branch) to an immutable full commit SHA, checks it out and
/// verifies the content via the canonical tree digest v1.
///
/// The git CLI runs as direct-argv processes through the injected
/// asynchronous process runner (never a shell). Each command carries a
/// two-minute timeout bounding any hang; urls are trusted, pinned
/// identities. Failures publish missing_resource diagnostics naming the
/// subcommand and exit code (stderr is not embedded); the staging root is
/// removed on failure and kept on success until the G3 store takes over.
/// The declared stop token must outlive the operation (the awaitable
/// completes or is destroyed first), matching the process contract.
class GitSourceFetcher final : public ISourceFetcher {
public:
  /// Binds the fetcher to a process runner, filesystem and git binary.
  /// @param[in] runner Injected asynchronous process runner; borrowed for
  ///        the fetcher's lifetime and must outlive it.
  /// @param[in] fs Injected filesystem adapter; borrowed likewise.
  /// @param[in] git Trusted git executable path (absolute, or resolvable
  ///        per the process contract).
  GitSourceFetcher(const cap::core::IAsyncProcessRunner &runner,
                   const cap::core::IFileSystem &fs, std::string git)
      : runner_(&runner), fs_(&fs), git_(std::move(git)) {}

  /// Starts the git fetch and returns its awaitable.
  /// @param[in] request Fetch request with a Git pin.
  /// @param[in] stop Cancellation token; observed at entry.
  /// @return FetchAwaitable Awaitable yielding the verified tree digest,
  ///         or the documented diagnostics (cancellation, unsupported
  ///         pin kind, invalid pin, staging failure, git failures).
  /// @throws std::bad_alloc, std::length_error While building the
  ///         operation state.
  FetchAwaitable fetch_async(const FetchRequest &request,
                             const cap::core::StopToken &stop) const override;

private:
  /// Borrowed asynchronous process runner.
  const cap::core::IAsyncProcessRunner *runner_;
  /// Borrowed filesystem adapter.
  const cap::core::IFileSystem *fs_;
  /// Trusted git executable path.
  std::string git_;
};

/// Registry source fetcher (read-only): downloads the pinned artifact
/// with the curl CLI over the injected asynchronous process runner
/// (direct-argv, never a shell), verifies the bytes against the pin's
/// declared digest and publishes the staged artifact plus the verified
/// digest.
///
/// The artifact URL is `<registry>/<name>/<version>/artifact`; the
/// registry field carries the base URL (fixture servers in G2 tests; no
/// real registry, no credentials). Transport failures (curl nonzero exit
/// or timeout) are `transient_io`; a digest mismatch is
/// `integrity_failure`; there is no plaintext fallback and no trust
/// without the declared digest. Each operation stages into its own
/// pid-scoped mkdtemp root, removed on failure and kept on success until
/// the G3 store takes over placement. The declared stop token must
/// outlive the operation (the awaitable completes or is destroyed
/// first), matching the process contract.
class RegistrySourceFetcher final : public ISourceFetcher {
public:
  /// Binds the fetcher to a process runner, filesystem and curl binary.
  /// @param[in] runner Injected asynchronous process runner; borrowed for
  ///        the fetcher's lifetime and must outlive it.
  /// @param[in] fs Injected filesystem adapter; borrowed likewise.
  /// @param[in] curl Trusted curl executable path (absolute, or
  ///        resolvable per the process contract).
  RegistrySourceFetcher(const cap::core::IAsyncProcessRunner &runner,
                        const cap::core::IFileSystem &fs, std::string curl)
      : runner_(&runner), fs_(&fs), curl_(std::move(curl)) {}

  /// Starts the registry fetch and returns its awaitable.
  /// @param[in] request Fetch request with a Registry pin carrying the
  ///        declared artifact digest.
  /// @param[in] stop Cancellation token; observed at entry.
  /// @return FetchAwaitable Awaitable yielding the staged artifact path
  ///         and verified digest, or the documented diagnostics
  ///         (cancellation, unsupported pin kind, invalid pin, staging
  ///         failure, transport failure, digest mismatch).
  /// @throws std::bad_alloc, std::length_error While building the
  ///         operation state.
  FetchAwaitable fetch_async(const FetchRequest &request,
                             const cap::core::StopToken &stop) const override;

private:
  /// Borrowed asynchronous process runner.
  const cap::core::IAsyncProcessRunner *runner_;
  /// Borrowed filesystem adapter.
  const cap::core::IFileSystem *fs_;
  /// Trusted curl executable path.
  std::string curl_;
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
/// The top-level entry named ".git" is excluded (tree digest v1
/// carve-out: VCS metadata is not content); nested ".git" entries are
/// content.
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
    // Tree digest v1 carve-out: the top-level .git directory holds VCS
    // metadata (reflogs, config, object packing) that differs between
    // clones of the same commit; content addressing covers the checkout.
    if (prefix.empty() && child == ".git")
      continue;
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

namespace cap::sources::detail {

FetchTask git_driver(std::shared_ptr<GitOperation> operation,
                     std::shared_ptr<FetchSession> session,
                     const cap::core::IAsyncProcessRunner &runner,
                     const cap::core::IFileSystem &fs,
                     const std::string &git_binary,
                     const cap::core::StopToken &stop) {
  auto publish_error = [&](Diagnostic diagnostic) {
    std::error_code ec;
    std::filesystem::remove_all(operation->work_dir, ec);
    session->result = std::unexpected<Diagnostic>(std::move(diagnostic));
    session->completed.store(true, std::memory_order_release);
    session->flag.notify();
  };
  auto git_failure = [](std::string_view step,
                        const cap::core::ProcessResult &result) {
    return make_diagnostic(
        ErrorCode::missing_resource,
        std::string("git ") + std::string(step) + " failed (exit " +
            std::to_string(result.exit_code) + ")",
        "check the declared git source and the git installation");
  };

  // Step 1: clone the pinned url into the staging root.
  cap::core::ProcessSpec clone_spec;
  clone_spec.argv = {git_binary, "clone", "--quiet", operation->url,
                     operation->repo_dir};
  clone_spec.env_allowlist = {"PATH", "HOME"};
  clone_spec.timeout = std::chrono::minutes(2);
  auto clone = co_await runner.run_async(clone_spec, stop);
  if (!clone) {
    publish_error(clone.error());
    co_return;
  }
  if (clone->exit_code != 0 || clone->timed_out) {
    publish_error(git_failure("clone", *clone));
    co_return;
  }

  // Step 2: resolve the declared rev to an immutable full commit SHA.
  cap::core::ProcessSpec rev_spec;
  rev_spec.argv = {git_binary, "-C", operation->repo_dir, "rev-parse",
                   "--verify", operation->rev + "^{commit}"};
  rev_spec.env_allowlist = {"PATH", "HOME"};
  rev_spec.timeout = std::chrono::minutes(2);
  auto rev = co_await runner.run_async(rev_spec, stop);
  if (!rev) {
    publish_error(rev.error());
    co_return;
  }
  if (rev->exit_code != 0 || rev->timed_out) {
    publish_error(git_failure("rev-parse", *rev));
    co_return;
  }
  std::string sha = rev->stdout_text;
  while (!sha.empty() &&
         (sha.back() == '\n' || sha.back() == '\r' || sha.back() == ' ' ||
          sha.back() == '\t'))
    sha.pop_back();
  const bool valid_sha =
      (sha.size() == 40 || sha.size() == 64) &&
      std::all_of(sha.begin(), sha.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      });
  if (!valid_sha) {
    publish_error(make_diagnostic(
        ErrorCode::integrity_failure,
        "git rev-parse returned a malformed commit identifier",
        "the git repository or revision is not a plain SHA-1/SHA-256 "
        "commit"));
    co_return;
  }

  // Step 3: detach the checkout at the resolved commit.
  cap::core::ProcessSpec checkout_spec;
  checkout_spec.argv = {git_binary, "-C", operation->repo_dir, "checkout",
                        "--quiet", sha};
  checkout_spec.env_allowlist = {"PATH", "HOME"};
  checkout_spec.timeout = std::chrono::minutes(2);
  auto checkout = co_await runner.run_async(checkout_spec, stop);
  if (!checkout) {
    publish_error(checkout.error());
    co_return;
  }
  if (checkout->exit_code != 0 || checkout->timed_out) {
    publish_error(git_failure("checkout", *checkout));
    co_return;
  }

  // Step 4: verify the content via the canonical tree digest (bounded
  // local I/O on the resuming thread).
  auto digest = tree_digest(fs, operation->repo_dir);
  if (!digest) {
    publish_error(digest.error());
    co_return;
  }
  FetchResult result;
  result.tree_digest = *digest;
  session->result = std::move(result);
  session->completed.store(true, std::memory_order_release);
  session->flag.notify();
}

FetchTask registry_driver(std::shared_ptr<RegistryOperation> operation,
                          std::shared_ptr<FetchSession> session,
                          const cap::core::IAsyncProcessRunner &runner,
                          const cap::core::IFileSystem &fs,
                          const std::string &curl_binary,
                          const cap::core::StopToken &stop) {
  auto publish_error = [&](Diagnostic diagnostic) {
    std::error_code ec;
    std::filesystem::remove_all(operation->work_dir, ec);
    session->result = std::unexpected<Diagnostic>(std::move(diagnostic));
    session->completed.store(true, std::memory_order_release);
    session->flag.notify();
  };

  // Step 1: download the artifact with the curl CLI (--fail maps HTTP
  // >= 400 to a nonzero exit; stderr is not embedded in diagnostics).
  cap::core::ProcessSpec download_spec;
  download_spec.argv = {curl_binary, "--fail", "--silent", "--show-error",
                        "--output", operation->artifact_path,
                        operation->url};
  download_spec.env_allowlist = {"PATH", "HOME"};
  download_spec.timeout = std::chrono::minutes(2);
  auto download = co_await runner.run_async(download_spec, stop);
  if (!download) {
    publish_error(download.error());
    co_return;
  }
  if (download->exit_code != 0 || download->timed_out) {
    publish_error(make_diagnostic(
        ErrorCode::transient_io,
        std::string("registry download failed (exit ") +
            std::to_string(download->exit_code) + ")",
        "check the registry base url, the artifact path and fixture "
        "availability"));
    co_return;
  }

  // Step 2: read the artifact back through the injected filesystem and
  // verify the declared digest (bounded local I/O on the resuming
  // thread).
  auto content = fs.read(operation->artifact_path);
  if (!content) {
    publish_error(content.error());
    co_return;
  }
  const cap::core::Digest verified = cap::core::Digest::from_bytes(*content);
  if (!(verified == operation->digest)) {
    publish_error(make_diagnostic(
        ErrorCode::integrity_failure,
        "registry artifact digest mismatch",
        "the served bytes do not match the declared digest; do not trust "
        "the artifact"));
    co_return;
  }
  FetchResult result;
  result.artifact_path = operation->artifact_path;
  result.artifact_digest = verified;
  session->result = std::move(result);
  session->completed.store(true, std::memory_order_release);
  session->flag.notify();
}

} // namespace cap::sources::detail

namespace cap::sources {

FetchAwaitable GitSourceFetcher::fetch_async(const FetchRequest &request,
                                             const cap::core::StopToken &stop) const {
  auto session = std::make_shared<detail::FetchSession>();
  auto fail = [&](Diagnostic diagnostic) {
    session->result = std::unexpected<Diagnostic>(std::move(diagnostic));
    session->completed.store(true, std::memory_order_release);
    FetchAwaitable awaitable;
    awaitable.session_ = std::move(session);
    return awaitable;
  };
  if (stop.is_stop_requested())
    return fail(detail::make_diagnostic(
        ErrorCode::cancellation,
        "fetch cancelled for dependency " + request.name,
        "clear the stop request and retry"));
  if (request.pin.kind != SourcePinKind::Git)
    return fail(detail::make_diagnostic(
        ErrorCode::unsupported_capability,
        "non-git pin on the git fetcher (dependency " + request.name + ")",
        "use a git pin with this fetcher"));
  if (request.pin.git_url.empty() || request.pin.git_rev.empty())
    return fail(detail::make_diagnostic(
        ErrorCode::invalid_input,
        "git dependency without url or rev: " + request.name,
        "declare the git url and rev"));

  // Staging root for this operation (removed on failure, kept on success
  // until the G3 store takes over). The pid prefix scopes cleanup to the
  // fetching process.
  const std::string pattern =
      (std::filesystem::temp_directory_path() /
       ("cap-git-fetch-" + std::to_string(::getpid()) + "-XXXXXX"))
          .string();
  std::vector<char> buffer(pattern.begin(), pattern.end());
  buffer.push_back('\0');
  char *made = ::mkdtemp(buffer.data());
  if (made == nullptr) {
    const int error = errno;
    return fail(detail::make_diagnostic(
        ErrorCode::transient_io,
        std::string("staging directory: ") + std::strerror(error),
        "check the temporary directory"));
  }

  auto operation = std::make_shared<detail::GitOperation>();
  operation->url = request.pin.git_url;
  operation->rev = request.pin.git_rev;
  operation->work_dir = made;
  operation->repo_dir = std::string(made) + "/repo";

  // Start the driver: it runs until the first process await parks.
  detail::FetchTask task =
      detail::git_driver(operation, session, *runner_, *fs_, git_, stop);
  task.handle.resume();
  session->driver = std::make_shared<detail::FetchTask>(std::move(task));

  FetchAwaitable awaitable;
  awaitable.session_ = std::move(session);
  return awaitable;
}

FetchAwaitable RegistrySourceFetcher::fetch_async(
    const FetchRequest &request, const cap::core::StopToken &stop) const {
  auto session = std::make_shared<detail::FetchSession>();
  auto fail = [&](Diagnostic diagnostic) {
    session->result = std::unexpected<Diagnostic>(std::move(diagnostic));
    session->completed.store(true, std::memory_order_release);
    FetchAwaitable awaitable;
    awaitable.session_ = std::move(session);
    return awaitable;
  };
  if (stop.is_stop_requested())
    return fail(detail::make_diagnostic(
        ErrorCode::cancellation,
        "fetch cancelled for dependency " + request.name,
        "clear the stop request and retry"));
  if (request.pin.kind != SourcePinKind::Registry)
    return fail(detail::make_diagnostic(
        ErrorCode::unsupported_capability,
        "non-registry pin on the registry fetcher (dependency " +
            request.name + ")",
        "use a registry pin with this fetcher"));
  if (request.pin.registry.empty() || request.pin.version.empty())
    return fail(detail::make_diagnostic(
        ErrorCode::invalid_input,
        "registry dependency without base url or version: " + request.name,
        "declare the registry base url and the resolved version"));
  if (!request.pin.digest)
    return fail(detail::make_diagnostic(
        ErrorCode::invalid_input,
        "registry dependency without a declared artifact digest: " +
            request.name,
        "declare the artifact digest; fetches verify before trusting"));

  // Staging root for this operation (removed on failure, kept on success
  // until the G3 store takes over). The pid prefix scopes cleanup to the
  // fetching process.
  const std::string pattern =
      (std::filesystem::temp_directory_path() /
       ("cap-registry-fetch-" + std::to_string(::getpid()) + "-XXXXXX"))
          .string();
  std::vector<char> buffer(pattern.begin(), pattern.end());
  buffer.push_back('\0');
  char *made = ::mkdtemp(buffer.data());
  if (made == nullptr) {
    const int error = errno;
    return fail(detail::make_diagnostic(
        ErrorCode::transient_io,
        std::string("staging directory: ") + std::strerror(error),
        "check the temporary directory"));
  }

  auto operation = std::make_shared<detail::RegistryOperation>();
  std::string base = request.pin.registry;
  while (base.size() > 1 && base.back() == '/')
    base.pop_back();
  operation->url =
      base + "/" + request.name + "/" + request.pin.version + "/artifact";
  operation->work_dir = made;
  operation->artifact_path = std::string(made) + "/artifact";
  operation->digest = *request.pin.digest;

  // Start the driver: it runs until the process await parks.
  detail::FetchTask task = detail::registry_driver(
      operation, session, *runner_, *fs_, curl_, stop);
  task.handle.resume();
  session->driver = std::make_shared<detail::FetchTask>(std::move(task));

  FetchAwaitable awaitable;
  awaitable.session_ = std::move(session);
  return awaitable;
}

} // namespace cap::sources
