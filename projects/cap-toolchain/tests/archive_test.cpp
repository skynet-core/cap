// cap-toolchain archive test: the local-folder archive adapter (M0 source)
// — happy-path fetches, file:// normalization, missing-resource mapping and
// bundle-path safety. Real files in a temp directory; no compiler needed.
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include <unistd.h>

import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;
import cap.toolchain.archive;

namespace {
namespace fs = std::filesystem;

/// Write a file, creating parents.
/// @param[in] path const fs::path& — File.
/// @param[in] text std::string_view — Contents.
/// @throws std::exception If IO fails.
void write_file(const fs::path &path, std::string_view text) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  assert(out);
  out << text;
}

} // namespace

/// @return int — Zero when all checks pass.
/// @throws std::exception If filesystem/IO operations fail.
int main() {
  char tmpl[] = "/tmp/cap-archive-test-XXXXXX";
  char *root = mkdtemp(tmpl);
  assert(root != nullptr);
  const fs::path archive_dir = fs::path(root) / "archive";
  write_file(archive_dir / "catalog.toml", "catalog-version = 1\n");
  write_file(archive_dir / "catalog.toml.minisig",
             "untrusted comment: test\naGk=\n");
  write_file(archive_dir / "bundle.tar.zst", "BUNDLE-BYTES");

  cap::core::LocalFileSystem filesystem;
  cap::toolchain::LocalFolderArchive archive(archive_dir.string(), filesystem);

  // --- happy-path fetches ---
  auto catalog = archive.fetch_catalog();
  assert(catalog.has_value());
  assert(std::string(reinterpret_cast<const char *>(catalog->data()),
                     catalog->size()) ==
         "catalog-version = 1\n");
  auto sig = archive.fetch_signature();
  assert(sig.has_value());
  auto bundle = archive.fetch_bundle("bundle.tar.zst");
  assert(bundle.has_value());
  assert(std::string(reinterpret_cast<const char *>(bundle->data()),
                     bundle->size()) == "BUNDLE-BYTES");

  // --- file:// URL normalization (same content) ---
  cap::toolchain::LocalFolderArchive via_url(
      "file://" + archive_dir.string(), filesystem);
  auto catalog_url = via_url.fetch_catalog();
  assert(catalog_url.has_value());
  assert(catalog_url->size() == catalog->size());

  // --- trailing slashes are trimmed ---
  cap::toolchain::LocalFolderArchive trailing(
      archive_dir.string() + "//", filesystem);
  assert(trailing.fetch_catalog().has_value());

  // --- missing resources map to missing_resource ---
  {
    cap::toolchain::LocalFolderArchive missing(
        (fs::path(root) / "nonexistent").string(), filesystem);
    auto r = missing.fetch_catalog();
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::missing_resource);
  }

  // --- unsafe bundle paths are rejected before any read ---
  for (const char *bad :
       {"../escape", "/absolute", "a/../../b", "back\\slash", ""}) {
    auto r = archive.fetch_bundle(bad);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input);
  }

  // --- non-absolute roots fail validation at fetch time ---
  {
    cap::toolchain::LocalFolderArchive relative("relative/path", filesystem);
    auto r = relative.fetch_catalog();
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input);
  }

  // --- HttpArchive (remote source): scripted curl runner ---
  {
    /// A runner recording curl invocations and returning queued replies.
    struct ScriptedRunner final : cap::core::IProcessRunner {
      mutable std::vector<cap::core::ProcessSpec> calls;
      mutable std::vector<cap::core::Result<cap::core::ProcessResult>> replies;
      mutable std::size_t next = 0;
      cap::core::Result<cap::core::ProcessResult>
      run(const cap::core::ProcessSpec &spec) const override {
        calls.push_back(spec);
        return replies.at(next++);
      }
    };
    ScriptedRunner runner;
    // Trailing slash on the base is trimmed; resources append as base+"/"+path.
    cap::toolchain::HttpArchive http("http://example.com/arch/", runner,
                                     "/usr/bin/curl");

    // fetch_catalog: correct URL + stdout→bytes.
    runner.replies = {cap::core::ProcessResult{0, "CATALOG-BYTES", {}, false}};
    auto cat = http.fetch_catalog();
    assert(cat.has_value());
    assert(std::string(reinterpret_cast<const char *>(cat->data()),
                       cat->size()) == "CATALOG-BYTES");
    assert(runner.calls.size() == 1);
    const auto &argv = runner.calls[0].argv;
    assert(argv[0] == "/usr/bin/curl");
    assert(argv.back() == "http://example.com/arch/catalog.toml");

    // fetch_signature + fetch_bundle URLs.
    runner.calls.clear();
    runner.next = 0;
    runner.replies = {cap::core::ProcessResult{0, "SIG", {}, false}};
    auto sig = http.fetch_signature();
    assert(sig.has_value());
    assert(runner.calls[0].argv.back() ==
           "http://example.com/arch/catalog.toml.minisig");
    runner.calls.clear();
    runner.next = 0;
    runner.replies = {cap::core::ProcessResult{0, "BUNDLE", {}, false}};
    auto b = http.fetch_bundle("sub/b.tar.zst");
    assert(b.has_value());
    assert(runner.calls[0].argv.back() ==
           "http://example.com/arch/sub/b.tar.zst");

    // Nonzero curl exit -> transient_io (HTTP >= 400 via --fail).
    runner.calls.clear();
    runner.next = 0;
    runner.replies = {cap::core::ProcessResult{22, {}, "not found", false}};
    auto err = http.fetch_catalog();
    assert(!err.has_value());
    assert(err.error().code == cap::core::ErrorCode::transient_io);

    // Binary-safe: NUL + high-bit bytes round-trip through stdout capture.
    runner.calls.clear();
    runner.next = 0;
    std::string binary;
    binary.push_back(static_cast<char>(0x00));
    binary.push_back(static_cast<char>(0xFF));
    runner.replies = {cap::core::ProcessResult{0, binary, {}, false}};
    auto bin = http.fetch_bundle("b.tar.zst");
    assert(bin.has_value());
    assert(bin->size() == 2);
    assert(static_cast<unsigned char>((*bin)[0]) == 0x00);
    assert(static_cast<unsigned char>((*bin)[1]) == 0xFF);

    // Unsafe bundle path -> invalid_input, no curl invoked.
    runner.calls.clear();
    runner.next = 0;
    auto unsafe = http.fetch_bundle("../escape");
    assert(!unsafe.has_value());
    assert(unsafe.error().code == cap::core::ErrorCode::invalid_input);
    assert(runner.calls.empty());
  }

  std::printf("cap-toolchain archive: all checks passed\n");
  return 0;
}
