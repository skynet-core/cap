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
#include <vector>

export module cap.toolchain.anchor;

export namespace cap::toolchain {

/// The embedded trust anchor, decoded.
/// @return std::span<const std::byte> — 32 bytes when an anchor was
///         embedded at build time; an empty span otherwise. The span
///         outlives the call (process-lifetime storage).
std::span<const std::byte> embedded_anchor();

/// True when a 32-byte anchor was embedded at build time.
/// @return bool — Presence of the trust anchor.
bool has_embedded_anchor();

} // namespace cap::toolchain

namespace cap::toolchain {
namespace {

/// The build-injected hex anchor (empty when the build had no key file).
#ifndef CAP_TOOLCHAIN_ANCHOR_HEX
#define CAP_TOOLCHAIN_ANCHOR_HEX ""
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

/// Process-lifetime decoded anchor.
const std::vector<std::byte> &anchor_storage() {
  static const std::vector<std::byte> storage = [] {
    std::vector<std::byte> out;
    constexpr std::string_view hex{CAP_TOOLCHAIN_ANCHOR_HEX};
    if (hex.empty())
      return out;
    if (hex.size() != 64)
      return out; // malformed injection: treat as absent (fail closed)
    out.reserve(32);
    for (std::size_t i = 0; i < 64; i += 2) {
      const int hi = anchor_hex_value(hex[i]);
      const int lo = anchor_hex_value(hex[i + 1]);
      if (hi < 0 || lo < 0)
        return std::vector<std::byte>{}; // malformed: fail closed
      out.push_back(static_cast<std::byte>(static_cast<unsigned>((hi << 4) | lo)));
    }
    return out;
  }();
  return storage;
}

} // namespace

std::span<const std::byte> embedded_anchor() {
  return std::span<const std::byte>(anchor_storage());
}

bool has_embedded_anchor() { return anchor_storage().size() == 32; }

} // namespace cap::toolchain
