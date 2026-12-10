// cap-toolchain anchor: the embedded ed25519 trust anchor for signed
// toolchain catalogs (ADR-0028 §3; owner decision 2026-12-09: a local dev
// keypair whose public key is embedded in cap — production keys move to
// GitHub CI secrets before the first public release).
//
// The anchor is a BUILD-TIME constant: the build injects the 64-char
// lowercase-hex public key via -DCAP_TOOLCHAIN_ANCHOR_HEX (the Makefile
// reads .bootstrap/toolchain-keys/anchor.pub when present). A build
// without the key compiles an EMPTY anchor; toolchain commands then fail
// with an explicit diagnostic instead of silently trusting anything.
module;

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

export module cap.toolchain.anchor;

export namespace cap::toolchain {

/// The embedded trust anchor, decoded.
/// @return std::span<const std::byte> — 32 bytes when an anchor was
///         embedded at build time; an empty span otherwise. The span
///         outlives the call (process-lifetime storage).
std::span<const std::byte> embedded_anchor();

/// The embedded LIST of trusted anchors, decoded — a flat concatenation of
/// 32-byte ed25519 public keys (N keys = N*32 bytes). This is the trust
/// store cap validates a catalog signature against: verification succeeds
/// when the signature checks out under ANY listed key whose
/// SHA-512(key)[0:8] matches the minisig key id. Sourced from
/// CAP_TOOLCHAIN_ANCHORS_HEX (semicolon-separated 64-char hex keys); when
/// that is absent it falls back to the single legacy CAP_TOOLCHAIN_ANCHOR_HEX
/// (so a one-key build is a one-element list).
/// @return std::span<const std::byte> — N*32 bytes (N >= 1), or empty when
///         no anchor was embedded. Process-lifetime storage.
std::span<const std::byte> embedded_anchors();

/// True when at least one trusted anchor was embedded at build time.
/// @return bool — Presence of the trust anchor list.
bool has_embedded_anchor();

} // namespace cap::toolchain

namespace cap::toolchain {
namespace {

/// The build-injected single hex anchor (legacy; empty when the build had
/// no key file).
#ifndef CAP_TOOLCHAIN_ANCHOR_HEX
#define CAP_TOOLCHAIN_ANCHOR_HEX ""
#endif

/// The build-injected LIST of hex anchors (semicolon-separated 64-char
/// lowercase-hex ed25519 public keys; empty when not injected, in which
/// case the single legacy anchor is the one-element list).
#ifndef CAP_TOOLCHAIN_ANCHORS_HEX
#define CAP_TOOLCHAIN_ANCHORS_HEX ""
#endif

/// Decode one hex character.
/// @param[in] c char — Hex digit.
/// @return int — 0..15, or -1 when not a hex digit.
int anchor_hex_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/// Decode a 64-char lowercase-hex ed25519 public key into 32 bytes.
/// @param[in] hex std::string_view — Candidate key.
/// @return std::vector<std::byte> — 32 bytes, or empty when malformed
///         (fail closed).
std::vector<std::byte> parse_anchor_hex(std::string_view hex) {
  std::vector<std::byte> out;
  if (hex.size() != 64)
    return out;
  out.reserve(32);
  for (std::size_t i = 0; i < 64; i += 2) {
    const int hi = anchor_hex_value(hex[i]);
    const int lo = anchor_hex_value(hex[i + 1]);
    if (hi < 0 || lo < 0)
      return {};
    out.push_back(static_cast<std::byte>(static_cast<unsigned>((hi << 4) | lo)));
  }
  return out;
}

/// Process-lifetime decoded single (legacy) anchor.
const std::vector<std::byte> &anchor_storage() {
  static const std::vector<std::byte> storage =
      parse_anchor_hex(CAP_TOOLCHAIN_ANCHOR_HEX);
  return storage;
}

/// Process-lifetime decoded trusted-anchor LIST: a flat concatenation of the
/// semicolon-separated CAP_TOOLCHAIN_ANCHORS_HEX keys (each 64-char hex ->
/// 32 bytes). Falls back to the single legacy anchor when the list is absent
/// or every token is malformed, so a one-key build is a one-element list.
const std::vector<std::byte> &anchors_storage() {
  static const std::vector<std::byte> storage = [] {
    std::vector<std::byte> out;
    constexpr std::string_view list{CAP_TOOLCHAIN_ANCHORS_HEX};
    std::string_view rest = list;
    while (!rest.empty()) {
      const auto sep = rest.find(';');
      std::string_view token =
          sep == std::string_view::npos ? rest : rest.substr(0, sep);
      rest = sep == std::string_view::npos ? std::string_view{}
                                           : rest.substr(sep + 1);
      while (!token.empty() && (token.front() == ' ' || token.front() == '\t'))
        token.remove_prefix(1);
      while (!token.empty() && (token.back() == ' ' || token.back() == '\t'))
        token.remove_suffix(1);
      std::vector<std::byte> key = parse_anchor_hex(token);
      out.insert(out.end(), key.begin(), key.end());
    }
    if (out.empty())
      return anchor_storage();
    return out;
  }();
  return storage;
}

} // namespace

std::span<const std::byte> embedded_anchor() {
  return std::span<const std::byte>(anchor_storage());
}

std::span<const std::byte> embedded_anchors() {
  return std::span<const std::byte>(anchors_storage());
}

bool has_embedded_anchor() { return !anchors_storage().empty(); }

} // namespace cap::toolchain
