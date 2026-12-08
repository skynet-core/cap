// cap-sources coordinator: sequential fetch orchestration (G3 slices
// 1 + 3). Normative contract: projects/cap-sources/CONTRACTS.md ("Frozen
// G3 slice — fetch orchestration" + "fetch_cached refinement",
// 2026-12-08). Composes the G2 fetchers into one pipeline stage:
// fetch_all drives one fetch per request in order, fail-fast;
// fetch_cached adds CAS-backed registry caching (hit = verified blob,
// miss = fetch → verify → store → staging handoff). Both run over the
// awaitable-first ISourceFetcher contract (ADR-0027). Workspace members
// are in-tree and never reach this module; registry digests arrive on
// the pins (caller-filled).
module;

#include <atomic>
#include <coroutine>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

export module cap.sources.coordinator;

import cap.cache.local_store;
import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.core.stop_token;
import cap.core.sync;
import cap.sources;

export namespace cap::sources {

using cap::core::Diagnostic;
using cap::core::ErrorCode;
using cap::core::Result;

/// One fetched dependency's verified outcome (output order equals the
/// request order).
struct FetchOutcome {
  /// Dependency name (from the request).
  std::string name;
  /// Pin kind actually fetched.
  SourcePinKind kind = SourcePinKind::Path;
  /// Verified fetch outcome (digests / staged artifact per kind).
  FetchResult result;
};

/// Per-kind fetcher dispatch: one borrowed fetcher per pin kind. All
/// pointers must outlive every operation started with the dispatch.
struct FetchDispatch {
  /// Fetcher for Path pins; a Path request without one is invalid_input.
  const ISourceFetcher *path = nullptr;
  /// Fetcher for Git pins; a Git request without one is invalid_input.
  const ISourceFetcher *git = nullptr;
  /// Fetcher for Registry pins; a Registry request without one is
  /// invalid_input.
  const ISourceFetcher *registry = nullptr;
};

namespace detail {

/// One in-flight fetch_all operation's shared completion state.
///
/// Same lifecycle rules as the G2 FetchSession (cap-sources CONTRACTS.md
/// frozen G2 slice): the driver publishes result, then completed
/// (release), then flag.notify(); the awaitable consumes the handoff
/// through the lock-free EventFlag protocol. The completed-operation
/// session↔driver-frame cycle rule is identical: the frame keeps the
/// session alive across the completion cascade; the G3 executor breaks
/// the cycle at a quiescent point.
struct FetchAllSession {
  /// True once result holds the final outcome.
  std::atomic<bool> completed{false};
  /// Final outcome; written before completed.
  Result<std::vector<FetchOutcome>> result;
  /// Completion handoff (lock-free park/unpark).
  cap::core::EventFlag flag;
  /// Driver frame holder; destruction order follows the FetchAwaitable
  /// ownership rule (the G3 executor owns production quiescence).
  std::shared_ptr<void> driver;
};

/// Driver coroutine: fetches every request in order, fail-fast. Never
/// throws; every failure publishes a diagnostic verbatim. The stop
/// token must outlive the operation (the fetcher rules).
/// @param[in] session Completion state published on finish.
/// @param[in] requests Owned request copy (frame-owned).
/// @param[in] dispatch Per-kind fetcher pointers (frame-owned).
/// @param[in] stop Cancellation token; observed via the fetchers.
/// @return FetchTask Suspended driver task.
FetchTask fetch_all_driver(std::shared_ptr<FetchAllSession> session,
                           std::vector<FetchRequest> requests,
                           FetchDispatch dispatch,
                           const cap::core::StopToken &stop);

/// Driver coroutine: cache-aware fetch of every request in order,
/// fail-fast (CONTRACTS.md "fetch_cached refinement"). Registry pins
/// consult the CAS first (hit: verified blob, no fetch; miss: fetch,
/// verify, store, staging handoff); path/git pins pass through. Never
/// throws; every failure publishes a diagnostic verbatim. The filesystem
/// and stop token must outlive the operation (the fetcher rules).
/// @param[in] session Completion state published on finish.
/// @param[in] store_root CAS root (owned frame copy; caller-owned and
///        stable for the operation).
/// @param[in] requests Owned request copy (frame-owned).
/// @param[in] dispatch Per-kind fetcher pointers (frame-owned).
/// @param[in] fs Borrowed filesystem adapter (cache + artifact reads).
/// @param[in] stop Cancellation token; observed via the fetchers.
/// @return FetchTask Suspended driver task.
FetchTask fetch_cached_driver(std::shared_ptr<FetchAllSession> session,
                              std::string store_root,
                              std::vector<FetchRequest> requests,
                              FetchDispatch dispatch,
                              const cap::core::IFileSystem *fs,
                              const cap::core::StopToken &stop);

} // namespace detail

/// Single-use awaitable yielding the result of one fetch_all operation.
///
/// Lifecycle rules identical to FetchAwaitable (CONTRACTS.md frozen G2
/// slice): poll without a coroutine frame, or co_await it from a driver
/// coroutine; the owner must not destroy the operation while an
/// underlying detached waiter might still be unwinding — the G3
/// executor owns that quiescence.
class FetchAllAwaitable {
public:
  /// True when the operation completed (the outcome is readable).
  /// @return bool Whether await_resume may be called.
  bool await_ready() const noexcept {
    return session_ != nullptr &&
           session_->completed.load(std::memory_order_acquire);
  }

  /// Parks the resuming coroutine on the completion handoff.
  /// @param[in] handle Resuming coroutine handle.
  /// @return true Suspend (park); false continue synchronously.
  bool await_suspend(std::coroutine_handle<> handle) noexcept {
    if (session_ == nullptr ||
        session_->completed.load(std::memory_order_acquire))
      return false; // invalid awaiter (outside contract) or already completed
    auto wake = session_->flag.await(); // snapshot before parking
    return wake.await_suspend(handle);  // true = park; false = continue
  }

  /// Takes the final outcome (moves it out; single-use).
  /// @return Result<std::vector<FetchOutcome>> The outcomes in request
  ///         order, or the first fetch failure's diagnostic verbatim.
  Result<std::vector<FetchOutcome>> await_resume() noexcept {
    if (session_ == nullptr)
      return detail::source_error<std::vector<FetchOutcome>>(
          ErrorCode::internal, "invalid fetch-all awaitable",
          "use fetch_all to create operations");
    return std::move(session_->result);
  }

private:
  /// Owning reference to the operation session; created by fetch_all.
  std::shared_ptr<detail::FetchAllSession> session_;

  FetchAllAwaitable() = default;

  friend FetchAllAwaitable fetch_all(std::span<const FetchRequest>,
                                     const FetchDispatch &,
                                     const cap::core::StopToken &);

  friend FetchAllAwaitable fetch_cached(const std::string &,
                                        std::span<const FetchRequest>,
                                        const FetchDispatch &,
                                        const cap::core::IFileSystem &,
                                        const cap::core::StopToken &);
};

/// Fetches every request sequentially, in order, fail-fast (CONTRACTS.md
/// frozen G3 slice). Workspace members never arrive (in-tree; the lock
/// projector covers them); registry pins carry the caller-declared
/// digest. The first failed fetch publishes its diagnostic verbatim and
/// the operation yields unexpected; an empty request list succeeds with
/// zero outcomes.
/// @param[in] requests Borrowed requests, valid for this call (copied
///        into the driver frame; the copy outlives the call).
/// @param[in] dispatch Borrowed per-kind fetchers; must outlive the
///        operation.
/// @param[in] stop Cancellation token; must outlive the operation
///        (observed at fetcher entry).
/// @return FetchAllAwaitable Awaitable yielding the verified outcomes,
///         or invalid_input (missing fetcher for a pin kind),
///         cancellation, or the first fetch failure's diagnostic.
/// @throws std::bad_alloc, std::length_error While building the session
///         or while the driver's first fetch starts (fetcher-documented
///         throws).
FetchAllAwaitable fetch_all(std::span<const FetchRequest> requests,
                            const FetchDispatch &dispatch,
                            const cap::core::StopToken &stop);

/// Cache-aware fetch (CONTRACTS.md "fetch_cached refinement"): the same
/// sequential fail-fast rules as fetch_all, with registry artifacts
/// cached in the CAS keyed by their declared digest. A cache hit
/// publishes the verified blob without fetching; a miss fetches, stores
/// and hands placement over (the staging root is removed); a corrupted
/// entry fails with the store's integrity_failure before any artifact is
/// reported. Path and Git pins pass through uncached.
/// @param[in] store_root CAS root; caller-owned, canonical and stable
///        for the operation (the store validates it per call).
/// @param[in] requests Borrowed requests, valid for this call (copied
///        into the driver frame).
/// @param[in] dispatch Borrowed per-kind fetchers; must outlive the
///        operation.
/// @param[in] fs Borrowed filesystem adapter (cache access + artifact
///        reads); must outlive the operation.
/// @param[in] stop Cancellation token; must outlive the operation.
/// @return FetchAllAwaitable Awaitable yielding the verified outcomes,
///         or invalid_input, cancellation, the store's integrity_failure
///         (corrupted entry) or the first fetch/store failure's
///         diagnostic.
/// @throws std::bad_alloc, std::length_error While building the session
///         or while the driver's first fetch starts (fetcher-documented
///         throws).
FetchAllAwaitable fetch_cached(const std::string &store_root,
                               std::span<const FetchRequest> requests,
                               const FetchDispatch &dispatch,
                               const cap::core::IFileSystem &fs,
                               const cap::core::StopToken &stop);

} // namespace cap::sources

namespace cap::sources::detail {

FetchTask fetch_all_driver(std::shared_ptr<FetchAllSession> session,
                           std::vector<FetchRequest> requests,
                           FetchDispatch dispatch,
                           const cap::core::StopToken &stop) {
  auto publish_error = [&](Diagnostic diagnostic) {
    session->result = std::unexpected<Diagnostic>(std::move(diagnostic));
    session->completed.store(true, std::memory_order_release);
    session->flag.notify();
  };

  std::vector<FetchOutcome> outcomes;
  outcomes.reserve(requests.size());
  for (const FetchRequest &request : requests) {
    const ISourceFetcher *fetcher = nullptr;
    switch (request.pin.kind) {
    case SourcePinKind::Path:
      fetcher = dispatch.path;
      break;
    case SourcePinKind::Git:
      fetcher = dispatch.git;
      break;
    case SourcePinKind::Registry:
      fetcher = dispatch.registry;
      break;
    }
    if (fetcher == nullptr) {
      publish_error(make_diagnostic(
          ErrorCode::invalid_input,
          "no fetcher for the pin kind of dependency " + request.name,
          "provide a fetcher for every requested pin kind"));
      co_return;
    }
    // The awaiter temporary lives across the suspension until the
    // co_await full-expression completes (the G2 park probe proves the
    // composition); the fetcher owns the operation's staging lifecycle.
    auto result = co_await fetcher->fetch_async(request, stop);
    if (!result) {
      // Fail-fast: the first failure's diagnostic is published verbatim.
      publish_error(std::move(result.error()));
      co_return;
    }
    outcomes.push_back(
        FetchOutcome{request.name, request.pin.kind, std::move(*result)});
  }
  session->result = outcomes;
  session->completed.store(true, std::memory_order_release);
  session->flag.notify();
}

FetchTask fetch_cached_driver(std::shared_ptr<FetchAllSession> session,
                              std::string store_root,
                              std::vector<FetchRequest> requests,
                              FetchDispatch dispatch,
                              const cap::core::IFileSystem *fs,
                              const cap::core::StopToken &stop) {
  auto publish_error = [&](Diagnostic diagnostic) {
    session->result = std::unexpected<Diagnostic>(std::move(diagnostic));
    session->completed.store(true, std::memory_order_release);
    session->flag.notify();
  };

  std::vector<FetchOutcome> outcomes;
  outcomes.reserve(requests.size());
  for (const FetchRequest &request : requests) {
    if (request.pin.kind == SourcePinKind::Registry) {
      // The CAS key is the pin's declared digest; checked before any
      // cache access (the registry fetcher's rule, enforced here too).
      if (!request.pin.digest) {
        publish_error(make_diagnostic(
            ErrorCode::invalid_input,
            "registry dependency without a declared artifact digest: " +
                request.name,
            "declare the artifact digest; fetches verify before trusting"));
        co_return;
      }
      const cap::core::Digest key = *request.pin.digest;
      auto blob = cap::cache::load_blob(store_root, key, *fs);
      if (!blob) {
        // Corrupted (or otherwise failed) entry: fail before any
        // artifact is reported — never silently re-fetch (Fixture 2).
        publish_error(std::move(blob.error()));
        co_return;
      }
      if (*blob) {
        // Cache hit: the store verified the bytes; no fetch runs.
        FetchResult result;
        result.artifact_digest = key;
        result.artifact_path = store_root + "/sha256-" + key.hex();
        outcomes.push_back(
            FetchOutcome{request.name, request.pin.kind, std::move(result)});
        continue;
      }
      // Cache miss: fetch (the fetcher verifies), then store.
      if (dispatch.registry == nullptr) {
        publish_error(make_diagnostic(
            ErrorCode::invalid_input,
            "no fetcher for the pin kind of dependency " + request.name,
            "provide a fetcher for every requested pin kind"));
        co_return;
      }
      auto result = co_await dispatch.registry->fetch_async(request, stop);
      if (!result) {
        publish_error(std::move(result.error()));
        co_return;
      }
      if (!result->artifact_path) {
        publish_error(make_diagnostic(
            ErrorCode::internal,
            "registry fetcher published no artifact path for " +
                request.name,
            "the registry fetcher contract guarantees a staged artifact"));
        co_return;
      }
      auto bytes = fs->read(*result->artifact_path);
      if (!bytes) {
        publish_error(std::move(bytes.error()));
        co_return;
      }
      auto stored = cap::cache::store_blob(store_root, *bytes, *fs);
      if (!stored) {
        // Store failure: keep the staging root for inspection.
        publish_error(std::move(stored.error()));
        co_return;
      }
      // The store took over placement: remove the staging root and
      // repoint the outcome at the CAS blob (best-effort cleanup).
      std::error_code ec;
      std::filesystem::remove_all(
          std::filesystem::path(*result->artifact_path).parent_path(), ec);
      result->artifact_digest = *stored;
      result->artifact_path = store_root + "/sha256-" + stored->hex();
      outcomes.push_back(
          FetchOutcome{request.name, request.pin.kind, std::move(*result)});
      continue;
    }
    // Path and Git pins pass through uncached (CONTRACTS.md
    // "fetch_cached refinement").
    const ISourceFetcher *fetcher = nullptr;
    switch (request.pin.kind) {
    case SourcePinKind::Path:
      fetcher = dispatch.path;
      break;
    case SourcePinKind::Git:
      fetcher = dispatch.git;
      break;
    case SourcePinKind::Registry:
      fetcher = dispatch.registry; // unreachable: handled above
      break;
    }
    if (fetcher == nullptr) {
      publish_error(make_diagnostic(
          ErrorCode::invalid_input,
          "no fetcher for the pin kind of dependency " + request.name,
          "provide a fetcher for every requested pin kind"));
      co_return;
    }
    auto result = co_await fetcher->fetch_async(request, stop);
    if (!result) {
      publish_error(std::move(result.error()));
      co_return;
    }
    outcomes.push_back(
        FetchOutcome{request.name, request.pin.kind, std::move(*result)});
  }
  session->result = outcomes;
  session->completed.store(true, std::memory_order_release);
  session->flag.notify();
}

} // namespace cap::sources::detail

namespace cap::sources {

FetchAllAwaitable fetch_all(std::span<const FetchRequest> requests,
                            const FetchDispatch &dispatch,
                            const cap::core::StopToken &stop) {
  auto session = std::make_shared<detail::FetchAllSession>();
  // The request list is copied into the frame; the dispatch pointers and
  // the stop token are borrowed (outlive rules per the contract).
  detail::FetchTask task = detail::fetch_all_driver(
      session, std::vector<FetchRequest>(requests.begin(), requests.end()),
      dispatch, stop);
  task.handle.resume(); // runs until the first fetch parks or all complete
  session->driver = std::make_shared<detail::FetchTask>(std::move(task));

  FetchAllAwaitable awaitable;
  awaitable.session_ = std::move(session);
  return awaitable;
}

FetchAllAwaitable fetch_cached(const std::string &store_root,
                               std::span<const FetchRequest> requests,
                               const FetchDispatch &dispatch,
                               const cap::core::IFileSystem &fs,
                               const cap::core::StopToken &stop) {
  auto session = std::make_shared<detail::FetchAllSession>();
  // The request list and store root are copied into the frame; the
  // dispatch pointers, filesystem and stop token are borrowed (outlive
  // rules per the contract).
  detail::FetchTask task = detail::fetch_cached_driver(
      session, store_root,
      std::vector<FetchRequest>(requests.begin(), requests.end()), dispatch,
      &fs, stop);
  task.handle.resume(); // runs until the first fetch parks or all complete
  session->driver = std::make_shared<detail::FetchTask>(std::move(task));

  FetchAllAwaitable awaitable;
  awaitable.session_ = std::move(session);
  return awaitable;
}

} // namespace cap::sources
