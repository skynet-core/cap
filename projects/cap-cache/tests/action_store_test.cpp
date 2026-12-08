// cap-cache action-record store test (ported 2026-12-08 from the M2
// reference action_store_test.cpp; the v1 record golden was verified to
// reproduce the M2 bytes exactly before regenerating it for the
// cap.action-result magic rename — see CONTRACTS.md "Frozen G3 slice").
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <future>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <vector>

import cap.cache.local_store;
import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;

namespace {

/// Minimal map-backed filesystem for deterministic action-record failures.
class FakeFileSystem final : public cap::core::IFileSystem {
public:
  /// std::string — Existing canonical test root.
  std::string root = "/cache";
  /// bool — Injects an atomic-write failure for action-record paths.
  bool fail_record_write = false;
  /// bool — Injects an atomic-write failure for content blob paths.
  bool fail_blob_write = false;
  /// std::string — Fake path redirected by canonicalize(), if nonempty.
  std::string alias_path;
  /// std::string — Resolved destination for alias_path.
  std::string alias_target;
  /// std::string — Path whose read returns an injected diagnostic.
  std::string fail_read_path;
  /// std::string — Existing path whose read reports missing_resource even
  /// though canonicalization resolves it (inconsistent-adapter injection
  /// for the record read-miss path).
  std::string read_missing_path;
  /// cap::core::ErrorCode — Category returned by the injected read failure.
  cap::core::ErrorCode read_error = cap::core::ErrorCode::internal;
  /// std::string — Path whose canonicalization returns an injected error.
  std::string fail_canonical_path;
  /// cap::core::ErrorCode — Category returned by canonicalization failure.
  cap::core::ErrorCode canonical_error = cap::core::ErrorCode::transient_io;
  /// int — Number of canonicalization calls made by this fake.
  mutable int canonicalize_calls = 0;
  /// std::vector<std::pair<std::string, std::vector<std::byte>>> — Files.
  mutable std::vector<std::pair<std::string, std::vector<std::byte>>> files;

  /// Finds one exact fake file path.
  /// @param[in] path const std::string& — Path to locate.
  /// @return std::vector<std::byte>* — Mutable file bytes, or null if absent.
  /// @note Does not allocate or throw.
  std::vector<std::byte> *find(const std::string &path) const {
    for (auto &[name, bytes] : files) {
      if (name == path)
        return &bytes;
    }
    return nullptr;
  }

  /// Reads an exact fake file or reports a miss.
  /// @param[in] path const std::string& — Borrowed path.
  /// @return cap::core::Result<std::vector<std::byte>> — Owned bytes or miss.
  /// @throws std::bad_alloc if copied bytes or diagnostic storage cannot
  /// allocate.
  /// @throws std::length_error if copied bytes exceed their maximum size.
  cap::core::Result<std::vector<std::byte>>
  read(const std::string &path) const override {
    if (path == fail_read_path) {
      cap::core::Diagnostic diagnostic;
      diagnostic.code = read_error;
      diagnostic.message = "injected read failure";
      return std::unexpected(std::move(diagnostic));
    }
    if (path == read_missing_path) {
      // Inconsistent-adapter injection: canonicalization resolves the
      // path but the read reports a miss (the record read-miss path).
      cap::core::Diagnostic diagnostic;
      diagnostic.code = cap::core::ErrorCode::missing_resource;
      diagnostic.message = "injected read miss";
      return std::unexpected(std::move(diagnostic));
    }
    const auto *bytes = find(path);
    if (bytes != nullptr)
      return *bytes;
    cap::core::Diagnostic diagnostic;
    diagnostic.code = cap::core::ErrorCode::missing_resource;
    diagnostic.message = "fake path missing";
    return std::unexpected(std::move(diagnostic));
  }

  /// Atomically replaces a fake file unless a record write is injected to fail.
  /// @param[in] path const std::string& — Destination path.
  /// @param[in] bytes std::span<const std::byte> — Borrowed new contents.
  /// @return cap::core::Status — Success or injected transient_io.
  /// @throws std::bad_alloc if fake file storage cannot allocate.
  /// @throws std::length_error if fake file storage exceeds its maximum size.
  cap::core::Status
  write_atomic(const std::string &path,
               std::span<const std::byte> bytes) const override {
    if (fail_blob_write && path.find("/sha256-") != std::string::npos) {
      cap::core::Diagnostic diagnostic;
      diagnostic.code = cap::core::ErrorCode::transient_io;
      diagnostic.message = "injected blob write failure";
      return std::unexpected(std::move(diagnostic));
    }
    if (fail_record_write && path.find("/action-v1-") != std::string::npos) {
      cap::core::Diagnostic diagnostic;
      diagnostic.code = cap::core::ErrorCode::transient_io;
      diagnostic.message = "injected record write failure";
      return std::unexpected(std::move(diagnostic));
    }
    auto *existing = find(path);
    if (existing != nullptr) {
      existing->assign(bytes.begin(), bytes.end());
    } else {
      files.emplace_back(path,
                         std::vector<std::byte>(bytes.begin(), bytes.end()));
    }
    return {};
  }

  /// Returns the fake directory's empty listing.
  /// @param[in] path const std::string& — Unused directory.
  /// @return cap::core::Result<std::vector<std::string>> — Empty listing.
  /// @note Does not allocate or throw.
  cap::core::Result<std::vector<std::string>>
  enumerate(const std::string &path) const override {
    (void)path;
    return std::vector<std::string>{};
  }

  /// Resolves the root and existing fake file paths.
  /// @param[in] path const std::string& — Path to resolve.
  /// @return cap::core::Result<std::string> — Exact path or missing_resource.
  /// @throws std::bad_alloc if diagnostic or returned path storage cannot
  /// allocate.
  /// @throws std::length_error if diagnostic or path exceeds its maximum size.
  cap::core::Result<std::string>
  canonicalize(const std::string &path) const override {
    ++canonicalize_calls;
    if (path == fail_canonical_path) {
      cap::core::Diagnostic diagnostic;
      diagnostic.code = canonical_error;
      diagnostic.message = "injected canonicalization failure";
      return std::unexpected(std::move(diagnostic));
    }
    if (path == alias_path)
      return alias_target;
    if (path == root || find(path) != nullptr)
      return path;
    cap::core::Diagnostic diagnostic;
    diagnostic.code = cap::core::ErrorCode::missing_resource;
    diagnostic.message = "fake path missing";
    return std::unexpected(std::move(diagnostic));
  }
};

/// Owns one exclusively created test directory for its full lifetime.
class TemporaryDirectory {
public:
  /// Creates a unique directory under the configured system temporary root.
  /// @throws std::runtime_error if exclusive directory creation fails.
  /// @throws std::filesystem::filesystem_error if temp-root lookup fails.
  /// @throws std::bad_alloc if path storage cannot allocate.
  /// @throws std::length_error if path storage exceeds its maximum size.
  TemporaryDirectory() {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "cap-action-store-XXXXXX")
            .string();
    if (::mkdtemp(pattern.data()) == nullptr)
      throw std::runtime_error("mkdtemp failed for action-store test");
    path_ = std::move(pattern);
  }

  /// Prevents duplicate cleanup ownership through copying.
  /// @param[in] other const TemporaryDirectory& — Existing path owner.
  /// @note Deleted; copying would duplicate cleanup ownership.
  TemporaryDirectory(const TemporaryDirectory &) = delete;

  /// Prevents transferring this fixture's path ownership.
  /// @param[in] other TemporaryDirectory&& — Existing path owner.
  /// @note Deleted; this fixture has no ownership-transfer use.
  TemporaryDirectory(TemporaryDirectory &&) = delete;

  /// Prevents duplicate cleanup ownership through copy assignment.
  /// @param[in] other const TemporaryDirectory& — Existing path owner.
  /// @return TemporaryDirectory& — Deleted; no assignment result exists.
  TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;

  /// Prevents transferring ownership through move assignment.
  /// @param[in] other TemporaryDirectory&& — Existing path owner.
  /// @return TemporaryDirectory& — Deleted; no assignment result exists.
  TemporaryDirectory &operator=(TemporaryDirectory &&) = delete;

  /// Removes only the directory exclusively created by this fixture.
  /// @note Does not throw; cleanup errors are ignored during unwinding.
  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  /// Returns the exact spelling of the owned unique directory.
  /// @return const std::string& — Stable path until fixture destruction.
  /// @note Does not throw.
  const std::string &path() const { return path_; }

private:
  /// std::string — Exact path exclusively created by mkdtemp.
  std::string path_;
};

static_assert(!std::is_copy_constructible_v<TemporaryDirectory>);
static_assert(!std::is_copy_assignable_v<TemporaryDirectory>);
static_assert(!std::is_move_constructible_v<TemporaryDirectory>);
static_assert(!std::is_move_assignable_v<TemporaryDirectory>);

/// Compares output count, order, bytes, and executable metadata.
/// @param[in] actual const
/// core::Result<std::optional<std::vector<CachedOutput>>>& —
///        Completed action-result load.
/// @param[in] expected std::span<const CachedOutput> — Required ordered
/// outputs.
/// @return bool — True only when every output field matches.
/// @note Does not allocate or throw.
bool matches_outputs(
    const cap::core::Result<
        std::optional<std::vector<cap::cache::CachedOutput>>> &actual,
    std::span<const cap::cache::CachedOutput> expected);

/// Reads the prior record at the exact write entry, then delegates to disk.
class RendezvousFileSystem final : public cap::core::IFileSystem {
public:
  /// Constructs a scoped one-record verification seam over disk.
  /// @param[in] filesystem const cap::core::LocalFileSystem& — Real adapter.
  /// @param[in] record_path std::string — Exact record path to intercept.
  /// @param[in] root std::string — Root for the reader's real disk load.
  /// @param[in] key cap::core::Digest — Requested action identity.
  /// @param[in] expected std::span<const CachedOutput> — Expected ordered data.
  /// @return No value.
  /// @note Retains borrowed references only for this scoped test.
  RendezvousFileSystem(const cap::core::LocalFileSystem &filesystem,
                       std::string record_path, std::string root,
                       cap::core::Digest key,
                       std::span<const cap::cache::CachedOutput> expected)
      : filesystem_(filesystem), record_path_(std::move(record_path)),
        root_(std::move(root)), key_(key), expected_(expected) {}

  /// Reads bytes using the real filesystem adapter.
  /// @param[in] path const std::string& — Borrowed path.
  /// @return cap::core::Result<std::vector<std::byte>> — Real read result.
  /// @throws std::bad_alloc if result or diagnostic storage cannot allocate.
  /// @throws std::length_error if result storage exceeds its maximum size.
  cap::core::Result<std::vector<std::byte>>
  read(const std::string &path) const override {
    return filesystem_.read(path);
  }

  /// Runs one async real-disk read for the matching path before forwarding.
  /// @param[in] path const std::string& — Destination path.
  /// @param[in] bytes std::span<const std::byte> — Borrowed payload.
  /// @return cap::core::Status — Real atomic-write result.
  /// @throws std::system_error if async launch or the real adapter fails.
  /// @throws std::bad_alloc or std::length_error from the reader or adapter.
  /// @throws std::runtime_error if the prior record does not verify.
  cap::core::Status
  write_atomic(const std::string &path,
               std::span<const std::byte> bytes) const override {
    if (path == record_path_) {
      ++interceptions_;
      /// Loads through the original disk adapter to avoid re-entering this
      /// seam.
      /// @return bool — True when every expected output field matches.
      /// @throws std::bad_alloc or std::length_error from the load.
      const bool verified =
          std::async(std::launch::async, [this] {
            const auto actual = cap::cache::load_action_result(
                root_, key_, expected_.size(), filesystem_);
            return matches_outputs(actual, expected_);
          }).get();
      if (!verified)
        throw std::runtime_error(
            "pre-publication action record did not verify");
      reader_verified_ = true;
    }
    return filesystem_.write_atomic(path, bytes);
  }

  /// Enumerates paths using the real filesystem adapter.
  /// @param[in] path const std::string& — Borrowed directory path.
  /// @return cap::core::Result<std::vector<std::string>> — Real listing result.
  /// @throws std::bad_alloc if listing or diagnostic storage cannot allocate.
  /// @throws std::length_error if listing storage exceeds its maximum size.
  cap::core::Result<std::vector<std::string>>
  enumerate(const std::string &path) const override {
    return filesystem_.enumerate(path);
  }

  /// Canonicalizes paths using the real filesystem adapter.
  /// @param[in] path const std::string& — Borrowed path.
  /// @return cap::core::Result<std::string> — Real canonicalization result.
  /// @throws std::bad_alloc if path or diagnostic storage cannot allocate.
  /// @throws std::length_error if path storage exceeds its maximum size.
  cap::core::Result<std::string>
  canonicalize(const std::string &path) const override {
    return filesystem_.canonicalize(path);
  }

  /// Returns the number of exact-path record entries intercepted.
  /// @return std::size_t — Synchronous interception count.
  /// @note Does not throw.
  std::size_t interceptions() const { return interceptions_; }

  /// Reports whether the async reader verified all prior output fields.
  /// @return bool — True only after complete count/order/bytes/flags
  /// validation.
  /// @note Does not throw.
  bool reader_verified() const { return reader_verified_; }

private:
  /// const cap::core::LocalFileSystem& — Borrowed real adapter.
  const cap::core::LocalFileSystem &filesystem_;
  /// std::string — Exact record path intercepted.
  std::string record_path_;
  /// std::string — Root used by the async disk reader.
  std::string root_;
  /// cap::core::Digest — Requested action identity.
  cap::core::Digest key_;
  /// std::span<const CachedOutput> — Borrowed expected outputs.
  std::span<const cap::cache::CachedOutput> expected_;
  /// std::size_t — Number of exact-path interceptions.
  mutable std::size_t interceptions_ = 0;
  /// bool — Whether the separate reader verified the prior record.
  mutable bool reader_verified_ = false;
};

/// Encodes bytes as lowercase hexadecimal for the independent golden check.
/// @param[in] bytes std::span<const std::byte> — Bytes to encode.
/// @return std::string — Two lowercase hexadecimal characters per byte.
/// @throws std::bad_alloc if output storage cannot allocate.
/// @throws std::length_error if encoded output exceeds its maximum size.
std::string hex(std::span<const std::byte> bytes) {
  constexpr char digits[] = "0123456789abcdef";
  std::string result;
  result.reserve(bytes.size() * 2);
  for (const std::byte byte : bytes) {
    const auto value = std::to_integer<unsigned>(byte);
    result.push_back(digits[value >> 4]);
    result.push_back(digits[value & 0x0f]);
  }
  return result;
}

/// Recomputes a v1 record checksum after a deliberate metadata mutation.
/// @param[in,out] record std::vector<std::byte>& — Complete record bytes.
/// @throws std::bad_alloc if digest padding storage cannot allocate.
/// @throws std::length_error if digest padding exceeds its maximum size.
void refresh_checksum(std::vector<std::byte> &record) {
  const auto digest =
      cap::core::Digest::from_bytes(std::span<const std::byte>(record).first(
          record.size() - cap::core::Digest::size));
  std::copy(digest.bytes.begin(), digest.bytes.end(),
            reinterpret_cast<std::uint8_t *>(record.data() + record.size() -
                                             digest.size));
}

/// Runs persistence, golden, corruption, and atomic failure checks.
/// @return int — Zero when all assertions pass.
/// @throws std::bad_alloc if test or fake-filesystem storage cannot allocate.
/// @throws std::length_error if test or fake-filesystem storage exceeds limits.
int fake_tests() {
  FakeFileSystem filesystem;
  cap::core::Digest key;
  key.bytes.fill(0xa5);
  const std::array<std::byte, 3> first{std::byte{0}, std::byte{1},
                                       std::byte{0xff}};
  const std::array<std::byte, 7> second{
      std::byte{'f'}, std::byte{'i'}, std::byte{'x'}, std::byte{'t'},
      std::byte{'u'}, std::byte{'r'}, std::byte{'e'}};
  const std::array<cap::cache::CachedOutput, 2> outputs{{
      {.bytes = {first.begin(), first.end()}, .executable = false},
      {.bytes = {second.begin(), second.end()}, .executable = true},
  }};
  assert(cap::cache::store_action_result("/cache", key, outputs, filesystem));

  constexpr std::string_view golden =
      "6361702e616374696f6e2d726573756c74000000000000000001a5a5a5a5a5a5"
      "a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5000000000000"
      "00020026a66b061e8f48f39927c312f25293959729eee95978e2892d49d3512a"
      "5cc09201f16d05ec6b29248d2c61adb1e9263f78e4f7bace1b955014a2d17872"
      "cfe4064d748909193bc0a306af5077d7fe98b0ad6924c3c241dcbea4b7104f6e"
      "b012488c";
  const std::string record_path = "/cache/action-v1-" + key.hex();
  const auto *record = filesystem.find(record_path);
  assert(record != nullptr && hex(*record) == golden);
  const auto loaded =
      cap::cache::load_action_result("/cache", key, 2, filesystem);
  assert(loaded && *loaded && (*loaded)->size() == outputs.size());
  assert((**loaded)[0].bytes == outputs[0].bytes && !(**loaded)[0].executable);
  assert((**loaded)[1].bytes == outputs[1].bytes && (**loaded)[1].executable);

  cap::core::Digest repeated_key;
  repeated_key.bytes.fill(0x3c);
  const std::array<cap::cache::CachedOutput, 2> repeated{{
      {.bytes = outputs[0].bytes, .executable = false},
      {.bytes = outputs[0].bytes, .executable = true},
  }};
  assert(cap::cache::store_action_result("/cache", repeated_key, repeated,
                                         filesystem));
  const auto repeated_loaded =
      cap::cache::load_action_result("/cache", repeated_key, 2, filesystem);
  assert(repeated_loaded && *repeated_loaded &&
         (**repeated_loaded)[0].bytes == (**repeated_loaded)[1].bytes &&
         !(**repeated_loaded)[0].executable &&
         (**repeated_loaded)[1].executable);

  const auto mismatch =
      cap::cache::load_action_result("/cache", key, 1, filesystem);
  assert(!mismatch &&
         mismatch.error().code == cap::core::ErrorCode::integrity_failure);
  const auto invalid =
      cap::cache::load_action_result("/cache", key, 0, filesystem);
  assert(!invalid &&
         invalid.error().code == cap::core::ErrorCode::invalid_input);
  filesystem.canonicalize_calls = 0;
  const std::array<cap::cache::CachedOutput, 0> no_outputs{};
  const auto empty_store =
      cap::cache::store_action_result("/cache", key, no_outputs, filesystem);
  assert(!empty_store &&
         empty_store.error().code == cap::core::ErrorCode::invalid_input);
  const std::vector<cap::cache::CachedOutput> too_many(4097);
  const auto oversized_store =
      cap::cache::store_action_result("/cache", key, too_many, filesystem);
  const auto oversized_load = cap::cache::load_action_result(
      "/cache", key, too_many.size(), filesystem);
  assert(!oversized_store && !oversized_load &&
         oversized_store.error().code == cap::core::ErrorCode::invalid_input &&
         oversized_load.error().code == cap::core::ErrorCode::invalid_input &&
         filesystem.canonicalize_calls == 0);
  const auto invalid_root =
      cap::cache::load_action_result("/cache/", key, 2, filesystem);
  assert(!invalid_root &&
         invalid_root.error().code == cap::core::ErrorCode::invalid_input);
  filesystem.fail_canonical_path = "/cache-error";
  const auto root_failure =
      cap::cache::load_action_result("/cache-error", key, 2, filesystem);
  assert(!root_failure &&
         root_failure.error().code == cap::core::ErrorCode::transient_io);
  filesystem.fail_canonical_path.clear();
  filesystem.fail_read_path = record_path;
  const auto read_failure =
      cap::cache::load_action_result("/cache", key, 2, filesystem);
  assert(!read_failure &&
         read_failure.error().code == cap::core::ErrorCode::internal);
  filesystem.fail_read_path.clear();

  // The record path's canonicalization failure propagates (non-miss).
  filesystem.fail_canonical_path = record_path;
  const auto record_canonical_failure =
      cap::cache::load_action_result("/cache", key, 2, filesystem);
  assert(!record_canonical_failure &&
         record_canonical_failure.error().code ==
             cap::core::ErrorCode::transient_io);
  filesystem.fail_canonical_path.clear();

  // A resolved-but-missing record read is a miss, not corruption.
  filesystem.read_missing_path = record_path;
  const auto record_read_miss =
      cap::cache::load_action_result("/cache", key, 2, filesystem);
  assert(record_read_miss && !*record_read_miss);
  filesystem.read_missing_path.clear();

  // The store functions validate the root too (invalid_input).
  const std::array<std::byte, 1> one_byte{std::byte{0x7e}};
  const auto bad_blob_root =
      cap::cache::store_blob("/cache/", one_byte, filesystem);
  const auto bad_record_root =
      cap::cache::store_action_result("/cache/", key, outputs, filesystem);
  assert(!bad_blob_root &&
         bad_blob_root.error().code == cap::core::ErrorCode::invalid_input);
  assert(!bad_record_root &&
         bad_record_root.error().code == cap::core::ErrorCode::invalid_input);

  auto *mutable_record = filesystem.find(record_path);
  assert(mutable_record != nullptr);
  const std::vector<std::byte> valid_record = *mutable_record;
  for (const std::size_t offset : {0U, 17U, 18U, 26U, 58U, 66U}) {
    *mutable_record = valid_record;
    (*mutable_record)[offset] ^= std::byte{0x80};
    refresh_checksum(*mutable_record);
    const auto corrupt =
        cap::cache::load_action_result("/cache", key, 2, filesystem);
    assert(!corrupt &&
           corrupt.error().code == cap::core::ErrorCode::integrity_failure);
  }
  *mutable_record = valid_record;
  mutable_record->back() ^= std::byte{1};
  const auto bad_checksum =
      cap::cache::load_action_result("/cache", key, 2, filesystem);
  assert(!bad_checksum &&
         bad_checksum.error().code == cap::core::ErrorCode::integrity_failure);
  *mutable_record = valid_record;
  mutable_record->push_back(std::byte{0});
  const auto trailing =
      cap::cache::load_action_result("/cache", key, 2, filesystem);
  assert(!trailing &&
         trailing.error().code == cap::core::ErrorCode::integrity_failure);
  *mutable_record = valid_record;
  filesystem.alias_path = record_path;
  filesystem.alias_target = "/cache/alias-target";
  const auto alias =
      cap::cache::load_action_result("/cache", key, 2, filesystem);
  assert(!alias &&
         alias.error().code == cap::core::ErrorCode::integrity_failure);
  filesystem.alias_path.clear();

  const auto other_key = cap::core::Digest::from_bytes(second);
  const auto other_key_result =
      cap::cache::load_action_result("/cache", other_key, 2, filesystem);
  assert(other_key_result && !*other_key_result);
  const std::string second_blob =
      "/cache/sha256-" + cap::core::Digest::from_bytes(second).hex();
  auto *second_blob_bytes = filesystem.find(second_blob);
  assert(second_blob_bytes != nullptr);
  (*second_blob_bytes)[0] ^= std::byte{1};
  const auto bad_blob =
      cap::cache::load_action_result("/cache", key, 2, filesystem);
  assert(!bad_blob &&
         bad_blob.error().code == cap::core::ErrorCode::integrity_failure);
  (*second_blob_bytes)[0] ^= std::byte{1};
  filesystem.alias_path = second_blob;
  filesystem.alias_target = "/cache/elsewhere";
  const auto blob_alias =
      cap::cache::load_action_result("/cache", key, 2, filesystem);
  assert(!blob_alias &&
         blob_alias.error().code == cap::core::ErrorCode::integrity_failure);
  filesystem.alias_path.clear();
  const auto second_blob_index = std::find_if(
      filesystem.files.begin(), filesystem.files.end(),
      /// Identifies the referenced second blob for the missing-blob case.
      [&](const auto &entry) { return entry.first == second_blob; });
  assert(second_blob_index != filesystem.files.end());
  filesystem.files.erase(second_blob_index);
  const auto missing_blob =
      cap::cache::load_action_result("/cache", key, 2, filesystem);
  assert(missing_blob && !*missing_blob);
  assert(cap::cache::load_action_result("/cache", key, 2, filesystem));

  const std::vector<std::byte> old_record = *filesystem.find(record_path);
  const std::array<cap::cache::CachedOutput, 2> replacement{{
      {.bytes = {std::byte{0x33}}, .executable = false},
      {.bytes = {std::byte{0x44}}, .executable = true},
  }};
  filesystem.fail_blob_write = true;
  const auto failed_blob =
      cap::cache::store_action_result("/cache", key, replacement, filesystem);
  assert(!failed_blob &&
         failed_blob.error().code == cap::core::ErrorCode::transient_io);
  assert(*filesystem.find(record_path) == old_record);
  filesystem.fail_blob_write = false;
  filesystem.fail_record_write = true;
  const auto failed =
      cap::cache::store_action_result("/cache", key, replacement, filesystem);
  assert(!failed && failed.error().code == cap::core::ErrorCode::transient_io);
  assert(*filesystem.find(record_path) == old_record);
  return 0;
}

/// Compares output count, order, bytes, and executable metadata.
/// @param[in] actual const
/// core::Result<std::optional<std::vector<CachedOutput>>>& —
///        Completed action-result load.
/// @param[in] expected std::span<const CachedOutput> — Required ordered
/// outputs.
/// @return bool — True only when every output field matches.
/// @note Does not allocate or throw.
bool matches_outputs(
    const cap::core::Result<
        std::optional<std::vector<cap::cache::CachedOutput>>> &actual,
    std::span<const cap::cache::CachedOutput> expected) {
  if (!actual || !*actual || (**actual).size() != expected.size())
    return false;
  for (std::size_t i = 0; i < expected.size(); ++i) {
    if ((**actual)[i].bytes != expected[i].bytes ||
        (**actual)[i].executable != expected[i].executable)
      return false;
  }
  return true;
}

/// Runs the pre-write async read and asserts successful real publication.
/// @param[in] store_root const std::string& — Existing canonical disk-store
/// root.
/// @param[in] key const core::Digest& — Stable same-result action identity.
/// @param[in] outputs std::span<const CachedOutput> — Expected ordered result.
/// @param[in] disk const core::LocalFileSystem& — Real filesystem adapter.
/// @return No value.
/// @throws std::system_error if async launch or adapter operations fail.
/// @throws std::bad_alloc if test or filesystem storage cannot allocate.
/// @throws std::length_error if test or filesystem storage exceeds limits.
/// @throws std::runtime_error if the intercepted prior record does not verify.
/// @note The async read completes at write_atomic entry, before delegation;
///       this does not claim overlap with the rename syscall.
void record_write_entry_rendezvous(
    const std::string &store_root, const cap::core::Digest &key,
    std::span<const cap::cache::CachedOutput> outputs,
    const cap::core::LocalFileSystem &disk) {
  const std::string expected_path = store_root + "/action-v1-" + key.hex();
  RendezvousFileSystem rendezvous(disk, expected_path, store_root, key,
                                  outputs);
  const auto published =
      cap::cache::store_action_result(store_root, key, outputs, rendezvous);
  assert(published);
  assert(rendezvous.interceptions() == 1);
  assert(rendezvous.reader_verified());
  const auto after_publish =
      cap::cache::load_action_result(store_root, key, outputs.size(), disk);
  assert(matches_outputs(after_publish, outputs));
}

/// Runs real disk round-trip and concurrent same-result publication checks.
/// @throws std::filesystem::filesystem_error if temporary directory IO fails.
/// @throws std::runtime_error if the unique directory cannot be created.
/// @throws std::system_error if a jthread cannot be created or joined.
/// @throws std::bad_alloc if test/result storage cannot allocate.
/// @throws std::length_error if test/result storage exceeds its maximum size.
void real_tests() {
  namespace fs = std::filesystem;
  TemporaryDirectory scratch;
  const fs::path store_path = fs::path(scratch.path()) / "store";
  if (!fs::create_directory(store_path))
    throw std::runtime_error("could not create action-store root");
  const std::string store_root = fs::canonical(store_path).string();
  cap::core::LocalFileSystem disk;
  const std::array<cap::cache::CachedOutput, 2> outputs{{
      {.bytes = {}, .executable = false},
      {.bytes = {std::byte{0}, std::byte{0xff}}, .executable = true},
  }};
  cap::core::Digest key;
  key.bytes.fill(0x42);
  const auto stored =
      cap::cache::store_action_result(store_root, key, outputs, disk);
  if (!stored)
    throw std::runtime_error(stored.error().message);
  const auto loaded =
      cap::cache::load_action_result(store_root, key, outputs.size(), disk);
  assert(matches_outputs(loaded, outputs));
  record_write_entry_rendezvous(store_root, key, outputs, disk);

  std::atomic<bool> valid{true};
  /// Concurrently reads while same-result stress writers publish.
  /// @param[in] stop std::stop_token — Requests reader-loop interruption.
  /// @return No value.
  /// @note Catches all worker exceptions and reports invalid test state.
  std::jthread reader([&](std::stop_token stop) {
    try {
      while (!stop.stop_requested()) {
        const auto read = cap::cache::load_action_result(store_root, key,
                                                         outputs.size(), disk);
        if (!matches_outputs(read, outputs))
          valid.store(false);
      }
    } catch (...) {
      valid.store(false);
    }
  });
  std::vector<std::jthread> writers;
  for (int i = 0; i < 4; ++i) {
    /// Each writer publishes only the same stable ordered result.
    /// @return No value.
    /// @note Catches all worker exceptions and reports invalid test state.
    writers.emplace_back([&] {
      try {
        for (int j = 0; j < 8; ++j) {
          if (!cap::cache::store_action_result(store_root, key, outputs, disk))
            valid.store(false);
        }
      } catch (...) {
        valid.store(false);
      }
    });
  }
  writers.clear();
  reader.request_stop();
  reader.join();
  assert(valid.load());
}

} // namespace

/// Exercises action-result persistence with injected and real filesystems.
/// @return int — Zero if all assertions pass.
/// @throws std::filesystem::filesystem_error if real test setup fails.
/// @throws std::runtime_error if the unique directory cannot be created.
/// @throws std::system_error if a jthread fails to start or join.
/// @throws std::bad_alloc if test storage cannot allocate.
/// @throws std::length_error if test storage exceeds its maximum size.
int main() {
  assert(fake_tests() == 0);
  real_tests();
}
