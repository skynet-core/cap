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

namespace {

using cap::core::ErrorCode;
using cap::core::LocalFileSystem;
using cap::core::StopToken;
using cap::sources::FetchRequest;
using cap::sources::PathSourceFetcher;
using cap::sources::SourcePin;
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

/// Builds a path-pin fetch request.
/// @param[in] name Dependency name.
/// @param[in] path Declared workspace-relative path.
/// @return FetchRequest Request with a Path pin.
FetchRequest path_request(std::string name, std::string path) {
  FetchRequest request;
  request.name = std::move(name);
  request.pin.kind = SourcePinKind::Path;
  request.pin.path = std::move(path);
  return request;
}

/// Asserts a failed fetch carries the expected code, message and remedy.
/// @param[in] result Failed fetch result.
/// @param[in] expected Expected error code.
/// @param[in] context Test context label.
void expect_error(const cap::core::Result<cap::sources::FetchResult> &result,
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

/// Drives a fetch to completion without a coroutine frame: eager fetches
/// complete immediately; suspending fetches are polled (G2 tests avoid
/// frames except where the park path is the subject; the park path is
/// additionally driven by a dedicated coroutine probe below).
/// @param[in] fetcher Bound fetcher.
/// @param[in] request Fetch request.
/// @param[in] stop Cancellation token.
/// @return Result<FetchResult> The driven outcome; aborts after 30 s.
template <typename Fetcher>
cap::core::Result<cap::sources::FetchResult>
fetch_now(const Fetcher &fetcher, const cap::sources::FetchRequest &request,
          const cap::core::StopToken &stop) {
  auto awaitable = fetcher.fetch_async(request, stop);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!awaitable.await_ready()) {
    if (std::chrono::steady_clock::now() > deadline) {
      std::fprintf(stderr, "fetch_now: operation timed out\n");
      std::abort();
    }
    std::this_thread::yield();
  }
  return awaitable.await_resume();
}

/// State observed by the main thread in the coroutine park probe.
struct ParkProbe {
  /// Set (release) once the probe coroutine recorded its outcome.
  std::atomic<bool> done{false};
  /// Fetch outcome recorded by the coroutine before \c done.
  std::optional<cap::core::Result<cap::sources::FetchResult>> result;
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

/// Coroutine probe: co_awaits one fetch and records the outcome in
/// \p probe. The parked coroutine is resumed by the fetch's completion
/// handoff on the process waiter thread.
/// @param[in] fetcher Bound fetcher.
/// @param[in] request Fetch request (borrowed; alive until completion).
/// @param[in] stop Cancellation token (borrowed; alive until completion).
/// @param[in,out] probe State observed by the main thread.
ProbeTask probe_coroutine(const cap::sources::GitSourceFetcher &fetcher,
                          const cap::sources::FetchRequest &request,
                          const cap::core::StopToken &stop,
                          ParkProbe &probe) {
  probe.result = co_await fetcher.fetch_async(request, stop);
  probe.done.store(true, std::memory_order_release);
}

} // namespace

int main() {
  // Park-probe tasks are retained until exit (the documented awaitable
  // ownership rule: no destroy while a detached waiter might unwind).
  std::vector<ProbeTask> keep_alive;

  // FIPS 180-4 vector pinned by M0: SHA-256("abc").
  constexpr std::string_view kAbcDigest =
      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";

  const fs::path root =
      fs::temp_directory_path() / ("cap-sources-test-" +
                                   std::to_string(::getpid()) + "-tmp");
  fs::remove_all(root);
  write_file(root / "cap.toml", "workspace-manifest\n");
  write_file(root / "member/cap.toml", "abc");
  write_file(root / "member/src/a.cpp", "int a;\n");
  write_file(root / "member2/cap.toml", "abd");
  write_file(root / "empty-member/cap.toml", "");
  write_file(root / "no-manifest/README", "x");
  // Escape alias: a symlink inside the workspace pointing outside it.
  const fs::path outside = fs::temp_directory_path() /
                           ("cap-sources-outside-" +
                            std::to_string(::getpid()) + "-tmp");
  fs::remove_all(outside);
  write_file(outside / "cap.toml", "abc");
  fs::create_symlink(outside, root / "escape");

  const LocalFileSystem filesystem;
  const PathSourceFetcher fetcher(filesystem, root.string());
  const StopToken stop;

  // Golden: the exact member manifest bytes digest (FIPS vector).
  {
    auto result = fetch_now(fetcher, path_request("member", "member"), stop);
    assert(result);
    if (!result) {
      std::fprintf(stderr, "golden fetch failed: %s\n",
                   result.error().message.c_str());
      std::abort();
    }
    assert(result->manifest_digest->hex() == kAbcDigest);
  }

  // Determinism: identical inputs produce identical digests.
  {
    auto first = fetch_now(fetcher, path_request("member", "member"), stop);
    auto second = fetch_now(fetcher, path_request("member", "member"), stop);
    assert(first && second);
    assert(first->manifest_digest == second->manifest_digest);
  }

  // Content sensitivity: different manifest bytes, different digest.
  {
    auto other = fetch_now(fetcher, path_request("member2", "member2"), stop);
    auto member = fetch_now(fetcher, path_request("member", "member"), stop);
    assert(other && member);
    assert(other->manifest_digest != member->manifest_digest);
    // Empty manifest is a valid distinct content.
    auto empty = fetch_now(fetcher, path_request("empty", "empty-member"), stop);
    assert(empty);
    assert(empty->manifest_digest->hex() ==
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  }

  // Dot-dot components are rejected even when they would resolve inside.
  {
    expect_error(fetch_now(fetcher, path_request("m", "member/src/../.."), stop),
                 ErrorCode::invalid_input, "dot-dot component");
  }

  // Containment and grammar negatives.
  {
    expect_error(fetch_now(fetcher, path_request("m", "member/../member2"), stop),
                 ErrorCode::invalid_input, "dot-dot component");
    expect_error(fetch_now(fetcher, path_request("m", "/etc"), stop),
                 ErrorCode::invalid_input, "absolute path");
    expect_error(fetch_now(fetcher, path_request("m", ""), stop),
                 ErrorCode::invalid_input, "empty path");
    expect_error(fetch_now(fetcher, path_request("m", "member/"), stop),
                 ErrorCode::invalid_input, "trailing separator");
    expect_error(fetch_now(fetcher, path_request("m", "./member"), stop),
                 ErrorCode::invalid_input, "dot component");
    // A symlinked member that resolves outside the workspace fails closed.
    expect_error(fetch_now(fetcher, path_request("m", "escape"), stop),
                 ErrorCode::integrity_failure, "symlink escape");
    // Missing member directory.
    expect_error(fetch_now(fetcher, path_request("m", "ghost"), stop),
                 ErrorCode::missing_resource, "missing member");
  }

  // Missing member manifest.
  {
    expect_error(fetch_now(fetcher, path_request("m", "no-manifest"), stop),
                 ErrorCode::missing_resource, "missing manifest");
  }

  // Non-path pins are unsupported in this slice.
  {
    FetchRequest git_request;
    git_request.name = "gitdep";
    git_request.pin.kind = SourcePinKind::Git;
    git_request.pin.git_url = "https://example.invalid/g.git";
    git_request.pin.git_rev = "v1";
    expect_error(fetch_now(fetcher, git_request, stop),
                 ErrorCode::unsupported_capability, "git pin");
    FetchRequest registry_request;
    registry_request.name = "regdep";
    registry_request.pin.kind = SourcePinKind::Registry;
    registry_request.pin.registry = "example";
    registry_request.pin.version = "1.0.0";
    expect_error(fetch_now(fetcher, registry_request, stop),
                 ErrorCode::unsupported_capability, "registry pin");
  }

  // Stop cancellation is observed at entry.
  {
    StopToken stopped;
    stopped.request_stop();
    expect_error(fetch_now(fetcher, path_request("member", "member"), stopped),
                 ErrorCode::cancellation, "stop requested");
  }

  // Missing workspace root.
  {
    const PathSourceFetcher bad_root(filesystem,
                                     (root / "ghost-root").string());
    expect_error(fetch_now(bad_root, path_request("member", "member"), stop),
                 ErrorCode::missing_resource, "missing root");
  }

  fs::remove_all(root);
  fs::remove_all(outside);
  // Tree digest v1: canonical content digest (goldens computed from the
  // v1 framing independently at authoring time).
  {
    const fs::path tree_root =
        fs::temp_directory_path() / ("cap-sources-tree-" +
                                     std::to_string(::getpid()) + "-tmp");
    fs::remove_all(tree_root);
    fs::create_directories(tree_root / "empty");

    // Empty tree digests as SHA-256 of the empty buffer.
    {
      auto digest = cap::sources::tree_digest(
          filesystem, (tree_root / "empty").string());
      assert(digest);
      if (!digest) {
        std::fprintf(stderr, "empty tree digest failed\n");
        std::abort();
      }
      assert(digest->hex() ==
             "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    }

    // Single-file golden.
    write_file(tree_root / "single/a", "abc");
    {
      auto digest = cap::sources::tree_digest(
          filesystem, (tree_root / "single").string());
      assert(digest);
      assert(digest->hex() ==
             "55726b7abfbe6468f6d7e95966cc9cc24af9f62d1111ad00ba21b0fc293ff277");
    }

    // Nested files: lexicographic relative-path order; deterministic.
    {
      const fs::path nested = tree_root / "nested";
      write_file(nested / "three.txt", "333"); // written out of order
      write_file(nested / "b/two.txt", "22");
      write_file(nested / "a/one.txt", "1");
      auto digest = cap::sources::tree_digest(filesystem, nested.string());
      assert(digest);
      assert(digest->hex() ==
             "8061d9372e6a0eabd552f1f090ca42be71fa16719c2d5367ad35ad486e4ea19d");
      auto again = cap::sources::tree_digest(filesystem, nested.string());
      assert(again && again->hex() == digest->hex());
    }

    // Directory alias (symlinked directory) fails closed.
    {
      const fs::path alias = tree_root / "alias";
      write_file(alias / "real/cap.toml", "abc");
      fs::create_symlink(alias / "real", alias / "link");
      auto digest = cap::sources::tree_digest(filesystem, alias.string());
      assert(!digest);
      if (digest) {
        std::fprintf(stderr, "alias tree was digested\n");
        std::abort();
      }
      assert(digest.error().code == cap::core::ErrorCode::integrity_failure);
    }

    // Dangling symlink fails closed with the read diagnostic.
    {
      const fs::path dangling = tree_root / "dangling";
      fs::create_directories(dangling);
      fs::create_symlink(tree_root / "nonexistent-target",
                         dangling / "broken");
      auto digest = cap::sources::tree_digest(filesystem, dangling.string());
      assert(!digest);
      if (digest) {
        std::fprintf(stderr, "dangling tree was digested\n");
        std::abort();
      }
      assert(digest.error().code == cap::core::ErrorCode::missing_resource);
    }

    // Non-regular, non-directory entry (FIFO) fails closed.
    {
      const fs::path fifo_root = tree_root / "fifo";
      fs::create_directories(fifo_root);
      const std::string pipe = (fifo_root / "pipe").string();
      if (::mkfifo(pipe.c_str(), 0600) != 0) {
        std::fprintf(stderr, "mkfifo failed\n");
        std::abort();
      }
      auto digest = cap::sources::tree_digest(filesystem, fifo_root.string());
      assert(!digest);
      if (digest) {
        std::fprintf(stderr, "fifo tree was digested\n");
        std::abort();
      }
      assert(digest.error().code ==
             cap::core::ErrorCode::unsupported_capability);
    }
    // Missing tree root fails closed.
    {
      auto digest = cap::sources::tree_digest(
          filesystem, (tree_root / "ghost-root").string());
      assert(!digest);
      if (digest) {
        std::fprintf(stderr, "missing tree root was digested\n");
        std::abort();
      }
      assert(digest.error().code == cap::core::ErrorCode::missing_resource);
    }
    fs::remove_all(tree_root);
  }

  // Git source fetcher (G2): a fixture repository is built with the
  // synchronous runner; the fetcher drives git through the awaitable
  // process contract and verifies the checkout with tree digest v1.
  {
    const fs::path repo_root =
        fs::temp_directory_path() / ("cap-git-src-" +
                                     std::to_string(::getpid()) + "-tmp");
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
      assert(result);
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
    git({"/usr/bin/git", "-C", repo.string(), "tag", "v1"});
    std::string head_sha = git({"/usr/bin/git", "-C", repo.string(),
                                "rev-parse", "HEAD"});
    while (!head_sha.empty() &&
           (head_sha.back() == '\n' || head_sha.back() == '\r'))
      head_sha.pop_back();

    const cap::core::LocalProcessRunner async_runner;
    const cap::sources::GitSourceFetcher git_fetcher(async_runner,
                                                     filesystem,
                                                     "/usr/bin/git");
    const cap::core::StopToken stop;

    auto git_request = [&](std::string rev, std::string url = {}) {
      FetchRequest request;
      request.name = "gitdep";
      request.pin.kind = cap::sources::SourcePinKind::Git;
      request.pin.git_url = url.empty() ? repo.string() : std::move(url);
      request.pin.git_rev = std::move(rev);
      return request;
    };

    // Expected content digest: the fixture repository's own tree digest.
    auto expected = cap::sources::tree_digest(filesystem, repo.string());
    assert(expected);
    if (!expected) {
      std::fprintf(stderr, "fixture tree digest failed\n");
      std::abort();
    }

    // HEAD rev: clone, resolve, checkout and verify.
    {
      auto result = fetch_now(git_fetcher, git_request("HEAD"), stop);
      if (!result) {
        std::fprintf(stderr, "HEAD fetch failed: %s | fix: %s\n",
                     result.error().message.c_str(),
                     result.error().remediation.c_str());
        std::abort();
      }
      assert(result);
      assert(result->tree_digest);
      assert(*result->tree_digest == *expected);
      assert(!result->manifest_digest);
    }
    // Tag and commit-sha revs resolve to the same verified content.
    {
      auto tagged = fetch_now(git_fetcher, git_request("v1"), stop);
      assert(tagged && tagged->tree_digest);
      assert(*tagged->tree_digest == *expected);
      auto pinned = fetch_now(git_fetcher, git_request(head_sha), stop);
      assert(pinned && pinned->tree_digest);
      assert(*pinned->tree_digest == *expected);
    }
    // Unknown rev: the rev-parse failure is missing_resource.
    expect_error(fetch_now(git_fetcher, git_request("definitely-not-a-rev"),
                           stop),
                 cap::core::ErrorCode::missing_resource, "unknown rev");
    // Uncloneable url: the clone failure is missing_resource.
    expect_error(fetch_now(git_fetcher,
                           git_request("HEAD", "/nonexistent-git-repo-xyz"),
                           stop),
                 cap::core::ErrorCode::missing_resource, "bad url");
    // Non-git pin on the git fetcher is unsupported.
    expect_error(fetch_now(git_fetcher, path_request("member", "member"),
                           stop),
                 cap::core::ErrorCode::unsupported_capability, "path pin");
    // Git pin missing url or rev is invalid input.
    {
      FetchRequest request;
      request.name = "gitdep";
      request.pin.kind = cap::sources::SourcePinKind::Git;
      request.pin.git_url = repo.string();
      request.pin.git_rev = "";
      expect_error(fetch_now(git_fetcher, request, stop),
                   cap::core::ErrorCode::invalid_input, "empty rev");
      request.pin.git_rev = "v1";
      request.pin.git_url = "";
      expect_error(fetch_now(git_fetcher, request, stop),
                   cap::core::ErrorCode::invalid_input, "empty url");
    }
    // Stop requested before the operation cancels at entry.
    {
      cap::core::StopToken stopped;
      stopped.request_stop();
      expect_error(fetch_now(git_fetcher, git_request("HEAD"), stopped),
                   cap::core::ErrorCode::cancellation, "stop before start");
    }

    // Park path: a coroutine-driven await exercises
    // FetchAwaitable::await_suspend (the driver's completion resumes the
    // coroutine on the process waiter thread). Ownership rule: task and
    // probe stay alive until exit — no destroy while a detached waiter
    // might still be unwinding.
    {
      ParkProbe probe;
      FetchRequest request = git_request("HEAD");
      auto task =
          probe_coroutine(git_fetcher, request, stop, probe);
      task.handle.resume(); // runs to the FetchAwaitable park
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(60);
      while (!probe.done.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() > deadline) {
          std::fprintf(stderr, "park probe timed out\n");
          std::abort();
        }
        std::this_thread::yield();
      }
      assert(probe.result.has_value());
      const cap::core::Result<cap::sources::FetchResult> &outcome =
          *probe.result;
      assert(outcome);
      if (!outcome || !outcome->tree_digest) {
        std::fprintf(stderr, "park probe fetch failed\n");
        std::abort();
      }
      assert(*outcome->tree_digest == *expected);
      keep_alive.emplace_back(std::move(task));
    }

    fs::remove_all(repo_root);
    // Clean the staging roots successful fetches left behind (the G3
    // store takes over artifact placement later).
    cleanup_staging("cap-git-fetch-" + std::to_string(::getpid()) + "-");
  }

  // Registry source fetcher (G2): a local fixture HTTP server serves a
  // known artifact; the fetcher downloads it with curl over the
  // awaitable process contract and verifies the declared digest.
  {
    const std::string artifact_body = "registry artifact bytes\n";
    FixtureServer server;
    constexpr const char *dep_name = "regdep";
    server.add(std::string("/") + dep_name + "/1.0.0/artifact",
               artifact_body);
    const std::uint16_t port = server.start();
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    cap::core::LocalProcessRunner async_runner;
    const cap::sources::RegistrySourceFetcher registry_fetcher(
        async_runner, filesystem, "/usr/bin/curl");
    const cap::core::StopToken stop;

    const std::vector<std::byte> artifact_bytes = to_bytes(artifact_body);
    const cap::core::Digest expected_digest =
        cap::core::Digest::from_bytes(artifact_bytes);
    const cap::core::Digest wrong_digest =
        cap::core::Digest::from_bytes(to_bytes("other"));

    auto registry_request = [&](std::string version,
                                std::optional<cap::core::Digest> digest,
                                const std::string &registry) {
      FetchRequest request;
      request.name = dep_name;
      request.pin.kind = cap::sources::SourcePinKind::Registry;
      request.pin.registry = registry;
      request.pin.version = std::move(version);
      request.pin.digest = std::move(digest);
      return request;
    };

    // Success: verified digest, staged artifact with exact bytes.
    {
      auto result = fetch_now(
          registry_fetcher,
          registry_request("1.0.0", expected_digest, base), stop);
      if (!result) {
        std::fprintf(stderr, "registry fetch failed: %s | fix: %s\n",
                     result.error().message.c_str(),
                     result.error().remediation.c_str());
        std::abort();
      }
      assert(result->artifact_digest);
      assert(*result->artifact_digest == expected_digest);
      assert(result->artifact_path);
      auto staged = filesystem.read(*result->artifact_path);
      if (!staged) {
        std::fprintf(stderr, "staged artifact unreadable\n");
        std::abort();
      }
      assert(staged);
      assert(*staged == artifact_bytes);
    }
    // Digest mismatch on real served bytes: integrity_failure.
    expect_error(
        fetch_now(registry_fetcher,
                  registry_request("1.0.0", wrong_digest, base), stop),
        cap::core::ErrorCode::integrity_failure, "digest mismatch");
    // Unknown artifact (fixture 404): curl --fail -> transient_io.
    expect_error(
        fetch_now(registry_fetcher,
                  registry_request("9.9.9", expected_digest, base), stop),
        cap::core::ErrorCode::transient_io, "http 404");
    // Missing declared digest: invalid_input (no trust without it).
    expect_error(
        fetch_now(
            registry_fetcher,
            registry_request("1.0.0", std::nullopt, base), stop),
        cap::core::ErrorCode::invalid_input, "no digest");
    // Missing version / base url: invalid_input.
    expect_error(
        fetch_now(registry_fetcher,
                  registry_request("", expected_digest, base), stop),
        cap::core::ErrorCode::invalid_input, "no version");
    expect_error(fetch_now(registry_fetcher,
                           registry_request("1.0.0", expected_digest, ""),
                           stop),
                 cap::core::ErrorCode::invalid_input, "no base url");
    // Non-registry pin on the registry fetcher is unsupported.
    expect_error(fetch_now(registry_fetcher, path_request("member", "member"),
                           stop),
                 cap::core::ErrorCode::unsupported_capability, "path pin");
    // Stop requested before the operation cancels at entry.
    {
      cap::core::StopToken stopped;
      stopped.request_stop();
      expect_error(fetch_now(registry_fetcher,
                             registry_request("1.0.0", expected_digest,
                                              base),
                             stopped),
                   cap::core::ErrorCode::cancellation, "stop before start");
    }

    server.stop();
    cleanup_staging("cap-registry-fetch-" + std::to_string(::getpid()) +
                    "-");
  }

  std::printf("cap-sources: all checks passed\n");
  return 0;
}
