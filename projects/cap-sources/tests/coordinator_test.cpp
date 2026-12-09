// cap-sources coordinator test: sequential fail-fast fetch
// orchestration over the three G2 fetchers (path, git, registry).
// Normative contract: projects/cap-sources/CONTRACTS.md ("Frozen G3
// slice — fetch orchestration", 2026-12-08). Fixtures are local only:
// a temp workspace member, a local git repository (no network) and a
// 127.0.0.1 fixture HTTP server.
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.core.process;
import cap.core.stop_token;
import cap.sources;
import cap.sources.coordinator;

namespace {

using cap::core::ErrorCode;
using cap::core::LocalFileSystem;
using cap::core::StopToken;
using cap::sources::FetchDispatch;
using cap::sources::FetchRequest;
using cap::sources::FetchOutcome;
using cap::sources::SourcePinKind;

namespace fs = std::filesystem;

/// Writes one fixture file with exact bytes.
/// @param[in] path Destination path.
/// @param[in] content Exact file content.
void write_file(const fs::path &path, std::string_view content) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

/// Converts \p s to its exact bytes (std::byte has no implicit char
/// conversion).
/// @param[in] s Source string.
/// @return The source bytes in order.
std::vector<std::byte> to_bytes(std::string_view s) {
  const auto *first = reinterpret_cast<const std::byte *>(s.data());
  return std::vector<std::byte>(first, first + s.size());
}

/// Removes staging roots whose names start with \p prefix — the
/// pid-scoped mkdtemp roots successful fetches keep until the G3 store
/// takes over placement.
/// @param[in] prefix Staging name prefix, including the pid component.
void cleanup_staging(const std::string &prefix) {
  for (const auto &entry :
       fs::directory_iterator(fs::temp_directory_path())) {
    if (entry.path().filename().string().rfind(prefix, 0) == 0)
      fs::remove_all(entry.path());
  }
}

/// Minimal read-only HTTP fixture server: serves a fixed route map on
/// 127.0.0.1 with an ephemeral port; anything else is 404. Test-only:
/// sequential connections, Connection: close, no persistence, no TLS —
/// enough to exercise the registry fetcher's transport contract without
/// a real registry.
class FixtureServer {
public:
  FixtureServer() = default;
  /// Stops the server (idempotent); the destructor stops as well.
  ~FixtureServer() { stop(); }
  /// Not copyable (owns a socket and a thread).
  FixtureServer(const FixtureServer &) = delete;
  /// Not copy-assignable.
  FixtureServer &operator=(const FixtureServer &) = delete;

  /// Adds one route (exact request path to body). Call before start().
  /// @param[in] path Request path to serve.
  /// @param[in] body Exact response body.
  void add(std::string path, std::string body) {
    routes_.emplace_back(std::move(path), std::move(body));
  }

  /// Binds 127.0.0.1:0 and starts the accept thread.
  /// @return The bound port (host byte order).
  std::uint16_t start() {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(listen_fd_ >= 0);
    const int reuse = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse,
                 sizeof reuse);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(::bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr),
                  sizeof addr) == 0);
    assert(::listen(listen_fd_, 8) == 0);
    socklen_t len = sizeof addr;
    assert(::getsockname(listen_fd_, reinterpret_cast<sockaddr *>(&addr),
                         &len) == 0);
    port_ = ::ntohs(addr.sin_port);
    // Bounded accept(): the loop rechecks the running flag every 100 ms
    // so stop() never races a blocking accept.
    timeval tv{0, 100000};
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this] { serve_loop(); });
    return port_;
  }

  /// Stops the accept thread and joins it; closes the listener.
  void stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel))
      return;
    if (thread_.joinable())
      thread_.join();
    ::close(listen_fd_);
    listen_fd_ = -1;
  }

private:
  /// Accept/serve loop until stopped.
  void serve_loop() {
    while (running_.load(std::memory_order_acquire)) {
      sockaddr_in peer{};
      socklen_t peer_len = sizeof peer;
      const int fd =
          ::accept(listen_fd_, reinterpret_cast<sockaddr *>(&peer), &peer_len);
      if (fd < 0)
        continue; // SO_RCVTIMEO wakeup or signal; recheck the flag.
      serve_connection(fd);
    }
  }

  /// Reads one request, routes it, writes the response and closes.
  /// @param[in] fd Connected socket; closed by this function.
  void serve_connection(int fd) {
    std::string request;
    char buf[4096];
    // These fixture requests are header-only and small; read until the
    // header terminator (bounded) or EOF.
    while (request.find("\r\n\r\n") == std::string::npos &&
           request.size() < 16 * sizeof buf) {
      const ssize_t got = ::recv(fd, buf, sizeof buf, 0);
      if (got <= 0)
        break;
      request.append(buf, static_cast<size_t>(got));
    }
    std::string path;
    if (request.rfind("GET ", 0) == 0) {
      const std::size_t end = request.find(' ', 4);
      if (end != std::string::npos)
        path = request.substr(4, end - 4);
    }
    const auto route = std::find_if(
        routes_.begin(), routes_.end(),
        [&](const auto &entry) { return entry.first == path; });
    std::string response;
    if (route != routes_.end()) {
      response = "HTTP/1.1 200 OK\r\nContent-Length: " +
                 std::to_string(route->second.size()) +
                 "\r\nConnection: close\r\n\r\n" + route->second;
    } else {
      response = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n"
                 "Connection: close\r\n\r\n";
    }
    std::size_t written = 0;
    while (written < response.size()) {
      const ssize_t sent = ::send(fd, response.data() + written,
                                  response.size() - written, 0);
      if (sent <= 0)
        break;
      written += static_cast<size_t>(sent);
    }
    ::close(fd);
  }

  /// Accept-loop running flag.
  std::atomic<bool> running_{false};
  /// Listening socket.
  int listen_fd_ = -1;
  /// Bound port (host byte order).
  std::uint16_t port_ = 0;
  /// Accept thread.
  std::thread thread_;
  /// Fixed route map (written before start, read-only while serving).
  std::vector<std::pair<std::string, std::string>> routes_;
};

/// Drives a fetch_all awaitable to completion without a coroutine
/// frame (the documented no-frame poll; the park path is additionally
/// proven by the coroutine probe below).
/// @param[in,out] awaitable The operation's awaitable.
/// @return The driven outcome; aborts after 120 s.
cap::core::Result<std::vector<FetchOutcome>>
drive_all(cap::sources::FetchAllAwaitable &awaitable) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(120);
  while (!awaitable.await_ready()) {
    if (std::chrono::steady_clock::now() > deadline) {
      std::fprintf(stderr, "drive_all: operation timed out\n");
      std::abort();
    }
    std::this_thread::yield();
  }
  return awaitable.await_resume();
}

/// Asserts a failed fetch_all outcome carries the expected code.
/// @param[in] result Failed outcome result.
/// @param[in] expected Expected error code.
/// @param[in] context Test context label.
void expect_error(
    const cap::core::Result<std::vector<FetchOutcome>> &result,
    ErrorCode expected, std::string_view context) {
  const std::string label(context);
  if (result) {
    std::fprintf(stderr, "%s: expected failure\n", label.c_str());
    std::abort();
  }
  assert(!result);
  const cap::core::Diagnostic &diagnostic = result.error();
  if (diagnostic.code != expected) {
    std::fprintf(stderr, "%s: expected code %d, got %d (%s)\n",
                 label.c_str(), static_cast<int>(expected),
                 static_cast<int>(diagnostic.code),
                 diagnostic.message.c_str());
    std::abort();
  }
  assert(diagnostic.code == expected);
  assert(!diagnostic.message.empty());
  assert(diagnostic.severity == cap::core::Severity::error);
}

/// State observed by the main thread in the coroutine park probe.
struct ParkProbe {
  /// Set (release) once the probe coroutine recorded its outcome.
  std::atomic<bool> done{false};
  /// Fetch outcome recorded by the coroutine before \c done.
  std::optional<
      cap::core::Result<std::vector<FetchOutcome>>>
      result;
};

/// Probe task for the coroutine park test (test-only; suspends at start
/// and completion).
struct ProbeTask {
  /// Promise controlling suspension; probes never throw.
  struct promise_type {
    /// Starts suspended so the test controls the first resume.
    /// @return std::suspend_always Always suspends at start.
    std::suspend_always initial_suspend() const noexcept { return {}; }
    /// Suspends at completion so the frame stays inspectable.
    /// @return std::suspend_always Always suspends at end.
    std::suspend_always final_suspend() const noexcept { return {}; }
    /// Completion marker; there is no returned value.
    void return_void() noexcept {}
    /// Probe coroutines never throw; an escape terminates.
    void unhandled_exception() { std::terminate(); }
    /// Builds the task handle for the caller.
    /// @return ProbeTask Handle to the started (suspended) frame.
    ProbeTask get_return_object() {
      return ProbeTask{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
  };
  /// Owning handle to the probe frame.
  std::coroutine_handle<promise_type> handle;
};

/// Coroutine probe: co_awaits one fetch_all operation and records the
/// outcome in \p probe. The parked coroutine is resumed by the
/// operation's completion handoff on the process waiter thread — the
/// nested-composition path (fetch_all driver co_awaiting fetcher
/// awaitables) proven once here.
/// @param[in] requests Requests (copied by fetch_all; borrowed list
///        alive until completion).
/// @param[in] dispatch Per-kind fetchers (alive until completion).
/// @param[in] stop Cancellation token (alive until completion).
/// @param[in,out] probe State observed by the main thread.
ProbeTask probe_fetch_all(std::span<const FetchRequest> requests,
                          const FetchDispatch &dispatch,
                          const StopToken &stop, ParkProbe &probe) {
  probe.result = co_await cap::sources::fetch_all(requests, dispatch, stop);
  probe.done.store(true, std::memory_order_release);
}

/// Coroutine probe: co_awaits one fetch_cached operation and records the
/// outcome in \p probe — the CAS-aware driver's suspend/resume machinery
/// proven through a coroutine (the drive_all tests poll without a frame
/// and never park the fetch_cached driver). The borrowed references must
/// outlive the operation (the same ownership rule as probe_fetch_all).
/// @param[in] store_root CAS root (borrowed; stable for the operation).
/// @param[in] requests Requests (borrowed list alive until completion).
/// @param[in] dispatch Per-kind fetchers (alive until completion).
/// @param[in] fs Filesystem adapter (alive until completion).
/// @param[in] stop Cancellation token (alive until completion).
/// @param[in,out] probe State observed by the main thread.
ProbeTask probe_fetch_cached(const std::string &store_root,
                             std::span<const FetchRequest> requests,
                             const FetchDispatch &dispatch,
                             const cap::core::IFileSystem &fs,
                             const StopToken &stop, ParkProbe &probe) {
  probe.result =
      co_await cap::sources::fetch_cached(store_root, requests, dispatch,
                                          fs, stop);
  probe.done.store(true, std::memory_order_release);
}

} // namespace

int main() {
  // Park-probe tasks are retained until exit (the documented awaitable
  // ownership rule: no destroy while a detached waiter might unwind).
  std::vector<ProbeTask> keep_alive;

  const LocalFileSystem filesystem;
  const std::string pid_suffix = std::to_string(::getpid());

  // Path fixture: a temp workspace with one member whose manifest is
  // the FIPS vector bytes "abc".
  const fs::path workspace_root =
      fs::temp_directory_path() / ("cap-coord-ws-" + pid_suffix + "-tmp");
  fs::remove_all(workspace_root);
  write_file(workspace_root / "cap.toml", "workspace-manifest\n");
  write_file(workspace_root / "member" / "cap.toml", "abc");
  write_file(workspace_root / "member" / "src" / "a.cpp", "int a;\n");

  // Git fixture: a local repository with one commit (no network).
  const fs::path repo_root =
      fs::temp_directory_path() / ("cap-coord-git-" + pid_suffix + "-tmp");
  fs::remove_all(repo_root);
  const fs::path repo = repo_root / "repo";
  fs::create_directories(repo);
  write_file(repo / "lib.txt", "library content\n");
  write_file(repo / "data/nested.txt", "nested\n");

  cap::core::LocalProcessRunner setup_runner;
  auto git = [&](std::vector<std::string> args) {
    cap::core::ProcessSpec spec;
    spec.argv = std::move(args);
    spec.env_allowlist = {"PATH", "HOME"};
    spec.timeout = std::chrono::minutes(1);
    auto result = setup_runner.run(spec);
    if (!result) {
      std::fprintf(stderr, "git fixture setup failed: %s\n",
                   result.error().message.c_str());
      std::abort();
    }
    assert(result->exit_code == 0);
    return result->stdout_text;
  };
  git({"/usr/bin/git", "init", repo.string()});
  git({"/usr/bin/git", "-C", repo.string(), "add", "."});
  git({"/usr/bin/git", "-C", repo.string(), "-c",
       "user.email=cap-test@example.invalid", "-c", "user.name=CAP Test",
       "commit", "-m", "init"});
  std::string head_sha =
      git({"/usr/bin/git", "-C", repo.string(), "rev-parse", "HEAD"});
  while (!head_sha.empty() &&
         (head_sha.back() == '\n' || head_sha.back() == '\r'))
    head_sha.pop_back();

  // Registry fixture: a local HTTP server serving one artifact.
  const std::string artifact_body = "coordinator artifact bytes\n";
  FixtureServer server;
  constexpr const char *registry_dep = "regdep";
  server.add(std::string("/") + registry_dep + "/1.0.0/artifact",
             artifact_body);
  const std::uint16_t port = server.start();
  const std::string registry_base =
      "http://127.0.0.1:" + std::to_string(port);
  const cap::core::Digest artifact_digest =
      cap::core::Digest::from_bytes(to_bytes(artifact_body));

  // The three G2 fetchers + dispatch.
  cap::core::LocalProcessRunner async_runner;
  const cap::sources::PathSourceFetcher path_fetcher(filesystem,
                                                     workspace_root.string());
  const cap::sources::GitSourceFetcher git_fetcher(async_runner, filesystem,
                                                   "/usr/bin/git");
  const cap::sources::RegistrySourceFetcher registry_fetcher(
      async_runner, filesystem, "/usr/bin/curl");
  const FetchDispatch dispatch{&path_fetcher, &git_fetcher, &registry_fetcher};
  const StopToken stop;

  auto path_req = [](std::string name) {
    FetchRequest request;
    request.name = std::move(name);
    request.pin.kind = SourcePinKind::Path;
    request.pin.path = "member";
    return request;
  };
  auto git_req = [&](std::string rev) {
    FetchRequest request;
    request.name = "gitdep";
    request.pin.kind = SourcePinKind::Git;
    request.pin.git_url = repo.string();
    request.pin.git_rev = std::move(rev);
    return request;
  };
  auto registry_req = [&]() {
    FetchRequest request;
    request.name = registry_dep;
    request.pin.kind = SourcePinKind::Registry;
    request.pin.registry = registry_base;
    request.pin.version = "1.0.0";
    request.pin.digest = artifact_digest;
    return request;
  };

  // Expected digests: the member manifest bytes and the fixture
  // repository's own tree digest (git excludes .git by construction).
  const auto expected_tree = cap::sources::tree_digest(filesystem,
                                                       repo.string());
  assert(expected_tree);
  if (!expected_tree) {
    std::fprintf(stderr, "fixture tree digest failed\n");
    std::abort();
  }

  // Success: path + git + registry, in request order, all verified.
  {
    std::vector<FetchRequest> requests;
    requests.push_back(path_req("libmember"));
    requests.push_back(git_req("HEAD"));
    requests.push_back(registry_req());
    auto awaitable = cap::sources::fetch_all(requests, dispatch, stop);
    auto result = drive_all(awaitable);
    if (!result) {
      std::fprintf(stderr, "fetch_all failed: %s | fix: %s\n",
                   result.error().message.c_str(),
                   result.error().remediation.c_str());
      std::abort();
    }
    assert(result->size() == 3);
    assert((*result)[0].name == "libmember");
    assert((*result)[0].kind == SourcePinKind::Path);
    assert((*result)[0].result.manifest_digest);
    assert((*result)[0].result.manifest_digest->hex() ==
           cap::core::Digest::from_bytes(to_bytes("abc")).hex());
    assert((*result)[1].name == "gitdep");
    assert((*result)[1].kind == SourcePinKind::Git);
    assert((*result)[1].result.tree_digest);
    assert(*(*result)[1].result.tree_digest == *expected_tree);
    assert((*result)[2].name == registry_dep);
    assert((*result)[2].kind == SourcePinKind::Registry);
    assert((*result)[2].result.artifact_digest);
    assert(*(*result)[2].result.artifact_digest == artifact_digest);
  }

  // Empty request list: success with zero outcomes.
  {
    std::vector<FetchRequest> none;
    auto awaitable = cap::sources::fetch_all(none, dispatch, stop);
    auto result = drive_all(awaitable);
    if (!result) {
      std::fprintf(stderr, "empty fetch_all failed: %s\n",
                   result.error().message.c_str());
      std::abort();
    }
    assert(result->empty());
  }

  // Fail-fast: a good path fetch followed by an unresolvable git rev
  // yields the git fetcher's missing_resource diagnostic verbatim and
  // no partial outcomes.
  {
    std::vector<FetchRequest> requests;
    requests.push_back(path_req("libmember"));
    requests.push_back(git_req("definitely-not-a-rev"));
    auto awaitable = cap::sources::fetch_all(requests, dispatch, stop);
    auto result = drive_all(awaitable);
    expect_error(result, ErrorCode::missing_resource, "fail-fast git");
  }

  // A requested kind without a dispatch fetcher is invalid_input.
  {
    std::vector<FetchRequest> requests;
    requests.push_back(git_req("HEAD"));
    const FetchDispatch no_git{&path_fetcher, nullptr, &registry_fetcher};
    auto awaitable = cap::sources::fetch_all(requests, no_git, stop);
    auto result = drive_all(awaitable);
    expect_error(result, ErrorCode::invalid_input, "no git fetcher");
  }

  // Stop requested before the operation cancels at the first fetcher
  // entry.
  {
    std::vector<FetchRequest> requests;
    requests.push_back(path_req("libmember"));
    cap::core::StopToken stopped;
    stopped.request_stop();
    auto awaitable = cap::sources::fetch_all(requests, dispatch, stopped);
    auto result = drive_all(awaitable);
    expect_error(result, ErrorCode::cancellation, "stop before start");
  }

  // Park path: a coroutine-driven co_await of fetch_all over a
  // suspending (git) fetch — the nested composition (fetch_all driver
  // co_awaiting a fetcher awaitable, resumed by the process waiter
  // thread). Task and probe stay alive until exit per the ownership
  // rule.
  {
    ParkProbe probe;
    std::vector<FetchRequest> requests;
    requests.push_back(git_req(head_sha));
    auto task = probe_fetch_all(requests, dispatch, stop, probe);
    task.handle.resume(); // runs to the fetch_all park
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(120);
    while (!probe.done.load(std::memory_order_acquire)) {
      if (std::chrono::steady_clock::now() > deadline) {
        std::fprintf(stderr, "park probe timed out\n");
        std::abort();
      }
      std::this_thread::yield();
    }
    assert(probe.result.has_value());
    const cap::core::Result<std::vector<FetchOutcome>> &outcome =
        *probe.result;
    if (!outcome) {
      std::fprintf(stderr, "park probe fetch_all failed: %s\n",
                   outcome.error().message.c_str());
      std::abort();
    }
    assert(outcome->size() == 1);
    assert((*outcome)[0].result.tree_digest);
    assert(*(*outcome)[0].result.tree_digest == *expected_tree);
    keep_alive.emplace_back(std::move(task));
  }

  // fetch_cached (G3 slice 3): registry artifacts cached in the CAS —
  // miss fetches and hands placement over, hit serves the verified blob
  // without any fetch, a corrupted entry fails before any artifact is
  // reported. Path pins pass through uncached.
  {
    const fs::path store_candidate =
        fs::temp_directory_path() / ("cap-coord-store-" + pid_suffix + "-tmp");
    fs::remove_all(store_candidate);
    fs::create_directories(store_candidate);
    auto canonical_store = filesystem.canonicalize(store_candidate.string());
    assert(canonical_store);
    if (!canonical_store) {
      std::fprintf(stderr, "store root canonicalization failed\n");
      std::abort();
    }
    const std::string store_root = *canonical_store;

    // Registry pins without a declared digest: invalid_input before any
    // cache access.
    {
      FetchRequest request;
      request.name = registry_dep;
      request.pin.kind = SourcePinKind::Registry;
      request.pin.registry = registry_base;
      request.pin.version = "1.0.0";
      std::vector<FetchRequest> requests;
      requests.push_back(std::move(request));
      auto awaitable = cap::sources::fetch_cached(store_root, requests,
                                                  dispatch, filesystem, stop);
      auto result = drive_all(awaitable);
      expect_error(result, ErrorCode::invalid_input, "no digest");
    }

    // Stop requested before the operation cancels at the first fetcher
    // entry (the store is empty, so the request misses the cache and
    // reaches the fetcher).
    {
      std::vector<FetchRequest> requests;
      requests.push_back(registry_req());
      cap::core::StopToken stopped;
      stopped.request_stop();
      auto awaitable = cap::sources::fetch_cached(store_root, requests,
                                                  dispatch, filesystem,
                                                  stopped);
      auto result = drive_all(awaitable);
      expect_error(result, ErrorCode::cancellation, "stop before start");
    }

    // Earlier fetch_all registry fetches left staging roots; clear them
    // so the miss handoff check below is exact.
    cleanup_staging("cap-registry-fetch-" + pid_suffix + "-");

    // Miss: fetch via the server, store, hand placement over (the
    // staging root is removed; the outcome points at the CAS blob).
    {
      std::vector<FetchRequest> requests;
      requests.push_back(registry_req());
      auto awaitable =
          cap::sources::fetch_cached(store_root, requests, dispatch,
                                     filesystem, stop);
      auto result = drive_all(awaitable);
      if (!result) {
        std::fprintf(stderr, "fetch_cached miss failed: %s | fix: %s\n",
                     result.error().message.c_str(),
                     result.error().remediation.c_str());
        std::abort();
      }
      assert(result->size() == 1);
      assert((*result)[0].result.artifact_digest);
      assert(*(*result)[0].result.artifact_digest == artifact_digest);
      assert((*result)[0].result.artifact_path);
      const std::string blob_path =
          store_root + "/sha256-" + artifact_digest.hex();
      assert(*(*result)[0].result.artifact_path == blob_path);
      auto blob = filesystem.read(blob_path);
      if (!blob) {
        std::fprintf(stderr, "CAS blob missing after store\n");
        std::abort();
      }
      assert(*blob == to_bytes(artifact_body));
      // The staging root was removed (the store took over placement).
      bool staging_left = false;
      for (const auto &entry : fs::directory_iterator(fs::temp_directory_path())) {
        if (entry.path()
                .filename()
                .string()
                .rfind("cap-registry-fetch-" + pid_suffix + "-", 0) == 0)
          staging_left = true;
      }
      assert(!staging_left);
    }

    // Park path for fetch_cached: a coroutine-driven co_await of
    // fetch_cached over a suspending registry miss — the CAS-aware
    // driver's suspend/resume machinery (the drive_all tests above poll
    // without a frame and never park the driver). The blob is removed
    // first so the probe misses; it re-stores the blob, leaving the
    // state the hit test below expects.
    {
      fs::remove(store_root + "/sha256-" + artifact_digest.hex());
      ParkProbe probe;
      std::vector<FetchRequest> requests;
      requests.push_back(registry_req());
      auto task = probe_fetch_cached(store_root, requests, dispatch,
                                     filesystem, stop, probe);
      task.handle.resume(); // runs to the fetch_cached park
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(120);
      while (!probe.done.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() > deadline) {
          std::fprintf(stderr, "fetch_cached park probe timed out\n");
          std::abort();
        }
        std::this_thread::yield();
      }
      assert(probe.result.has_value());
      const cap::core::Result<std::vector<FetchOutcome>> &outcome =
          *probe.result;
      if (!outcome) {
        std::fprintf(stderr, "fetch_cached park probe failed: %s\n",
                     outcome.error().message.c_str());
        std::abort();
      }
      assert(outcome->size() == 1);
      assert(*(*outcome)[0].result.artifact_digest == artifact_digest);
      keep_alive.emplace_back(std::move(task));
    }

    // Path pin passes through uncached.
    {
      std::vector<FetchRequest> requests;
      requests.push_back(path_req("libmember"));
      auto awaitable =
          cap::sources::fetch_cached(store_root, requests, dispatch,
                                     filesystem, stop);
      auto result = drive_all(awaitable);
      if (!result) {
        std::fprintf(stderr, "fetch_cached path passthrough failed: %s\n",
                     result.error().message.c_str());
        std::abort();
      }
      assert(result->size() == 1);
      assert((*result)[0].kind == SourcePinKind::Path);
      assert((*result)[0].result.manifest_digest);
    }

    // Empty request list: success with zero outcomes.
    {
      std::vector<FetchRequest> none;
      auto awaitable = cap::sources::fetch_cached(store_root, none, dispatch,
                                                  filesystem, stop);
      auto result = drive_all(awaitable);
      if (!result) {
        std::fprintf(stderr, "empty fetch_cached failed: %s\n",
                     result.error().message.c_str());
        std::abort();
      }
      assert(result->empty());
    }

    // Hit with the server DOWN: the verified CAS blob serves the
    // request without any fetch (proves the hit path skips the
    // transport).
    server.stop();
    {
      std::vector<FetchRequest> requests;
      requests.push_back(registry_req());
      auto awaitable =
          cap::sources::fetch_cached(store_root, requests, dispatch,
                                     filesystem, stop);
      auto result = drive_all(awaitable);
      if (!result) {
        std::fprintf(stderr, "fetch_cached hit failed: %s | fix: %s\n",
                     result.error().message.c_str(),
                     result.error().remediation.c_str());
        std::abort();
      }
      assert(result->size() == 1);
      assert(*(*result)[0].result.artifact_digest == artifact_digest);
      assert((*result)[0].result.artifact_path);
      assert(*(*result)[0].result.artifact_path ==
             store_root + "/sha256-" + artifact_digest.hex());
    }

    // Corrupted entry: the store's integrity_failure fails the
    // operation before any artifact is reported (never re-fetches).
    write_file(store_root + "/sha256-" + artifact_digest.hex(), "corrupted");
    {
      std::vector<FetchRequest> requests;
      requests.push_back(registry_req());
      auto awaitable =
          cap::sources::fetch_cached(store_root, requests, dispatch,
                                     filesystem, stop);
      auto result = drive_all(awaitable);
      expect_error(result, ErrorCode::integrity_failure, "corrupted entry");
    }

    fs::remove_all(store_candidate);
  }

  server.stop();
  fs::remove_all(workspace_root);
  fs::remove_all(repo_root);
  cleanup_staging("cap-git-fetch-" + pid_suffix + "-");
  cleanup_staging("cap-registry-fetch-" + pid_suffix + "-");

  std::printf("cap-sources coordinator: all checks passed\n");
  return 0;
}
