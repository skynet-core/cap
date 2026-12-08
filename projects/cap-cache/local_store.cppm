// Verified local storage for opaque content-addressed bytes.
// Ported 2026-12-08 from the M2 reference (amp.cache.local_store,
// work/stage2-sdk-review-candidate) per goal G3 ("port/re-verify/adapt
// M2 reference ... to ADR-0027"); behavior re-verified against the M2
// D04A/D04B contract (projects/cap-cache/CONTRACTS.md "Frozen G3
// slice"). The v1 record magic is renamed amp.action-result ->
// cap.action-result per the ADR-0023 product rename (no deployed
// consumer; the record layout, version and checksum rule are
// unchanged; the golden in tests/action_store_test.cpp is regenerated
// for the new magic). Pure synchronous functions over the injected
// filesystem seam: no process, no network, no synchronization
// primitives (ADR-0027 trivially satisfied).
module;

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

export module cap.cache.local_store;

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;

namespace cap::cache {
namespace {

/// Validates the caller-owned root without making another owned path copy.
/// @param[in] root std::string — Existing canonical absolute directory.
/// @param[in] filesystem core::IFileSystem — Borrowed filesystem seam.
/// @return core::Status — Success for the exact canonical spelling;
///         invalid_input for malformed/aliased roots; canonicalization failures
///         propagate.
/// @throws std::bad_alloc from path, result, or filesystem storage.
/// @throws std::length_error if path/result storage exceeds its limit.
core::Status validate_root(const std::string &root,
                           const core::IFileSystem &filesystem) {
  if (root.empty() || root.front() != '/' || root == "/" ||
      root.back() == '/' || root.find('\0') != std::string::npos) {
    core::Diagnostic diagnostic;
    diagnostic.code = core::ErrorCode::invalid_input;
    diagnostic.message = "blob root must be absolute, non-root, NUL-free, "
                         "and have no trailing slash";
    return std::unexpected<core::Diagnostic>(std::move(diagnostic));
  }
  auto canonical = filesystem.canonicalize(root);
  if (!canonical)
    return std::unexpected<core::Diagnostic>(canonical.error());
  if (*canonical != root) {
    core::Diagnostic diagnostic;
    diagnostic.code = core::ErrorCode::invalid_input;
    diagnostic.message = "blob root is not canonical";
    return std::unexpected<core::Diagnostic>(std::move(diagnostic));
  }
  return {};
}

/// Constructs the canonical fixed blob pathname from a SHA-256 digest.
/// @param[in] root std::string — Validated root path.
/// @param[in] key core::Digest — Content digest.
/// @return std::string — `<root>/sha256-<lowercase digest hex>`.
/// @throws std::bad_alloc if pathname storage allocation fails.
/// @throws std::length_error if pathname storage exceeds its limit.
std::string blob_path(const std::string &root, const core::Digest &key) {
  return root + "/sha256-" + key.hex();
}

/// Creates the structured integrity diagnostic for an alias or corrupt blob.
/// @param[in] message std::string — Owned explanation.
/// @return core::Diagnostic — Error with integrity_failure code.
/// @throws std::bad_alloc if diagnostic storage allocation fails.
/// @throws std::length_error if diagnostic storage exceeds its limit.
core::Diagnostic integrity_error(std::string message) {
  core::Diagnostic diagnostic;
  diagnostic.code = core::ErrorCode::integrity_failure;
  diagnostic.message = std::move(message);
  return diagnostic;
}

/// Version-1 record magic, including its required NUL terminator.
inline constexpr char k_action_record_magic[] = "cap.action-result";

/// Version number encoded in the v1 record header.
inline constexpr std::uint64_t k_action_record_version = 1;

/// Maximum number of output entries accepted by the version-1 record.
inline constexpr std::size_t k_max_action_outputs = 4096;

/// Fixed v1 encoded size excluding per-output entries.
inline constexpr std::size_t k_action_record_overhead = 98;

/// V1 encoded size of one executable flag and one content digest.
inline constexpr std::size_t k_action_record_entry_size = 33;

/// Returns the exact v1 encoded size for a validated output count.
/// @param[in] count std::size_t — Previously validated count in 1..4096.
/// @return std::size_t — Header, entries, and checksum byte count.
/// @note The validated maximum makes multiplication and addition representable.
/// @note Does not throw.
std::size_t action_record_size(std::size_t count) {
  return k_action_record_overhead + k_action_record_entry_size * count;
}

/// Rejects output counts outside the supported nonempty range.
/// @param[in] count std::size_t — Number of ordered outputs.
/// @return core::Status — Success for 1..4096; otherwise invalid_input.
/// @throws std::bad_alloc if diagnostic storage allocation fails.
/// @throws std::length_error if diagnostic storage exceeds its limit.
core::Status validate_output_count(std::size_t count) {
  if (count != 0 && count <= k_max_action_outputs)
    return {};
  core::Diagnostic diagnostic;
  diagnostic.code = core::ErrorCode::invalid_input;
  diagnostic.message = "action result output count must be in 1..4096";
  return std::unexpected<core::Diagnostic>(std::move(diagnostic));
}

/// Constructs a versioned action-record path using only the action digest.
/// @param[in] root std::string — Previously validated canonical root.
/// @param[in] key core::Digest — Caller-supplied action identity.
/// @return std::string — `<root>/action-v1-<lowercase key hex>`.
/// @throws std::bad_alloc if pathname storage allocation fails.
/// @throws std::length_error if pathname storage exceeds its limit.
std::string action_record_path(const std::string &root,
                               const core::Digest &key) {
  return root + "/action-v1-" + key.hex();
}

/// Appends a single byte to a serialized action record.
/// @param[in,out] record std::vector<std::byte>& — Record being assembled.
/// @param[in] value std::uint8_t — Byte value to append.
/// @return No value.
/// @throws std::bad_alloc if record storage allocation fails.
/// @throws std::length_error if record storage exceeds its limit.
void append_byte(std::vector<std::byte> &record, std::uint8_t value) {
  record.push_back(static_cast<std::byte>(value));
}

/// Appends an unsigned 64-bit integer using big-endian byte order.
/// @param[in,out] record std::vector<std::byte>& — Record being assembled.
/// @param[in] value std::uint64_t — Integer to encode.
/// @return No value.
/// @throws std::bad_alloc if record storage allocation fails.
/// @throws std::length_error if record storage exceeds its limit.
void append_u64(std::vector<std::byte> &record, std::uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8)
    append_byte(record, static_cast<std::uint8_t>(value >> shift));
}

/// Appends all raw bytes of one SHA-256 digest.
/// @param[in,out] record std::vector<std::byte>& — Record being assembled.
/// @param[in] digest const core::Digest& — Digest to encode.
/// @return No value.
/// @throws std::bad_alloc if record storage allocation fails.
/// @throws std::length_error if record storage exceeds its limit.
void append_digest(std::vector<std::byte> &record, const core::Digest &digest) {
  for (const std::uint8_t byte : digest.bytes)
    append_byte(record, byte);
}

/// Reads an eight-byte big-endian field at an already validated offset.
/// @param[in] record std::span<const std::byte> — Length-checked record.
/// @param[in] offset std::size_t — Start offset of eight available bytes.
/// @return std::uint64_t — Decoded field.
/// @note Caller guarantees that the full field is in range.
/// @note Does not throw.
std::uint64_t read_u64(std::span<const std::byte> record, std::size_t offset) {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < 8; ++i)
    value = (value << 8) | std::to_integer<std::uint8_t>(record[offset + i]);
  return value;
}

/// Validates record structure and returns ordered digest/executable metadata.
/// @param[in] record std::span<const std::byte> — Complete persisted bytes.
/// @param[in] action_key const core::Digest& — Requested action identity.
/// @param[in] expected_count std::size_t — Previously validated output count.
/// @return core::Result<std::vector<std::pair<core::Digest, bool>>> — Metadata
///         in record order, or integrity_failure for any invalid field.
/// @throws std::bad_alloc if parsed metadata allocation fails.
/// @throws std::length_error if parsed metadata exceeds its limit.
core::Result<std::vector<std::pair<core::Digest, bool>>>
parse_action_record(std::span<const std::byte> record,
                    const core::Digest &action_key,
                    std::size_t expected_count) {
  if (record.size() != action_record_size(expected_count))
    return std::unexpected<core::Diagnostic>(
        integrity_error("action record has an invalid size"));
  for (std::size_t i = 0; i < sizeof(k_action_record_magic); ++i) {
    if (record[i] != static_cast<std::byte>(k_action_record_magic[i]))
      return std::unexpected<core::Diagnostic>(
          integrity_error("action record magic or terminator is invalid"));
  }
  constexpr std::size_t version_offset = sizeof(k_action_record_magic);
  if (read_u64(record, version_offset) != k_action_record_version)
    return std::unexpected<core::Diagnostic>(
        integrity_error("action record version is unsupported"));

  constexpr std::size_t key_offset = version_offset + 8;
  for (std::size_t i = 0; i < core::Digest::size; ++i) {
    if (std::to_integer<std::uint8_t>(record[key_offset + i]) !=
        action_key.bytes[i])
      return std::unexpected<core::Diagnostic>(
          integrity_error("action record key does not match"));
  }

  constexpr std::size_t count_offset = key_offset + core::Digest::size;
  if (read_u64(record, count_offset) != expected_count)
    return std::unexpected<core::Diagnostic>(
        integrity_error("action record output count does not match"));

  const std::size_t checksum_offset = record.size() - core::Digest::size;
  core::Digest recorded_checksum;
  for (std::size_t i = 0; i < core::Digest::size; ++i)
    recorded_checksum.bytes[i] =
        std::to_integer<std::uint8_t>(record[checksum_offset + i]);
  if (core::Digest::from_bytes(record.first(checksum_offset)) !=
      recorded_checksum)
    return std::unexpected<core::Diagnostic>(
        integrity_error("action record checksum does not match"));

  std::vector<std::pair<core::Digest, bool>> references;
  references.reserve(expected_count);
  constexpr std::size_t entries_offset = count_offset + 8;
  for (std::size_t i = 0; i < expected_count; ++i) {
    const std::size_t offset = entries_offset + i * k_action_record_entry_size;
    const std::uint8_t executable =
        std::to_integer<std::uint8_t>(record[offset]);
    if (executable > 1)
      return std::unexpected<core::Diagnostic>(
          integrity_error("action record executable flag is invalid"));
    core::Digest digest;
    for (std::size_t j = 0; j < core::Digest::size; ++j)
      digest.bytes[j] = std::to_integer<std::uint8_t>(record[offset + 1 + j]);
    references.emplace_back(digest, executable == 1);
  }
  return references;
}

} // namespace

/// Owns one output's bytes and the corresponding executable metadata.
export struct CachedOutput {
  /// std::vector<std::byte> — Owned payload bytes; empty is valid.
  std::vector<std::byte> bytes;
  /// bool — Serialized metadata only; it never changes file mode or executes.
  bool executable = false;
};

/// Stores exact bytes at their SHA-256-derived path using atomic replacement.
/// @param[in] root const std::string& — Existing dedicated canonical absolute
///            non-root directory; caller-owned and stable for this call.
/// @param[in] data std::span<const std::byte> — Exact payload; borrowed only
///            until this synchronous operation returns.
/// @param[in] filesystem const core::IFileSystem& — Borrowed filesystem seam.
/// @return core::Result<core::Digest> — Payload digest after successful write.
///         Invalid root returns invalid_input; canonicalization and write
///         diagnostics propagate.
/// @throws std::bad_alloc if digest, path, result, or filesystem storage fails.
/// @throws std::length_error if digest/path/result storage exceeds its limit.
export core::Result<core::Digest>
store_blob(const std::string &root, std::span<const std::byte> data,
           const core::IFileSystem &filesystem) {
  auto valid = validate_root(root, filesystem);
  if (!valid)
    return std::unexpected<core::Diagnostic>(valid.error());
  const core::Digest digest = core::Digest::from_bytes(data);
  const std::string path = blob_path(root, digest);
  auto written = filesystem.write_atomic(path, data);
  if (!written)
    return std::unexpected<core::Diagnostic>(written.error());
  return digest;
}

/// Loads a blob only if its resolved path and content match the requested key.
/// @param[in] root const std::string& — Existing dedicated canonical absolute
///            non-root directory; caller-owned and stable for this call.
/// @param[in] key const core::Digest& — Expected SHA-256 key.
/// @param[in] filesystem const core::IFileSystem& — Borrowed filesystem seam.
/// @return core::Result<std::optional<std::vector<std::byte>>> — Owned,
///         verified bytes; empty optional if the blob is missing. Root and
///         other read errors propagate; canonicalize() returns
///         missing_resource for any unresolved blob path (including dangling
///         links/inaccessible paths), which is a non-hit, not proof of absence.
///         A successfully resolved alias or digest mismatch is
///         integrity_failure. Root canonicalization errors always propagate.
/// @throws std::bad_alloc if path, bytes, digest, result, or filesystem storage
///         fails.
/// @throws std::length_error if path/bytes/result storage exceeds its limit.
export core::Result<std::optional<std::vector<std::byte>>>
load_blob(const std::string &root, const core::Digest &key,
          const core::IFileSystem &filesystem) {
  auto valid = validate_root(root, filesystem);
  if (!valid)
    return std::unexpected<core::Diagnostic>(valid.error());
  const std::string path = blob_path(root, key);
  auto canonical = filesystem.canonicalize(path);
  if (!canonical) {
    if (canonical.error().code == core::ErrorCode::missing_resource)
      return std::optional<std::vector<std::byte>>{};
    return std::unexpected<core::Diagnostic>(canonical.error());
  }
  if (*canonical != path)
    return std::unexpected<core::Diagnostic>(
        integrity_error("blob path resolves through an alias"));
  auto bytes = filesystem.read(path);
  if (!bytes) {
    if (bytes.error().code == core::ErrorCode::missing_resource)
      return std::optional<std::vector<std::byte>>{};
    return std::unexpected<core::Diagnostic>(bytes.error());
  }
  if (core::Digest::from_bytes(*bytes) != key)
    return std::unexpected<core::Diagnostic>(
        integrity_error("blob content does not match its digest"));
  return std::optional<std::vector<std::byte>>(std::move(*bytes));
}

/// Stores ordered output blobs before atomically publishing their v1 record.
/// @param[in] root const std::string& — Existing dedicated canonical stable
/// root.
/// @param[in] action_key const core::Digest& — Caller-supplied action identity.
/// @param[in] outputs std::span<const CachedOutput> — Ordered borrowed outputs.
/// @param[in] filesystem const core::IFileSystem& — Borrowed filesystem seam.
/// @return core::Status — Success after publication; invalid_input for counts
///         outside 1..4096; storage diagnostics propagate.
/// @throws std::bad_alloc if digest, record, path, or filesystem storage fails.
/// @throws std::length_error if digest/record/path storage exceeds its limit.
export core::Status store_action_result(const std::string &root,
                                        const core::Digest &action_key,
                                        std::span<const CachedOutput> outputs,
                                        const core::IFileSystem &filesystem) {
  auto count_valid = validate_output_count(outputs.size());
  if (!count_valid)
    return std::unexpected<core::Diagnostic>(count_valid.error());
  auto root_valid = validate_root(root, filesystem);
  if (!root_valid)
    return std::unexpected<core::Diagnostic>(root_valid.error());

  std::vector<std::pair<core::Digest, bool>> references;
  references.reserve(outputs.size());
  for (const CachedOutput &output : outputs) {
    auto digest = store_blob(root, output.bytes, filesystem);
    if (!digest)
      return std::unexpected<core::Diagnostic>(digest.error());
    references.emplace_back(*digest, output.executable);
  }

  std::vector<std::byte> record;
  record.reserve(action_record_size(outputs.size()));
  for (const char byte : k_action_record_magic)
    append_byte(record, static_cast<std::uint8_t>(byte));
  append_u64(record, k_action_record_version);
  append_digest(record, action_key);
  append_u64(record, static_cast<std::uint64_t>(references.size()));
  for (const auto &[digest, executable] : references) {
    append_byte(record, executable ? 1 : 0);
    append_digest(record, digest);
  }
  append_digest(record, core::Digest::from_bytes(record));
  return filesystem.write_atomic(action_record_path(root, action_key), record);
}

/// Loads a record only after validating metadata and every referenced blob.
/// @param[in] root const std::string& — Existing dedicated canonical stable
/// root.
/// @param[in] action_key const core::Digest& — Requested action identity.
/// @param[in] expected_output_count std::size_t — Required count, 1..4096.
/// @param[in] filesystem const core::IFileSystem& — Borrowed filesystem seam.
/// @return core::Result<std::optional<std::vector<CachedOutput>>> — Empty
///         optional on missing record/blob; otherwise all ordered outputs with
///         verified bytes. Invalid count is invalid_input; corrupt metadata,
///         resolved aliases, or digest mismatch is integrity_failure.
/// @throws std::bad_alloc if record, path, output, or filesystem storage fails.
/// @throws std::length_error if record/path/output storage exceeds its limit.
export core::Result<std::optional<std::vector<CachedOutput>>>
load_action_result(const std::string &root, const core::Digest &action_key,
                   std::size_t expected_output_count,
                   const core::IFileSystem &filesystem) {
  auto count_valid = validate_output_count(expected_output_count);
  if (!count_valid)
    return std::unexpected<core::Diagnostic>(count_valid.error());
  auto root_valid = validate_root(root, filesystem);
  if (!root_valid)
    return std::unexpected<core::Diagnostic>(root_valid.error());

  const std::string path = action_record_path(root, action_key);
  auto canonical = filesystem.canonicalize(path);
  if (!canonical) {
    if (canonical.error().code == core::ErrorCode::missing_resource)
      return std::optional<std::vector<CachedOutput>>{};
    return std::unexpected<core::Diagnostic>(canonical.error());
  }
  if (*canonical != path)
    return std::unexpected<core::Diagnostic>(
        integrity_error("action record path resolves through an alias"));
  auto record = filesystem.read(path);
  if (!record) {
    if (record.error().code == core::ErrorCode::missing_resource)
      return std::optional<std::vector<CachedOutput>>{};
    return std::unexpected<core::Diagnostic>(record.error());
  }
  auto references =
      parse_action_record(*record, action_key, expected_output_count);
  if (!references)
    return std::unexpected<core::Diagnostic>(references.error());

  std::vector<CachedOutput> outputs;
  outputs.reserve(expected_output_count);
  for (const auto &[digest, executable] : *references) {
    auto bytes = load_blob(root, digest, filesystem);
    if (!bytes)
      return std::unexpected<core::Diagnostic>(bytes.error());
    if (!*bytes)
      return std::optional<std::vector<CachedOutput>>{};
    outputs.push_back(CachedOutput{std::move(**bytes), executable});
  }
  return std::optional<std::vector<CachedOutput>>(std::move(outputs));
}

} // namespace cap::cache
