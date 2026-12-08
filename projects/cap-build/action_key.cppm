// cap-build: pure v1 action identity (fingerprint).
// Ported 2026-12-08 from the M2 reference (amp.build.action_key on
// work/stage2-sdk-review-candidate) per goal G3 ("port/re-verify/adapt
// M2 reference ... action records ... to ADR-0027"); behavior unchanged
// except the wire domain rename amp.action-key -> cap.action-key (ADR-0023
// product rename; no deployed consumer; the M2 golden was reproduced
// exactly before the rename and the test golden regenerated
// deterministically). Pure synchronous hashing — no IO, no process, no
// synchronization (ADR-0027 trivially satisfied). Contract: cap-build
// CONTRACTS.md "Frozen G3 slice — action identity + cache lookup".
module;

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

export module cap.build.action_key;

import cap.build.actions;
import cap.core.diagnostic;
import cap.core.digest;

export namespace cap::build {

/// Isolation mode included in an action identity.
enum class ActionIsolation {
  /// No isolation mode was requested.
  off,
  /// Isolation is observed but not enforced.
  audit,
  /// Isolation is requested; this value alone does not prove it is supported.
  strict
};

/// Caller-owned, already audited inputs that affect an action key.
struct ActionIdentityContext {
  /// Nonzero action protocol version; defaults to zero and must be set.
  std::uint64_t action_protocol_version = 0;
  /// Audited toolchain identity, stored as raw SHA-256 bytes.
  cap::core::Digest toolchain;
  /// Audited, approved, secret-free effective environment identity.
  cap::core::Digest effective_environment;
  /// Nonempty target identity, encoded exactly as supplied.
  std::string target;
  /// Nonempty build profile, encoded exactly as supplied.
  std::string profile;
  /// Nonempty feature names, lexically sorted and distinct.
  std::vector<std::string> features;
  /// Isolation mode, defaulting to off; encoded using its stable v1 mapping.
  ActionIsolation isolation = ActionIsolation::off;
};

/// Computes the v1 SHA-256 identity of one planned action and its input bytes.
/// @param[in] action const Action& — Planned action; all values are read
///        exactly as supplied and no reference is retained.
/// @param[in] context const ActionIdentityContext& — Owned caller identities;
///        not authenticated or retained by this function.
/// @param[in] input_digests std::span<const cap::core::Digest> — Borrowed raw
///        SHA-256 digests, one for each input occurrence in action order.
/// @return cap::core::Result<cap::core::Digest> — SHA-256 action key, or
///         invalid_input for a malformed action, context, or digest count.
/// @throws std::bad_alloc if encoding or result storage cannot be allocated.
/// @throws std::length_error if encoded storage exceeds its maximum size.
/// @note Pure and deterministic; performs no IO, normalization, authentication,
///       cache lookup, or cache-eligibility decision.
cap::core::Result<cap::core::Digest>
compute_action_key(const Action &action, const ActionIdentityContext &context,
                   std::span<const cap::core::Digest> input_digests);

} // namespace cap::build

namespace cap::build {
namespace {

/// Returns whether a size can be represented by the wire format's u64.
/// @param[in] size std::size_t — Native byte or element count.
/// @return bool — True if size converts exactly to std::uint64_t.
/// @note Does not throw.
bool fits_u64(std::size_t size) {
  if constexpr (sizeof(std::size_t) > sizeof(std::uint64_t))
    return size <= std::numeric_limits<std::uint64_t>::max();
  return true;
}

/// Checks a nonempty string for embedded NUL and wire-length representability.
/// @param[in] value const std::string& — String to validate.
/// @return bool — True when value is nonempty, NUL-free, and u64-sized.
/// @note Does not throw.
bool valid_text(const std::string &value) {
  return !value.empty() && value.find('\0') == std::string::npos &&
         fits_u64(value.size());
}

/// Checks that a string is a valid absolute path without rewriting it.
/// @param[in] path const std::string& — Exact path spelling to validate.
/// @return bool — True for a nonempty NUL-free absolute path with u64 length.
/// @note Does not throw.
bool valid_path(const std::string &path) {
  return valid_text(path) && path.front() == '/';
}

/// Checks one action vector of paths without changing its order or spelling.
/// @param[in] paths const std::vector<std::string>& — Paths to validate.
/// @return bool — True if every path is valid and the count fits u64.
/// @note Does not throw.
bool valid_paths(const std::vector<std::string> &paths) {
  return fits_u64(paths.size()) &&
         std::all_of(paths.begin(), paths.end(), valid_path);
}

/// Checks one vector of nonempty, NUL-free, u64-sized strings.
/// @param[in] values const std::vector<std::string>& — Strings to validate.
/// @return bool — True if all strings and the vector count are valid.
/// @note Does not throw.
bool valid_texts(const std::vector<std::string> &values) {
  return fits_u64(values.size()) &&
         std::all_of(values.begin(), values.end(), valid_text);
}

/// Appends one integer in unsigned big-endian u64 form.
/// @param[in,out] bytes std::vector<std::byte>& — Owned encoding being built.
/// @param[in] value std::uint64_t — Integer value to append.
/// @return void — Appends exactly eight bytes to bytes.
/// @throws std::bad_alloc if vector growth fails.
/// @throws std::length_error if vector capacity is exceeded.
void append_u64(std::vector<std::byte> &bytes, std::uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8)
    bytes.push_back(static_cast<std::byte>(value >> shift));
}

/// Appends one string as a u64 byte length followed by its exact bytes.
/// @param[in,out] bytes std::vector<std::byte>& — Owned encoding being built.
/// @param[in] value const std::string& — String to append without
/// normalization.
/// @return void — Appends the length and byte sequence.
/// @throws std::bad_alloc if vector growth fails.
/// @throws std::length_error if vector capacity is exceeded.
void append_string(std::vector<std::byte> &bytes, const std::string &value) {
  append_u64(bytes, static_cast<std::uint64_t>(value.size()));
  for (const unsigned char byte : value)
    bytes.push_back(static_cast<std::byte>(byte));
}

/// Appends a string vector as a u64 count followed by length-framed entries.
/// @param[in,out] bytes std::vector<std::byte>& — Owned encoding being built.
/// @param[in] values const std::vector<std::string>& — Ordered values to
/// append.
/// @return void — Appends count and entries, retaining repeats and order.
/// @throws std::bad_alloc if vector growth fails.
/// @throws std::length_error if vector capacity is exceeded.
void append_strings(std::vector<std::byte> &bytes,
                    const std::vector<std::string> &values) {
  append_u64(bytes, static_cast<std::uint64_t>(values.size()));
  for (const std::string &value : values)
    append_string(bytes, value);
}

/// Appends the raw 32-byte SHA-256 representation.
/// @param[in,out] bytes std::vector<std::byte>& — Owned encoding being built.
/// @param[in] digest const cap::core::Digest& — Digest to append as raw bytes.
/// @return void — Appends its fixed-width byte representation, not hex text.
/// @throws std::bad_alloc if vector growth fails.
/// @throws std::length_error if vector capacity is exceeded.
void append_digest(std::vector<std::byte> &bytes,
                   const cap::core::Digest &digest) {
  for (const std::uint8_t byte : digest.bytes)
    bytes.push_back(static_cast<std::byte>(byte));
}

/// Returns the stable v1 byte assigned to a known action kind.
/// @param[in] kind cap::build::ActionKind — Kind to encode.
/// @return std::uint8_t — 1 for compile, 2 for archive, 3 for link; zero for
///         an unknown enum value, which validation rejects.
/// @note Does not throw.
std::uint8_t kind_byte(ActionKind kind) {
  switch (kind) {
  case ActionKind::compile:
    return 1;
  case ActionKind::archive:
    return 2;
  case ActionKind::link:
    return 3;
  }
  return 0;
}

/// Returns the stable v1 byte assigned to a known isolation mode.
/// @param[in] isolation cap::build::ActionIsolation — Mode to encode.
/// @return std::uint8_t — 1 for off, 2 for audit, 3 for strict; zero for an
///         unknown enum value, which validation rejects.
/// @note Does not throw.
std::uint8_t isolation_byte(ActionIsolation isolation) {
  switch (isolation) {
  case ActionIsolation::off:
    return 1;
  case ActionIsolation::audit:
    return 2;
  case ActionIsolation::strict:
    return 3;
  }
  return 0;
}

/// Returns an invalid-input result for a malformed action identity.
/// @return cap::core::Result<cap::core::Digest> — invalid_input diagnostic.
/// @throws std::bad_alloc if diagnostic storage cannot be allocated.
cap::core::Result<cap::core::Digest> invalid_identity() {
  cap::core::Diagnostic diagnostic;
  diagnostic.code = cap::core::ErrorCode::invalid_input;
  diagnostic.message = "invalid action identity";
  return std::unexpected(std::move(diagnostic));
}

/// Checks every field required to form a valid action identity.
/// @param[in] action const Action& — Action to validate.
/// @param[in] context const ActionIdentityContext& — Context to validate.
/// @param[in] input_digests std::span<const cap::core::Digest> — Borrowed
///        digests whose count must match action input occurrences.
/// @return bool — True when every required field and count is valid.
/// @note Does not throw.
bool valid_identity(const Action &action, const ActionIdentityContext &context,
                    std::span<const cap::core::Digest> input_digests) {
  const std::uint8_t kind = kind_byte(action.kind);
  const std::uint8_t isolation = isolation_byte(context.isolation);
  if (kind == 0 || isolation == 0 || context.action_protocol_version == 0 ||
      !valid_path(action.directory) || action.arguments.empty() ||
      !valid_path(action.arguments.front()) || !valid_texts(action.arguments) ||
      !valid_paths(action.inputs) || action.inputs.empty() ||
      !valid_paths(action.outputs) || action.outputs.empty() ||
      !valid_text(context.target) || !valid_text(context.profile) ||
      !valid_texts(context.features) ||
      !std::is_sorted(context.features.begin(), context.features.end()) ||
      std::adjacent_find(context.features.begin(), context.features.end()) !=
          context.features.end() ||
      !fits_u64(input_digests.size()) ||
      input_digests.size() != action.inputs.size())
    return false;
  return true;
}

/// Appends the action's ordered input paths paired with their digests.
/// @param[in,out] bytes std::vector<std::byte>& — Encoding being built.
/// @param[in] action const Action& — Source of exact ordered input paths.
/// @param[in] input_digests std::span<const cap::core::Digest> — Matching
///        borrowed digest sequence.
/// @return void — Appends the count and each path/digest pair.
/// @throws std::bad_alloc if vector growth fails.
/// @throws std::length_error if vector capacity is exceeded.
void append_inputs(std::vector<std::byte> &bytes, const Action &action,
                   std::span<const cap::core::Digest> input_digests) {
  append_u64(bytes, static_cast<std::uint64_t>(action.inputs.size()));
  for (std::size_t i = 0; i < action.inputs.size(); ++i) {
    append_string(bytes, action.inputs[i]);
    append_digest(bytes, input_digests[i]);
  }
}

} // namespace

cap::core::Result<cap::core::Digest>
compute_action_key(const Action &action, const ActionIdentityContext &context,
                   std::span<const cap::core::Digest> input_digests) {
  if (!valid_identity(action, context, input_digests))
    return invalid_identity();

  /// std::vector<std::byte> — Owned v1 byte stream, accumulated in wire order.
  std::vector<std::byte> encoded;
  /// char[15] — ASCII domain and terminating NUL in the v1 wire prefix.
  constexpr char domain[] = "cap.action-key";
  for (const char byte : domain)
    encoded.push_back(static_cast<std::byte>(static_cast<unsigned char>(byte)));
  append_u64(encoded, 1);
  append_u64(encoded, context.action_protocol_version);
  encoded.push_back(static_cast<std::byte>(kind_byte(action.kind)));
  encoded.push_back(static_cast<std::byte>(isolation_byte(context.isolation)));
  append_digest(encoded, context.toolchain);
  append_digest(encoded, context.effective_environment);
  append_string(encoded, context.target);
  append_string(encoded, context.profile);
  append_strings(encoded, context.features);
  append_string(encoded, action.directory);
  append_strings(encoded, action.arguments);
  append_inputs(encoded, action, input_digests);
  append_strings(encoded, action.outputs);
  return cap::core::Digest::from_bytes(encoded);
}

} // namespace cap::build
