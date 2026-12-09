// cap-toolchain archive test: the local-folder archive adapter (M0 source)
// — happy-path fetches, file:// normalization, missing-resource mapping and
// bundle-path safety. Real files in a temp directory; no compiler needed.
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include <unistd.h>

import cap.core.diagnostic;
import cap.core.filesystem;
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

  std::printf("cap-toolchain archive: all checks passed\n");
  return 0;
}
