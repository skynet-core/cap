// cap-cache local blob store test (ported 2026-12-08 from the M2
// reference local_store_test.cpp; behavior unchanged per CONTRACTS.md
// "Frozen G3 slice — local store port (M2 D04A/D04B)").
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <latch>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

import cap.cache.local_store;
import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;

namespace {

/// Injected filesystem for deterministic misses, aliases, and IO failures.
class FakeFileSystem final : public cap::core::IFileSystem {
public:
  /// std::string — Existing root recognized by canonicalize().
  std::string root = "/cache";
  /// std::string — Path whose resolved form is redirected, if nonempty.
  std::string alias_path;
  /// std::string — Canonical destination returned for alias_path.
  std::string alias_target;
  /// bool — Causes atomic writes to return transient_io.
  bool fail_write = false;
  /// std::string — Path whose canonicalization returns an injected error.
  std::string fail_canonical_path;
  /// cap::core::ErrorCode — Category of injected canonicalization error.
  cap::core::ErrorCode canonical_error = cap::core::ErrorCode::transient_io;
  /// cap::core::ErrorCode — Category returned by an injected read failure.
  cap::core::ErrorCode read_error = cap::core::ErrorCode::internal;
  /// bool — Causes read() to fail even for the stored path.
  bool fail_read = false;
  /// std::string — Path of the stored payload, empty before a successful write.
  mutable std::string stored_path;
  /// std::vector<std::byte> — Owned fake payload.
  mutable std::vector<std::byte> stored;

  /// Constructs an injected filesystem diagnostic.
  /// @param[in] code cap::core::ErrorCode — Error category.
  /// @return cap::core::Diagnostic — Owned diagnostic.
  /// @throws std::bad_alloc if diagnostic storage allocation fails.
  /// @throws std::length_error if diagnostic storage exceeds its limit.
  cap::core::Diagnostic error(cap::core::ErrorCode code) const {
    cap::core::Diagnostic diagnostic;
    diagnostic.code = code;
    diagnostic.message = "injected filesystem result";
    return diagnostic;
  }

  /// Reads fake bytes or returns missing_resource for an unrecorded path.
  /// @param[in] path const std::string& — Requested path, borrowed for the
  /// call.
  /// @return cap::core::Result<std::vector<std::byte>> — Owned bytes or error.
  /// @throws std::bad_alloc if result storage allocation fails.
  /// @throws std::length_error if result storage exceeds its limit.
  cap::core::Result<std::vector<std::byte>>
  read(const std::string &path) const override {
    if (fail_read)
      return std::unexpected(error(read_error));
    if (path != stored_path)
      return std::unexpected(error(cap::core::ErrorCode::missing_resource));
    return stored;
  }

  /// Stores fake bytes unless the test injects an atomic-write failure.
  /// @param[in] path const std::string& — Destination path, borrowed.
  /// @param[in] bytes std::span<const std::byte> — Payload, borrowed.
  /// @return cap::core::Status — Success or injected transient_io.
  /// @throws std::bad_alloc if fake storage allocation fails.
  /// @throws std::length_error if fake storage exceeds its limit.
  cap::core::Status
  write_atomic(const std::string &path,
               std::span<const std::byte> bytes) const override {
    if (fail_write)
      return std::unexpected(error(cap::core::ErrorCode::transient_io));
    stored_path = path;
    stored.assign(bytes.begin(), bytes.end());
    return {};
  }

  /// Implements the unused enumeration interface.
  /// @param[in] path const std::string& — Directory path, unused.
  /// @return cap::core::Result<std::vector<std::string>> — Empty listing.
  /// @note Does not throw.
  cap::core::Result<std::vector<std::string>>
  enumerate(const std::string &path) const override {
    (void)path;
    return std::vector<std::string>{};
  }

  /// Resolves configured fake paths or reports missing_resource.
  /// @param[in] path const std::string& — Path to resolve, borrowed.
  /// @return cap::core::Result<std::string> — Canonical path or diagnostic.
  /// @throws std::bad_alloc if result/diagnostic storage allocation fails.
  /// @throws std::length_error if result/diagnostic storage exceeds its limit.
  cap::core::Result<std::string>
  canonicalize(const std::string &path) const override {
    if (path == fail_canonical_path)
      return std::unexpected(error(canonical_error));
    if (path == alias_path)
      return alias_target;
    if (path == root || path == stored_path)
      return path;
    return std::unexpected(error(cap::core::ErrorCode::missing_resource));
  }
};

/// Owns one exclusively created private temporary directory.
class TemporaryDirectory {
public:
  /// Creates a unique mode-0700 directory below the system temporary root.
  /// @throws std::runtime_error if the directory cannot be exclusively created.
  /// @throws std::filesystem::filesystem_error if the system temp root fails.
  /// @throws std::bad_alloc if path storage allocation fails.
  /// @throws std::length_error if the path exceeds its maximum size.
  TemporaryDirectory() {
    std::string pattern = (std::filesystem::temp_directory_path() /
                           "cap-cache-local-store-XXXXXX")
                              .string();
    if (::mkdtemp(pattern.data()) == nullptr)
      throw std::runtime_error("mkdtemp failed for local-store test");
    path_ = std::move(pattern);
  }

  /// Explicitly forbids copying this unique path owner.
  /// @param[in] other const TemporaryDirectory& — Existing directory owner.
  /// @return No value.
  /// @note Deleted; copying could cause duplicate cleanup ownership.
  TemporaryDirectory(const TemporaryDirectory &other) = delete;

  /// Explicitly forbids moving this local fixture.
  /// @param[in] other TemporaryDirectory&& — Existing directory owner.
  /// @return No value.
  /// @note Deleted; this fixture has no ownership-transfer use.
  TemporaryDirectory(TemporaryDirectory &&other) = delete;

  /// Explicitly forbids copy assignment of this unique path owner.
  /// @param[in] other const TemporaryDirectory& — Existing directory owner.
  /// @return TemporaryDirectory& — Deleted; no assignment result exists.
  /// @note Deleted to prevent duplicate cleanup ownership.
  TemporaryDirectory &operator=(const TemporaryDirectory &other) = delete;

  /// Explicitly forbids move assignment of this local fixture.
  /// @param[in] other TemporaryDirectory&& — Existing directory owner.
  /// @return TemporaryDirectory& — Deleted; no assignment result exists.
  /// @note Deleted; this fixture has no ownership-transfer use.
  TemporaryDirectory &operator=(TemporaryDirectory &&other) = delete;

  /// Removes only the directory created by this fixture.
  /// @return No value.
  /// @note Does not throw; cleanup errors are ignored during stack unwinding.
  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  /// Returns the fixture's owned path spelling.
  /// @return const std::string& — Stable path for this fixture's lifetime.
  /// @note Does not throw.
  const std::string &path() const { return path_; }

private:
  /// std::string — Exact uniquely created directory path.
  std::string path_;
};

static_assert(!std::is_copy_constructible_v<TemporaryDirectory>);
static_assert(!std::is_copy_assignable_v<TemporaryDirectory>);
static_assert(!std::is_move_constructible_v<TemporaryDirectory>);
static_assert(!std::is_move_assignable_v<TemporaryDirectory>);

/// Checks symlink replacement and concurrent atomic readers/writers on disk.
/// @param[in] root const std::string& — Existing private fixture directory.
/// @param[in] disk const cap::core::LocalFileSystem& — Real filesystem adapter.
/// @return No value.
/// @throws std::filesystem::filesystem_error if fixture IO fails.
/// @throws std::system_error if a test reader or writer thread cannot
/// start/join.
/// @throws std::bad_alloc if test storage allocation fails.
/// @throws std::length_error if test storage exceeds its limit.
void real_directory_tests(const std::string &root,
                          const cap::core::LocalFileSystem &disk) {
  namespace fs = std::filesystem;
  const std::string store_root = root + "/store";
  if (!fs::create_directory(store_root))
    throw std::runtime_error("could not create test store root");
  const std::vector<std::byte> payload{std::byte{0}, std::byte{0xff},
                                       std::byte{0x42}};
  const auto key = cap::cache::store_blob(store_root, payload, disk);
  assert(key);
  const auto loaded = cap::cache::load_blob(store_root, *key, disk);
  assert(loaded && *loaded && **loaded == payload);

  const auto empty_key = cap::cache::store_blob(store_root, {}, disk);
  assert(empty_key);
  const auto empty = cap::cache::load_blob(store_root, *empty_key, disk);
  assert(empty && *empty && (*empty)->empty());

  const std::string referent = root + "/referent";
  const std::vector<std::byte> referent_bytes{std::byte{0x51}, std::byte{0x52}};
  auto written = disk.write_atomic(referent, referent_bytes);
  assert(written);
  const std::string link_path = store_root + "/sha256-" + key->hex();
  if (!fs::remove(link_path))
    throw std::runtime_error("could not prepare symlink fixture");
  fs::create_symlink(referent, link_path);
  const auto aliased = cap::cache::load_blob(store_root, *key, disk);
  assert(!aliased &&
         aliased.error().code == cap::core::ErrorCode::integrity_failure);

  const auto replaced = cap::cache::store_blob(store_root, payload, disk);
  assert(replaced && *replaced == *key);
  assert(!fs::is_symlink(link_path));
  const auto referent_after = disk.read(referent);
  assert(referent_after && *referent_after == referent_bytes);
  const auto link_after = disk.read(link_path);
  assert(link_after && *link_after == payload);

  const std::vector<std::byte> shared{std::byte{0x10}, std::byte{0x20},
                                      std::byte{0x30}};
  const auto shared_key = cap::cache::store_blob(store_root, shared, disk);
  assert(shared_key);
  std::atomic<bool> valid_reads{true};
  std::atomic<bool> writers_done{false};
  std::latch first_read{1};
  std::vector<std::thread> workers;
  /// Reader's first verified operation is after initial publication; it then
  /// remains active until all writer threads finish.
  workers.emplace_back([&] {
    const auto first = cap::cache::load_blob(store_root, *shared_key, disk);
    if (!first || !*first || **first != shared)
      valid_reads.store(false);
    first_read.count_down();
    while (!writers_done.load()) {
      const auto read = cap::cache::load_blob(store_root, *shared_key, disk);
      if (!read || !*read || **read != shared)
        valid_reads.store(false);
    }
  });
  first_read.wait();
  for (int i = 0; i < 4; ++i) {
    /// Each writer atomically republishes identical bytes during the reader's
    /// active interval.
    workers.emplace_back([&] {
      for (int j = 0; j < 10; ++j) {
        const auto stored = cap::cache::store_blob(store_root, shared, disk);
        if (!stored || *stored != *shared_key)
          valid_reads.store(false);
      }
    });
  }
  for (std::size_t i = 1; i < workers.size(); ++i)
    workers[i].join();
  writers_done.store(true);
  workers.front().join();
  assert(valid_reads.load());
}

} // namespace

/// Exercises fake filesystem outcomes and real filesystem integration.
/// @return int — Zero if all assertions pass.
/// @throws std::runtime_error if private temporary fixture setup fails.
/// @throws std::filesystem::filesystem_error if fixture IO fails.
/// @throws std::system_error if a test reader or writer thread cannot
/// start/join.
/// @throws std::bad_alloc if test/module storage allocation fails.
/// @throws std::length_error if test/module storage exceeds its limit.
int main() {
  FakeFileSystem files;
  const std::vector<std::byte> payload{std::byte{0x61}, std::byte{0x00}};
  const auto key = cap::cache::store_blob("/cache", payload, files);
  assert(key && files.stored_path == "/cache/sha256-" + key->hex());
  const auto hit = cap::cache::load_blob("/cache", *key, files);
  assert(hit && *hit && **hit == payload);

  const std::array<std::byte, 0> empty_input{};
  const auto absent_key = cap::core::Digest::from_bytes(empty_input);
  const auto miss = cap::cache::load_blob("/cache", absent_key, files);
  assert(miss && !*miss);

  files.stored[0] = std::byte{0x62};
  const auto corrupt = cap::cache::load_blob("/cache", *key, files);
  assert(!corrupt &&
         corrupt.error().code == cap::core::ErrorCode::integrity_failure);
  files.stored = payload;
  files.alias_path = files.stored_path;
  files.alias_target = "/outside/blob";
  const auto alias = cap::cache::load_blob("/cache", *key, files);
  assert(!alias &&
         alias.error().code == cap::core::ErrorCode::integrity_failure);
  files.alias_path.clear();

  files.fail_canonical_path = files.stored_path;
  const auto canonical_failure = cap::cache::load_blob("/cache", *key, files);
  assert(!canonical_failure &&
         canonical_failure.error().code == cap::core::ErrorCode::transient_io);
  files.fail_canonical_path.clear();
  files.fail_read = true;
  const auto read_failure = cap::cache::load_blob("/cache", *key, files);
  assert(!read_failure &&
         read_failure.error().code == cap::core::ErrorCode::internal);
  files.read_error = cap::core::ErrorCode::missing_resource;
  const auto read_miss = cap::cache::load_blob("/cache", *key, files);
  assert(read_miss && !*read_miss);
  files.fail_read = false;

  files.fail_write = true;
  const auto failed_write = cap::cache::store_blob("/cache", payload, files);
  assert(!failed_write &&
         failed_write.error().code == cap::core::ErrorCode::transient_io);
  assert(files.stored == payload &&
         files.stored_path == "/cache/sha256-" + key->hex());
  const auto invalid_root = cap::cache::load_blob("/cache/", *key, files);
  assert(!invalid_root &&
         invalid_root.error().code == cap::core::ErrorCode::invalid_input);
  // store_blob validates the root too (trailing slash is invalid_input).
  const auto invalid_store_root =
      cap::cache::store_blob("/cache/", payload, files);
  assert(!invalid_store_root &&
         invalid_store_root.error().code ==
             cap::core::ErrorCode::invalid_input);
  const auto missing_root = cap::cache::load_blob("/missing", *key, files);
  assert(!missing_root &&
         missing_root.error().code == cap::core::ErrorCode::missing_resource);
  files.alias_path = "/alias";
  files.alias_target = "/cache";
  const auto root_alias = cap::cache::load_blob("/alias", *key, files);
  assert(!root_alias &&
         root_alias.error().code == cap::core::ErrorCode::invalid_input);
  files.alias_path.clear();
  files.fail_canonical_path = "/root-error";
  const auto root_resolution_failure =
      cap::cache::load_blob("/root-error", *key, files);
  assert(!root_resolution_failure && root_resolution_failure.error().code ==
                                         cap::core::ErrorCode::transient_io);
  files.fail_canonical_path.clear();
  const auto nul_root =
      cap::cache::load_blob(std::string("/cache\0x", 8), *key, files);
  assert(!nul_root &&
         nul_root.error().code == cap::core::ErrorCode::invalid_input);

  TemporaryDirectory scratch;
  cap::core::LocalFileSystem disk;
  real_directory_tests(scratch.path(), disk);
}
