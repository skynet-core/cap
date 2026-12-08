#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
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
  assert(!result);
  if (result) {
    const std::string label(context);
    std::fprintf(stderr, "%s: expected failure\n", label.c_str());
    std::abort();
  }
  const cap::core::Diagnostic &diagnostic = result.error();
  assert(diagnostic.code == expected);
  assert(!diagnostic.message.empty());
  assert(diagnostic.severity == cap::core::Severity::error);
}

/// Drives a fetch to completion without a coroutine frame: path fetches
/// complete eagerly inside fetch_async; the bounded poll is retained for
/// generality (G2 tests avoid frames — the park path is proven by the
/// cap.core.sync EventFlag suites).
/// @param[in] fetcher Bound fetcher.
/// @param[in] request Fetch request.
/// @param[in] stop Cancellation token.
/// @return Result<FetchResult> The driven outcome; aborts after 30 s.
cap::core::Result<cap::sources::FetchResult>
fetch_now(const cap::sources::PathSourceFetcher &fetcher,
          const cap::sources::FetchRequest &request,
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

} // namespace

int main() {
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
    assert(result->manifest_digest.hex() == kAbcDigest);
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
    assert(empty->manifest_digest.hex() ==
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

  std::printf("cap-sources path fetcher: all checks passed\n");
  return 0;
}
