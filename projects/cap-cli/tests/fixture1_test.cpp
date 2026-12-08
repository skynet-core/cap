// cap-cli Fixture 1: the end-to-end consumer build — a workspace whose
// consumer declares git, path, workspace and registry (fixture)
// dependencies; `cap build` (run_standalone) resolves SemVer, fetches
// with digest verification, writes the lockfile, builds all targets and
// the artifact runs and prints the expected output (goal doc fixture 1).
// The Fixture 2 cache rules are exercised at CLI level: a corrupted
// store entry fails before any artifact is reported, and a manifest
// edit after the lock fails with lockfile drift.
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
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
import cap.cli.pipeline;
import cap.cli.standalone;

namespace {

using cap::core::ErrorCode;
using cap::core::LocalFileSystem;
using cap::core::LocalProcessRunner;

namespace fs = std::filesystem;

/// Writes one fixture file with exact bytes.
/// @param[in] path Destination path.
/// @param[in] content Exact file content.
void write_file(const fs::path &path, std::string_view content) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

/// Converts \p s to its exact bytes.
/// @param[in] s Source string.
/// @return The source bytes in order.
std::vector<std::byte> to_bytes(std::string_view s) {
  const auto *first = reinterpret_cast<const std::byte *>(s.data());
  return std::vector<std::byte>(first, first + s.size());
}

/// Minimal read-only HTTP fixture server (test-only; sequential,
/// Connection: close, no persistence, no TLS).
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
        continue;
      serve_connection(fd);
    }
  }

  /// Reads one request, routes it, writes the response and closes.
  /// @param[in] fd Connected socket; closed by this function.
  void serve_connection(int fd) {
    std::string request;
    char buf[4096];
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

/// Runs the build command and fails the test with the diagnostic.
/// @param[in] args Command arguments.
/// @return The build output on success.
cap::cli::StandaloneOutput run_build(
    const std::vector<std::string_view> &args) {
  auto result = cap::cli::run_standalone(args);
  if (!result) {
    std::fprintf(stderr, "build failed: [%d] %s | fix: %s\n",
                 static_cast<int>(result.error().code),
                 result.error().message.c_str(),
                 result.error().remediation.c_str());
    std::abort();
  }
  return std::move(*result);
}

/// Copies \p args minus one flag and its value.
/// @param[in] args Source arguments.
/// @param[in] flag Flag to remove (with its value).
/// @return The filtered arguments.
std::vector<std::string_view> without(std::span<const std::string_view> args,
                                      std::string_view flag) {
  std::vector<std::string_view> out;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] == flag) {
      ++i; // skip the flag and its value
      continue;
    }
    out.push_back(args[i]);
  }
  return out;
}

} // namespace

int main() {
  const LocalFileSystem filesystem;
  const std::string pid_suffix = std::to_string(::getpid());

  // Fixture workspace: virtual root + lib member + app consumer with
  // all four dependency kinds.
  const fs::path root =
      fs::temp_directory_path() / ("cap-fixture1-ws-" + pid_suffix + "-tmp");
  fs::remove_all(root);
  write_file(root / "cap.toml",
             "manifest-version = 1\n\n[workspace]\nmembers = [\"lib\", "
             "\"app\"]\ndefault-members = [\"app\"]\n");
  write_file(root / "lib" / "cap.toml",
             "manifest-version = 1\n\n[package]\nname = \"fixture-lib\"\n"
             "version = \"0.1.0\"\n\n[lib]\nname = \"fixture\"\ntype = "
             "\"static\"\nsources = [\"src/fixture.cpp\"]\n");
  write_file(root / "lib" / "src" / "fixture.cpp",
             "int fixture_value() { return 42; }\n");

  // Git fixture: a local repository with one commit (no network).
  const fs::path repo_root =
      fs::temp_directory_path() /
      ("cap-fixture1-git-" + pid_suffix + "-tmp");
  fs::remove_all(repo_root);
  const fs::path repo = repo_root / "repo";
  fs::create_directories(repo);
  write_file(repo / "lib.txt", "library content\n");
  {
    LocalProcessRunner setup_runner;
    auto git = [&](std::vector<std::string> argv) {
      cap::core::ProcessSpec spec;
      spec.argv = std::move(argv);
      spec.env_allowlist = {"PATH", "HOME"};
      spec.timeout = std::chrono::minutes(1);
      auto result = setup_runner.run(spec);
      if (!result) {
        std::fprintf(stderr, "git fixture setup failed: %s\n",
                     result.error().message.c_str());
        std::abort();
      }
      assert(result->exit_code == 0);
    };
    git({"/usr/bin/git", "init", repo.string()});
    git({"/usr/bin/git", "-C", repo.string(), "add", "."});
    git({"/usr/bin/git", "-C", repo.string(), "-c",
         "user.email=cap-test@example.invalid", "-c", "user.name=CAP Test",
         "commit", "-m", "init"});
  }

  // The app consumer: one bin (prints the expected output) + the four
  // dependency kinds; the vendor directory is NOT a member.
  write_file(root / "app" / "cap.toml",
             "manifest-version = 1\n\n[package]\nname = \"fixture-app\"\n"
             "version = \"0.1.0\"\n\n[dependencies]\nfixture-lib = { "
             "path = \"../lib\" }\nvendor = { path = \"../vendor\" "
             "}\ngitdep = { git = \"" +
                 repo.string() + "\", rev = \"HEAD\" }\nregdep = { "
                 "registry = \"fixture-registry\", version = \"^1.0.0\" "
                 "}\n\n[[bin]]\nname = \"app\"\nentry = \"src/main.cpp\"\n"
                 "sources = [\"src/main.cpp\"]\n");
  write_file(root / "app" / "src" / "main.cpp",
             "#include <iostream>\n\nint main() {\n"
             "  std::cout << \"fixture1 ok\\n\";\n"
             "  return 0;\n}\n");
  write_file(root / "vendor" / "cap.toml", "vendor manifest bytes\n");

  // Registry fixture: artifact + frozen v1 JSON index.
  const std::string artifact_body = "fixture1 artifact bytes\n";
  FixtureServer server;
  server.add("/regdep/1.0.0/artifact", artifact_body);
  const std::uint16_t port = server.start();
  const cap::core::Digest artifact_digest =
      cap::core::Digest::from_bytes(to_bytes(artifact_body));
  const fs::path index_path =
      fs::temp_directory_path() / ("cap-fixture1-index-" + pid_suffix +
                                   ".json");
  fs::remove_all(index_path);
  write_file(
      index_path,
      std::string("{\"index-version\": 1, \"records\": [{\"name\": "
                  "\"regdep\", \"version\": \"1.0.0\", \"digest\": \"") +
          artifact_digest.hex() + "\", \"base_url\": \"http://127.0.0.1:" +
          std::to_string(port) + "\"}]}");

  const std::string manifest_path = (root / "app" / "cap.toml").string();
  const std::string index_str = index_path.string();
  const std::vector<std::string_view> base_args{
      "--manifest-path", manifest_path, "--cc",
      "/usr/bin/gcc",       "--cxx", "/usr/bin/g++",
      "--ar",               "/usr/bin/ar",
      "--git",              "/usr/bin/git",
      "--curl",             "/usr/bin/curl",
      "--registry-index",   index_str};

  // Flag gates: each required flag is named when its kind is declared.
  {
    auto args = without(base_args, "--git");
    auto result = cap::cli::run_standalone(args);
    assert(!result &&
           result.error().message.find("--git is required") !=
               std::string::npos);
  }
  {
    auto args = without(base_args, "--registry-index");
    auto result = cap::cli::run_standalone(args);
    assert(!result &&
           result.error().message.find("--registry-index is required") !=
               std::string::npos);
  }

  // The Fixture 1 build: resolve, fetch (verified), lock, build.
  const auto output = run_build(base_args);
  assert(!output.artifacts.empty());
  assert(output.help.empty());
  assert(!output.compdb.empty());

  // The artifact runs and prints the expected output.
  {
    LocalProcessRunner runner;
    cap::core::ProcessSpec spec;
    spec.argv = {output.artifacts.front()};
    spec.env_allowlist = {"PATH", "HOME"};
    spec.timeout = std::chrono::minutes(1);
    auto result = runner.run(spec);
    assert(result);
    if (!result) {
      std::fprintf(stderr, "artifact run failed: %s\n",
                   result.error().message.c_str());
      std::abort();
    }
    assert(result->exit_code == 0);
    assert(result->stdout_text.find("fixture1 ok") != std::string::npos);
  }

  // The lockfile was written (canonical v1, member rows present).
  {
    auto lock = filesystem.read((root / "cap.lock").string());
    assert(lock);
    if (!lock) {
      std::fprintf(stderr, "cap.lock was not written\n");
      std::abort();
    }
    const std::string text(reinterpret_cast<const char *>(lock->data()),
                           lock->size());
    assert(text.rfind("lock-version = 1", 0) == 0);
    assert(text.find("fixture-lib") != std::string::npos);
    assert(text.find("fixture-app") != std::string::npos);
  }

  // The registry artifact was published into the CAS store.
  const std::string store_blob =
      (root / ".cap" / "store" /
       ("sha256-" + artifact_digest.hex())).string();
  {
    auto blob = filesystem.read(store_blob);
    assert(blob);
    if (!blob) {
      std::fprintf(stderr, "CAS store blob missing\n");
      std::abort();
    }
    assert(*blob == to_bytes(artifact_body));
  }

  // Fixture 2 rule at CLI level: a corrupted store entry fails with
  // the digest-mismatch diagnostic before any artifact is reported.
  write_file(store_blob, "corrupted");
  {
    auto result = cap::cli::run_standalone(base_args);
    assert(!result);
    if (result) {
      std::fprintf(stderr, "corrupted store entry was accepted\n");
      std::abort();
    }
    assert(result.error().code == ErrorCode::integrity_failure);
  }

  // Fixture 6 rule at CLI level: a manifest edit after the lock fails
  // with lockfile drift (before any fetch).
  write_file(store_blob, artifact_body); // restore for a clean drift run
  const std::string app_manifest =
      (root / "app" / "cap.toml").string();
  {
    auto original = filesystem.read(app_manifest);
    assert(original);
    std::string text(reinterpret_cast<const char *>(original->data()),
                     original->size());
    text += "# edited after the lock\n";
    write_file(app_manifest, text);
    auto result = cap::cli::run_standalone(base_args);
    assert(!result);
    if (result) {
      std::fprintf(stderr, "lockfile drift was not detected\n");
      std::abort();
    }
    assert(result.error().code == ErrorCode::invalid_input);
    assert(result.error().message.find("drift") != std::string::npos);
    // Restore the exact manifest bytes (the committed lock matches
    // them again).
    write_file(app_manifest,
               std::string_view(reinterpret_cast<const char *>(original->data()),
                                original->size()));
  }

  // A second identical build succeeds from the committed lock + the
  // verified store (the registry hit needs no transport: stop the
  // fixture server first).
  server.stop();
  {
    const auto again = run_build(base_args);
    assert(!again.artifacts.empty());
  }

  // Fixture 2: frozen rebuild — committed lockfile, EMPTY build cache
  // (the build root is wiped: outputs + action cache), intact verified
  // source store: the build reproduces from the verified cache with the
  // registry transport down.
  {
    fs::remove_all(root / ".cap" / "build");
    const auto rebuilt = run_build(base_args);
    assert(!rebuilt.artifacts.empty());
    // The reproduced artifact runs and prints the expected output.
    {
      cap::core::LocalProcessRunner runner;
      cap::core::ProcessSpec spec;
      spec.argv = {rebuilt.artifacts.front()};
      spec.env_allowlist = {"PATH", "HOME"};
      spec.timeout = std::chrono::minutes(1);
      auto result = runner.run(spec);
      assert(result && result->exit_code == 0);
      if (!result || result->exit_code != 0)
        std::abort();
      assert(result->stdout_text.find("fixture1 ok") != std::string::npos);
    }
    // A corrupted verified-cache entry fails the rebuild before any
    // artifact is reported (the Fixture 2 rule).
    write_file(root / ".cap" / "store" /
                   ("sha256-" + artifact_digest.hex()),
               "corrupted");
    auto corrupted = cap::cli::run_standalone(base_args);
    assert(!corrupted);
    if (corrupted) {
      std::fprintf(stderr, "corrupted store entry was accepted\n");
      std::abort();
    }
    assert(corrupted.error().code == ErrorCode::integrity_failure);
  }

  fs::remove_all(root);
  fs::remove_all(repo_root);
  fs::remove_all(index_path);

  std::printf("cap-cli fixture1: all checks passed\n");
  return 0;
}
