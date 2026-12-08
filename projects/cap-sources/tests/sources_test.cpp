#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
    auto result = fetcher.fetch(path_request("member", "member"), stop);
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
    auto first = fetcher.fetch(path_request("member", "member"), stop);
    auto second = fetcher.fetch(path_request("member", "member"), stop);
    assert(first && second);
    assert(first->manifest_digest == second->manifest_digest);
  }

  // Content sensitivity: different manifest bytes, different digest.
  {
    auto other = fetcher.fetch(path_request("member2", "member2"), stop);
    auto member = fetcher.fetch(path_request("member", "member"), stop);
    assert(other && member);
    assert(other->manifest_digest != member->manifest_digest);
    // Empty manifest is a valid distinct content.
    auto empty = fetcher.fetch(path_request("empty", "empty-member"), stop);
    assert(empty);
    assert(empty->manifest_digest.hex() ==
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  }

  // Dot-dot components are rejected even when they would resolve inside.
  {
    expect_error(fetcher.fetch(path_request("m", "member/src/../.."), stop),
                 ErrorCode::invalid_input, "dot-dot component");
  }

  // Containment and grammar negatives.
  {
    expect_error(fetcher.fetch(path_request("m", "member/../member2"), stop),
                 ErrorCode::invalid_input, "dot-dot component");
    expect_error(fetcher.fetch(path_request("m", "/etc"), stop),
                 ErrorCode::invalid_input, "absolute path");
    expect_error(fetcher.fetch(path_request("m", ""), stop),
                 ErrorCode::invalid_input, "empty path");
    expect_error(fetcher.fetch(path_request("m", "member/"), stop),
                 ErrorCode::invalid_input, "trailing separator");
    expect_error(fetcher.fetch(path_request("m", "./member"), stop),
                 ErrorCode::invalid_input, "dot component");
    // A symlinked member that resolves outside the workspace fails closed.
    expect_error(fetcher.fetch(path_request("m", "escape"), stop),
                 ErrorCode::integrity_failure, "symlink escape");
    // Missing member directory.
    expect_error(fetcher.fetch(path_request("m", "ghost"), stop),
                 ErrorCode::missing_resource, "missing member");
  }

  // Missing member manifest.
  {
    expect_error(fetcher.fetch(path_request("m", "no-manifest"), stop),
                 ErrorCode::missing_resource, "missing manifest");
  }

  // Non-path pins are unsupported in this slice.
  {
    FetchRequest git_request;
    git_request.name = "gitdep";
    git_request.pin.kind = SourcePinKind::Git;
    git_request.pin.git_url = "https://example.invalid/g.git";
    git_request.pin.git_rev = "v1";
    expect_error(fetcher.fetch(git_request, stop),
                 ErrorCode::unsupported_capability, "git pin");
    FetchRequest registry_request;
    registry_request.name = "regdep";
    registry_request.pin.kind = SourcePinKind::Registry;
    registry_request.pin.registry = "example";
    registry_request.pin.version = "1.0.0";
    expect_error(fetcher.fetch(registry_request, stop),
                 ErrorCode::unsupported_capability, "registry pin");
  }

  // Stop cancellation is observed at entry.
  {
    StopToken stopped;
    stopped.request_stop();
    expect_error(fetcher.fetch(path_request("member", "member"), stopped),
                 ErrorCode::cancellation, "stop requested");
  }

  // Missing workspace root.
  {
    const PathSourceFetcher bad_root(filesystem,
                                     (root / "ghost-root").string());
    expect_error(bad_root.fetch(path_request("member", "member"), stop),
                 ErrorCode::missing_resource, "missing root");
  }

  fs::remove_all(root);
  fs::remove_all(outside);
  std::printf("cap-sources path fetcher: all checks passed\n");
  return 0;
}
