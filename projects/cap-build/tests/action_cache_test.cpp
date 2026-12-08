// cap-build action cache test (CONTRACTS.md "Frozen G3 slice — action
// identity + cache lookup"): the compile action cache over local fixtures
// — first build misses and records; the second build serves verified
// hits (no compile process at all); a source edit invalidates ONLY the
// affected compile; a corrupted cache blob fails the build with the
// store's integrity_failure before any artifact is reported (Fixture 2
// rule). The terminal (link) always executes (recorded contract).
#include <cassert>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

import cap.build.native_binary;
import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;

namespace fs = std::filesystem;

namespace {

/// Counting runner: records every process request, delegates locally.
class CountingRunner final : public cap::core::IProcessRunner {
public:
  /// mutable std::atomic<int> — Requests observed so far.
  mutable std::atomic<int> calls{0};
  /// cap::core::LocalProcessRunner — Direct local executor.
  cap::core::LocalProcessRunner local;

  /// Counts and executes the request.
  /// @param[in] spec const cap::core::ProcessSpec& — Planned invocation.
  /// @return cap::core::Result<cap::core::ProcessResult> — Child result.
  cap::core::Result<cap::core::ProcessResult>
  run(const cap::core::ProcessSpec &spec) const override {
    ++calls;
    return local.run(spec);
  }
};

/// Verifies a path is a regular non-symlink file without reading it.
/// @param[in] path const std::string& — Artifact path to inspect.
/// @return cap::core::Status — Success or a missing-resource diagnostic.
cap::core::Status check_regular(const std::string &path) {
  std::error_code ec;
  const auto status = fs::symlink_status(path, ec);
  if (ec || !fs::is_regular_file(status) || fs::is_symlink(status)) {
    cap::core::Diagnostic diagnostic;
    diagnostic.code = cap::core::ErrorCode::missing_resource;
    diagnostic.message = path + ": expected regular non-symlink output";
    return std::unexpected(std::move(diagnostic));
  }
  return {};
}

/// Writes one fixture file with exact bytes.
/// @param[in] path Destination path.
/// @param[in] content Exact file content.
void write_file(const fs::path &path, std::string_view content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

/// Counts the cache entries by name prefix.
/// @param[in] root const std::string& — Cache root.
/// @param[in] prefix const std::string& — File-name prefix.
/// @return std::size_t — Matching entries.
std::size_t count_prefix(const std::string &root,
                         const std::string &prefix) {
  std::size_t count = 0;
  for (const auto &entry : fs::directory_iterator(root))
    if (entry.path().filename().string().rfind(prefix, 0) == 0)
      ++count;
  return count;
}

} // namespace

int main(int argc, char **argv) {
  assert(argc == 3);
  const std::string cxx = argv[1], scratch = argv[2];
  cap::core::LocalFileSystem filesystem;

  const fs::path dir = fs::path(scratch) / "cache-app";
  assert(fs::create_directory(dir));
  const fs::path cache_root = fs::path(scratch) / "cache";
  assert(fs::create_directory(cache_root));
  auto canonical_cache = filesystem.canonicalize(cache_root.string());
  assert(canonical_cache);
  if (!canonical_cache)
    return 2;
  const std::string cache = *canonical_cache;

  write_file(dir / "value.c", "int value(void) { return 41; }\n");
  write_file(dir / "main.c",
             "#include <stdio.h>\n"
             "int value(void);\n"
             "int main(void) { printf(\"cache: %d\\n\", value() + 1); "
             "return 0; }\n");

  cap::build::NativeBinaryRequest request;
  request.directory = dir.string();
  request.link_driver = cxx;
  request.executable = dir.string() + "/cache-app";
  request.compiles.push_back({cxx, dir.string(), dir.string() + "/value.c",
                              dir.string() + "/value.o", "c17", {}, false});
  request.compiles.push_back({cxx, dir.string(), dir.string() + "/main.c",
                              dir.string() + "/main.o", "c17", {}, false});

  CountingRunner runner;

  // Build 1: every compile misses; records + blobs are published.
  runner.calls = 0;
  auto first = cap::build::run_native_binary(request, runner, filesystem,
                                             check_regular, nullptr, &cache);
  if (!first) {
    std::fprintf(stderr, "first cached build failed: %s\n",
                 first.error().message.c_str());
    return 3;
  }
  assert(runner.calls == 3); // two compiles + the terminal link
  assert(count_prefix(cache, "sha256-") >= 2);
  assert(count_prefix(cache, "action-v1-") >= 2);
  const auto executable = first->executable;
  auto first_bytes = filesystem.read(executable);
  assert(first_bytes);

  // Build 2: every compile hits — no compile process runs at all; the
  // terminal re-links from the materialized objects.
  runner.calls = 0;
  auto second = cap::build::run_native_binary(request, runner, filesystem,
                                              check_regular, nullptr,
                                              &cache);
  if (!second) {
    std::fprintf(stderr, "second cached build failed: %s\n",
                 second.error().message.c_str());
    return 4;
  }
  assert(runner.calls == 1); // the terminal only
  auto second_bytes = filesystem.read(executable);
  assert(second_bytes && *second_bytes == *first_bytes);

  // The artifact runs and prints the expected output.
  {
    cap::core::LocalProcessRunner direct;
    cap::core::ProcessSpec spec;
    spec.argv = {executable};
    spec.cwd = dir.string();
    spec.env_allowlist = {"PATH"};
    spec.timeout = std::chrono::seconds(30);
    auto ran = direct.run(spec);
    assert(ran && ran->exit_code == 0 &&
           ran->stdout_text == "cache: 42\n");
    if (!ran || ran->exit_code != 0 || ran->stdout_text != "cache: 42\n")
      return 5;
  }

  // Invalidate: the edited source recompiles; the UNTOUCHED source
  // still hits (only the affected node is invalidated).
  write_file(dir / "value.c", "int value(void) { return 42; }\n");
  runner.calls = 0;
  auto third = cap::build::run_native_binary(request, runner, filesystem,
                                             check_regular, nullptr, &cache);
  if (!third) {
    std::fprintf(stderr, "invalidated build failed: %s\n",
                 third.error().message.c_str());
    return 6;
  }
  assert(runner.calls == 2); // value.c recompiles, main.c hits, link runs
  {
    cap::core::LocalProcessRunner direct;
    cap::core::ProcessSpec spec;
    spec.argv = {executable};
    spec.cwd = dir.string();
    spec.env_allowlist = {"PATH"};
    spec.timeout = std::chrono::seconds(30);
    auto ran = direct.run(spec);
    assert(ran && ran->exit_code == 0 &&
           ran->stdout_text == "cache: 43\n");
    if (!ran || ran->exit_code != 0 || ran->stdout_text != "cache: 43\n")
      return 7;
  }

  // Header invalidation: the source includes a header; editing the
  // HEADER (not the source) invalidates the affected compile only.
  {
    const fs::path hdir = fs::path(scratch) / "header-app";
    assert(fs::create_directory(hdir));
    write_file(hdir / "common.h",
               "static inline int common_value(void) { return 7; }\n");
    write_file(hdir / "value.c",
               "#include \"common.h\"\n"
               "int value(void) { return common_value(); }\n");
    write_file(hdir / "main.c",
               "#include <stdio.h>\n"
               "int value(void);\n"
               "int main(void) { printf(\"hdr: %d\\n\", value()); "
               "return 0; }\n");

    cap::build::NativeBinaryRequest header_request;
    header_request.directory = hdir.string();
    header_request.link_driver = cxx;
    header_request.executable = hdir.string() + "/header-app";
    header_request.compiles.push_back({cxx, hdir.string(),
                                       hdir.string() + "/value.c",
                                       hdir.string() + "/value.o", "c17",
                                       {}, false});
    header_request.compiles.push_back({cxx, hdir.string(),
                                       hdir.string() + "/main.c",
                                       hdir.string() + "/main.o", "c17",
                                       {}, false});

    // Build A: miss (compile + link).
    runner.calls = 0;
    auto build_a = cap::build::run_native_binary(header_request, runner,
                                                 filesystem, check_regular,
                                                 nullptr, &cache);
    if (!build_a) {
      std::fprintf(stderr, "header build A failed: %s\n",
                   build_a.error().message.c_str());
      return 10;
    }
    assert(runner.calls == 3); // two compiles + the terminal link

    // Build B: the header edit (source untouched) invalidates value.c.
    write_file(hdir / "common.h",
               "static inline int common_value(void) { return 8; }\n");
    runner.calls = 0;
    auto build_b = cap::build::run_native_binary(header_request, runner,
                                                 filesystem, check_regular,
                                                 nullptr, &cache);
    if (!build_b) {
      std::fprintf(stderr, "header build B failed: %s\n",
                   build_b.error().message.c_str());
      return 11;
    }
    assert(runner.calls == 2); // value.c recompiles; main.c still hits
    {
      cap::core::LocalProcessRunner direct;
      cap::core::ProcessSpec spec;
      spec.argv = {header_request.executable};
      spec.cwd = hdir.string();
      spec.env_allowlist = {"PATH"};
      spec.timeout = std::chrono::seconds(30);
      auto ran = direct.run(spec);
      assert(ran && ran->exit_code == 0 &&
             ran->stdout_text == "hdr: 8\n");
      if (!ran || ran->exit_code != 0 || ran->stdout_text != "hdr: 8\n")
        return 12;
    }

    // Build C: unchanged -> every compile hits.
    runner.calls = 0;
    auto build_c = cap::build::run_native_binary(header_request, runner,
                                                 filesystem, check_regular,
                                                 nullptr, &cache);
    if (!build_c) {
      std::fprintf(stderr, "header build C failed: %s\n",
                   build_c.error().message.c_str());
      return 13;
    }
    assert(runner.calls == 1); // the terminal only
  }

  // Corrupted cache: a corrupted blob fails the build with the store's
  // integrity_failure before any artifact is reported.
  for (const auto &entry : fs::directory_iterator(cache))
    if (entry.path().filename().string().rfind("sha256-", 0) == 0)
      write_file(entry.path(), "corrupted");
  runner.calls = 0;
  auto fourth = cap::build::run_native_binary(request, runner, filesystem,
                                              check_regular, nullptr, &cache);
  if (fourth) {
    std::fprintf(stderr, "corrupted cache entry was accepted\n");
    return 8;
  }
  assert(fourth.error().code == cap::core::ErrorCode::integrity_failure);

  // An invalid cache root (trailing slash) is rejected by the store.
  const std::string invalid_cache = cache + "/";
  auto invalid_root = cap::build::run_native_binary(
      request, runner, filesystem, check_regular, nullptr, &invalid_cache);
  if (invalid_root) {
    std::fprintf(stderr, "invalid cache root was accepted\n");
    return 9;
  }
  assert(invalid_root.error().code == cap::core::ErrorCode::invalid_input);

  std::printf("cap-build action-cache: all checks passed\n");
  return 0;
}
