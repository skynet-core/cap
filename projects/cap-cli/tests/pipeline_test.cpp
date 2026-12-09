// cap-cli pipeline test: the dependency pipeline stage end-to-end over
// local fixtures (temp workspace, local git repo, 127.0.0.1 fixture
// registry). Normative contract: projects/cap-cli/CONTRACTS.md ("Frozen
// G3 slice — dependency pipeline", 2026-12-08).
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
import cap.cli.pipeline;
import cap.manifest;
import cap.resolver;
import cap.sources;
import cap.sources.coordinator;
import cap.workspace;

namespace {

using cap::core::ErrorCode;
using cap::core::LocalFileSystem;
using cap::core::StopToken;
using cap::manifest::Dependency;
using cap::manifest::DependencyKind;
using cap::sources::FetchDispatch;
using cap::sources::FetchRequest;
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

/// Removes staging roots whose names start with \p prefix.
/// @param[in] prefix Staging name prefix, including the pid component.
void cleanup_staging(const std::string &prefix) {
  for (const auto &entry :
       fs::directory_iterator(fs::temp_directory_path())) {
    if (entry.path().filename().string().rfind(prefix, 0) == 0)
      fs::remove_all(entry.path());
  }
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

/// Drives a fetch awaitable to completion without a coroutine frame.
/// @param[in,out] awaitable The operation's awaitable.
/// @return The driven outcome; aborts after 120 s.
cap::core::Result<std::vector<cap::sources::FetchOutcome>>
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

} // namespace

int main() {
  const LocalFileSystem filesystem;
  const std::string pid_suffix = std::to_string(::getpid());

  // Fixture workspace: virtual root + lib member + app consumer.
  const fs::path root =
      fs::temp_directory_path() / ("cap-pipeline-ws-" + pid_suffix + "-tmp");
  fs::remove_all(root);
  write_file(root / "cap.toml",
             "manifest-version = 1\n\n[workspace]\nmembers = [\"lib\", "
             "\"app\"]\ndefault-members = [\"app\"]\n");
  write_file(root / "lib" / "cap.toml",
             "manifest-version = 1\n\n[package]\nname = \"fixture-lib\"\n"
             "version = \"0.1.0\"\n\n[lib]\nname = \"fixture\"\ntype = "
             "\"static\"\nsources = [\"src/fixture.cpp\"]\n");
  write_file(root / "lib" / "src" / "fixture.cpp", "int fixture;\n");

  // Git fixture: a local repository with one commit (no network).
  const fs::path repo_root =
      fs::temp_directory_path() / ("cap-pipeline-git-" + pid_suffix + "-tmp");
  fs::remove_all(repo_root);
  const fs::path repo = repo_root / "repo";
  fs::create_directories(repo);
  write_file(repo / "lib.txt", "library content\n");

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

  // The app consumer declares all four kinds: a workspace member (path
  // dep on a member), an external path dep, a git dep and a registry
  // dep. The vendor directory is NOT a member (external path pin).
  write_file(
      root / "app" / "cap.toml",
      "manifest-version = 1\n\n[package]\nname = \"fixture-app\"\nversion = "
      "\"0.1.0\"\n\n[dependencies]\nfixture-lib = { path = \"../lib\" "
      "}\nvendor = { path = \"../vendor\" }\ngitdep = { git = \"" +
          repo.string() + "\", rev = \"HEAD\" }\nregdep = { registry = "
          "\"fixture-registry\", version = \"^1.0.0\" }\n");
  write_file(root / "vendor" / "cap.toml", "vendor manifest bytes\n");

  // Registry fixture: artifact + index record (base url = the fixture
  // server; the fetch pin's registry comes from the record).
  const std::string artifact_body = "pipeline artifact bytes\n";
  FixtureServer server;
  server.add("/regdep/1.0.0/artifact", artifact_body);
  const std::uint16_t port = server.start();
  const cap::core::Digest artifact_digest =
      cap::core::Digest::from_bytes(to_bytes(artifact_body));
  const std::vector<cap::cli::RegistryIndexRecord> index{{
      "regdep",
      "1.0.0",
      artifact_digest,
      "http://127.0.0.1:" + std::to_string(port),
  }};

  // Store root for the CAS-backed fetch stage.
  const fs::path store_candidate =
      fs::temp_directory_path() / ("cap-pipeline-store-" + pid_suffix + "-tmp");
  fs::remove_all(store_candidate);
  fs::create_directories(store_candidate);
  auto canonical_store = filesystem.canonicalize(store_candidate.string());
  assert(canonical_store);
  if (!canonical_store) {
    std::fprintf(stderr, "store root canonicalization failed\n");
    std::abort();
  }
  const std::string store_root = *canonical_store;

  auto loaded = cap::workspace::load_workspace(root.string(), filesystem);
  if (!loaded) {
    std::fprintf(stderr, "workspace load failed: %s\n",
                 loaded.error().message.c_str());
    std::abort();
  }
  const cap::workspace::Workspace &workspace = *loaded;
  assert(workspace.members.size() == 2);
  const auto *app = [&]() -> const cap::manifest::Manifest * {
    for (const auto &member : workspace.members)
      if (member.manifest.package && member.manifest.package->name ==
                                           "fixture-app")
        return &member.manifest;
    return nullptr;
  }();
  assert(app);
  assert(app->dependencies.size() == 4);
  const std::string consumer_root =
      (root / "app").string(); // member-relative declarations

  // Fetchers over the same fixtures.
  cap::core::LocalProcessRunner async_runner;
  auto canonical_root = filesystem.canonicalize(root.string());
  assert(canonical_root);
  const cap::sources::PathSourceFetcher path_fetcher(filesystem,
                                                     *canonical_root);
  const cap::sources::GitSourceFetcher git_fetcher(async_runner, filesystem,
                                                   "/usr/bin/git");
  const cap::sources::RegistrySourceFetcher registry_fetcher(
      async_runner, filesystem, "/usr/bin/curl");
  const FetchDispatch dispatch{&path_fetcher, &git_fetcher, &registry_fetcher};
  const StopToken stop;

  // Success: plan (no committed lock) -> requests + rendered lock; the
  // workspace member produces no request; then the fetch stage verifies
  // the path/git/registry kinds end-to-end.
  {
    auto plan = cap::cli::plan_dependency_pipeline(
        workspace, consumer_root, app->dependencies, index, filesystem);
    if (!plan) {
      std::fprintf(stderr, "pipeline plan failed: %s | fix: %s\n",
                   plan.error().message.c_str(),
                   plan.error().remediation.c_str());
      std::abort();
    }
    assert(plan->requests.size() == 3);
    assert(plan->requests[0].name == "vendor");
    assert(plan->requests[0].pin.kind == SourcePinKind::Path);
    assert(plan->requests[0].pin.path == "vendor");
    assert(plan->requests[1].name == "gitdep");
    assert(plan->requests[1].pin.kind == SourcePinKind::Git);
    assert(plan->requests[1].pin.git_url == repo.string());
    assert(plan->requests[1].pin.git_rev == "HEAD");
    assert(plan->requests[2].name == "regdep");
    assert(plan->requests[2].pin.kind == SourcePinKind::Registry);
    assert(plan->requests[2].pin.registry ==
           "http://127.0.0.1:" + std::to_string(port));
    assert(plan->requests[2].pin.version == "1.0.0");
    assert(plan->requests[2].pin.digest);
    assert(*plan->requests[2].pin.digest == artifact_digest);
    assert(plan->lock_toml.rfind("lock-version = 1", 0) == 0);
    assert(plan->lock_toml.find("fixture-lib") != std::string::npos);
    assert(plan->lock_toml.find("fixture-app") != std::string::npos);

    // The fetch stage over the plan's requests: all three verified.
    auto awaitable = cap::sources::fetch_cached(store_root, plan->requests,
                                                dispatch, filesystem, stop);
    auto fetched = drive_all(awaitable);
    if (!fetched) {
      std::fprintf(stderr, "pipeline fetch failed: %s | fix: %s\n",
                   fetched.error().message.c_str(),
                   fetched.error().remediation.c_str());
      std::abort();
    }
    assert(fetched->size() == 3);
    auto vendor_manifest =
        filesystem.read((root / "vendor" / "cap.toml").string());
    assert(vendor_manifest);
    assert((*fetched)[0].result.manifest_digest);
    assert(*(*fetched)[0].result.manifest_digest ==
           cap::core::Digest::from_bytes(*vendor_manifest));
    assert((*fetched)[1].result.tree_digest);
    auto expected_tree = cap::sources::tree_digest(filesystem, repo.string());
    assert(expected_tree);
    assert(*(*fetched)[1].result.tree_digest == *expected_tree);
    assert((*fetched)[2].result.artifact_digest);
    assert(*(*fetched)[2].result.artifact_digest == artifact_digest);
    assert((*fetched)[2].result.artifact_path);
    assert(*(*fetched)[2].result.artifact_path ==
           store_root + "/sha256-" + artifact_digest.hex());
    auto blob = filesystem.read(*(*fetched)[2].result.artifact_path);
    assert(blob && *blob == to_bytes(artifact_body));
  }

  // Drift: a committed cap.lock that does not match the projection fails
  // before any fetch.
  {
    write_file(root / "cap.lock", "lock-version = 1\nstale = true\n");
    auto plan = cap::cli::plan_dependency_pipeline(
        workspace, consumer_root, app->dependencies, index, filesystem);
    if (plan) {
      std::fprintf(stderr, "drift was not detected\n");
      std::abort();
    }
    assert(plan.error().code == ErrorCode::invalid_input);
    assert(plan.error().message.find("drift") != std::string::npos);
  }

  // A committed cap.lock equal to the projection passes.
  {
    fs::remove_all(root / "cap.lock"); // clear the drift fixture
    auto plan = cap::cli::plan_dependency_pipeline(
        workspace, consumer_root, app->dependencies, index, filesystem);
    assert(plan);
    if (!plan) {
      std::fprintf(stderr, "plan for committed lock failed: %s\n",
                   plan.error().message.c_str());
      std::abort();
    }
    write_file(root / "cap.lock", plan->lock_toml);
    auto again = cap::cli::plan_dependency_pipeline(
        workspace, consumer_root, app->dependencies, index, filesystem);
    assert(again);
    if (!again) {
      std::fprintf(stderr, "matching committed lock rejected: %s\n",
                   again.error().message.c_str());
      std::abort();
    }
  }

  // Unsatisfiable requirement: the resolver's missing_resource verbatim.
  {
    std::vector<Dependency> deps = app->dependencies;
    for (auto &dep : deps)
      if (dep.name == "regdep")
        dep.version = "^2.0.0";
    auto plan = cap::cli::plan_dependency_pipeline(workspace, consumer_root,
                                                   deps, index, filesystem);
    if (plan) {
      std::fprintf(stderr, "unsatisfiable requirement was resolved\n");
      std::abort();
    }
    assert(plan.error().code == ErrorCode::missing_resource);
  }

  // Malformed index version: invalid_input naming the record.
  {
    const std::vector<cap::cli::RegistryIndexRecord> bad_index{{
        "regdep",
        "not-a-version",
        artifact_digest,
        "http://127.0.0.1:1",
    }};
    auto plan = cap::cli::plan_dependency_pipeline(
        workspace, consumer_root, app->dependencies, bad_index, filesystem);
    if (plan) {
      std::fprintf(stderr, "malformed index version was accepted\n");
      std::abort();
    }
    assert(plan.error().code == ErrorCode::invalid_input);
    assert(plan.error().message.find("malformed version") !=
           std::string::npos);
  }

  // Shadowing: an external dependency named like a member is an
  // integrity failure (the resolver's rule, verbatim).
  {
    std::vector<Dependency> deps;
    Dependency shadow;
    shadow.name = "fixture-lib"; // the member's package name
    shadow.kind = DependencyKind::Registry;
    shadow.registry = "fixture-registry";
    shadow.version = "^1.0.0";
    deps.push_back(std::move(shadow));
    auto plan = cap::cli::plan_dependency_pipeline(workspace, consumer_root,
                                                   deps, index, filesystem);
    if (plan) {
      std::fprintf(stderr, "shadowing dependency was accepted\n");
      std::abort();
    }
    assert(plan.error().code == ErrorCode::integrity_failure);
  }

  // A path dependency on a member whose name mismatches the member's
  // package name is invalid_input (mirroring the workspace flow).
  {
    std::vector<Dependency> deps;
    Dependency wrong;
    wrong.name = "wrong";
    wrong.kind = DependencyKind::Path;
    wrong.path = "../lib";
    deps.push_back(std::move(wrong));
    auto plan = cap::cli::plan_dependency_pipeline(workspace, consumer_root,
                                                   deps, index, filesystem);
    if (plan) {
      std::fprintf(stderr, "name mismatch was accepted\n");
      std::abort();
    }
    assert(plan.error().code == ErrorCode::invalid_input);
    assert(plan.error().message.find("name mismatch") != std::string::npos);
  }

  // A dependency path that does not exist fails with the propagated
  // canonicalization diagnostic (fail closed before any fetch).
  {
    std::vector<Dependency> deps;
    Dependency missing;
    missing.name = "ghost";
    missing.kind = DependencyKind::Path;
    missing.path = "../does-not-exist";
    deps.push_back(std::move(missing));
    auto plan = cap::cli::plan_dependency_pipeline(workspace, consumer_root,
                                                   deps, index, filesystem);
    if (plan) {
      std::fprintf(stderr, "missing dependency path was accepted\n");
      std::abort();
    }
    assert(plan.error().code == ErrorCode::missing_resource);
  }

  // G5 coverage lift: load_registry_index validation paths, called
  // directly with crafted index files (the CLI happy path runs through
  // fixture1_test; these error paths had no in-suite coverage).
  {
    const fs::path idx_dir = root / "idx-tests";
    fs::create_directories(idx_dir);
    auto expect_index_error = [&](std::string_view name,
                                  std::string_view content,
                                  std::string_view needle) {
      const fs::path p = idx_dir / name;
      write_file(p, std::string(content));
      auto r = cap::cli::load_registry_index(filesystem, p.string());
      if (r) {
        std::fprintf(stderr, "index %.*s was accepted\n",
                     static_cast<int>(name.size()), name.data());
        std::abort();
      }
      assert(r.error().code == ErrorCode::invalid_input);
      assert(r.error().message.find(needle) != std::string::npos);
    };
    // A missing index file: the read diagnostic propagates.
    auto missing = cap::cli::load_registry_index(
        filesystem, (idx_dir / "nope.json").string());
    assert(!missing && missing.error().code == ErrorCode::missing_resource);
    expect_index_error("bad.json", "not json{", "not valid JSON");
    expect_index_error("array.json", "[]", "root must be an object");
    expect_index_error("extra-key.json",
                       R"({"index-version": 1, "records": [], "extra": 1})",
                       "unknown registry index key");
    expect_index_error("missing-keys.json", R"({"index-version": 1})",
                       "must declare index-version and records");
    expect_index_error("version-2.json",
                       R"({"index-version": 2, "records": []})",
                       "unsupported registry index version");
    expect_index_error("records-object.json",
                       R"({"index-version": 1, "records": {}})",
                       "records must be an array");
    expect_index_error("record-int.json",
                       R"({"index-version": 1, "records": [1]})",
                       "record must be an object");
    expect_index_error("field-int.json",
                       R"({"index-version": 1, "records": [{"name": 1}]})",
                       "field must be a string");
    expect_index_error("record-extra.json",
                       R"({"index-version": 1, "records": [{"name": "a", )"
                       R"("version": "1.0.0", "digest": "abc", )"
                       R"("base_url": "http://x", "extra": "y"}]})",
                       "unknown registry index record key");
    expect_index_error("record-missing.json",
                       R"({"index-version": 1, "records": [{"name": "a", )"
                       R"("version": "1.0.0"}]})",
                       "must declare name, version, digest and");
    expect_index_error("short-digest.json",
                       R"({"index-version": 1, "records": [{"name": "a", )"
                       R"("version": "1.0.0", "digest": "abc", )"
                       R"("base_url": "http://x"}]})",
                       "digest must be 64 hex digits");
    const std::string upper64(64, 'A');
    expect_index_error("upper-digest.json",
                       std::string(R"({"index-version": 1, "records": [{)") +
                           R"("name": "a", "version": "1.0.0", "digest": ")" +
                           upper64 +
                           R"(", "base_url": "http://x"}]})",
                       "lowercase hex");
    // The happy path parses: fields land in the record, digest decodes.
    const std::string lower64(64, 'a');
    write_file(idx_dir / "good.json",
               std::string(R"({"index-version": 1, "records": [{)") +
                   R"("name": "pkg", "version": "1.0.0", "digest": ")" +
                   lower64 +
                   R"(", "base_url": "http://127.0.0.1:1"}]})");
    auto good =
        cap::cli::load_registry_index(filesystem, (idx_dir / "good.json").string());
    assert(good && good->size() == 1);
    if (good && good->size() == 1) {
      assert((*good)[0].name == "pkg");
      assert((*good)[0].version == "1.0.0");
      assert((*good)[0].base_url == "http://127.0.0.1:1");
      bool all_aa = true;
      for (const auto byte : (*good)[0].artifact_digest.bytes)
        if (byte != static_cast<std::uint8_t>(0xaa))
          all_aa = false;
      assert(all_aa);
    }
  }

  server.stop();
  fs::remove_all(root);
  fs::remove_all(repo_root);
  fs::remove_all(store_candidate);
  cleanup_staging("cap-git-fetch-" + pid_suffix + "-");
  cleanup_staging("cap-registry-fetch-" + pid_suffix + "-");

  std::printf("cap-cli pipeline: all checks passed\n");
  return 0;
}
