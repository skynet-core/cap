// cap-toolchain catalog: parse and validate `catalog.toml` and verify its
// minisign-format ed25519 signature (T01 frozen schema, ADR-0028 §3):
//
//   catalog-version = 1
//   [[toolchain]]
//   id = "gcc-16.2.1-x86_64-linux-gnu"   (must equal family-version-target)
//   family/version/target, sha256 (64-hex bundle digest), size (bytes),
//   path (relative bundle filename inside the archive root)
//
// The companion signature file (`<catalog>.minisig`) is the minisign text
// format: an "untrusted comment:" line and one base64 line decoding to 72
// bytes (64-byte ed25519 signature + 8-byte key id). Verification is over
// the EXACT catalog bytes against an injected anchor public key — M0's
// anchor is the dev keypair's public key (owner decision 2026-12-09); the
// key id is SHA-512(anchor)[0:8] by M0 convention.
//
// shortcut: the key-id derivation is an M0-local convention (cap signs with
// its own dev tooling); upgrade to the exact minisign key-id derivation
// before interop with external minisign signers.
module;

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.toolchain.catalog;

import cap.core.diagnostic;
import cap.toolchain.ed25519;

export namespace cap::toolchain {

/// One validated catalog entry.
struct CatalogEntry {
  /// Canonical id: family-version-target.
  std::string id;
  std::string family, version, target;
  /// 64-char lowercase hex bundle archive digest.
  std::string sha256;
  /// Exact bundle archive size in bytes.
  std::uint64_t size = 0;
  /// Relative bundle filename inside the archive root.
  std::string path;
};

/// Owned, validated catalog.
struct Catalog {
  /// Entries in catalog declaration order.
  std::vector<CatalogEntry> entries;
};

/// Parse and validate a catalog.
/// @param[in] bytes std::string_view — Catalog text (borrowed until return).
/// @param[in] source std::string_view — Path/label for diagnostics.
/// @return core::Result<Catalog> — The owned catalog (possibly empty), or a
///         diagnostic: invalid_input for grammar/layout violations,
///         unsupported_capability for a foreign catalog-version.
/// @throws std::bad_alloc If parsing or result storage cannot allocate.
core::Result<Catalog> parse_catalog(std::string_view bytes,
                                    std::string_view source);

/// Verify a minisign-format signature file over exact catalog bytes.
/// @param[in] catalog_bytes std::span<const std::byte> — The exact signed
///        catalog bytes.
/// @param[in] signature_file std::string_view — The `.minisig` text: an
///        "untrusted comment:" line + one base64 line (72 decoded bytes).
/// @param[in] anchor_public_key std::span<const std::byte> — Exactly 32
///        bytes: the trusted ed25519 public key.
/// @return core::Status — Success, or a diagnostic: invalid_input for
///         malformed files, integrity_failure for a signature/key-id
///         mismatch.
/// @throws std::bad_alloc If verification storage cannot allocate.
core::Status verify_catalog_signature(
    std::span<const std::byte> catalog_bytes,
    std::string_view signature_file,
    std::span<const std::byte> anchor_public_key);

/// Compare two dotted-numeric toolchain versions ("16.2.0" vs "16.2.1").
/// Segments compare numerically; a missing trailing segment counts as zero
/// ("16.2" == "16.2.0", "16.2" < "16.2.1"). Catalog versions are
/// digits-and-dots (catalog_is_version), so segments are numeric.
/// @param[in] a, b std::string_view — Dotted-numeric versions.
/// @return int — Negative when a < b, zero when equal, positive when a > b.
int compare_toolchain_versions(std::string_view a, std::string_view b);

/// Select the latest-stable catalog entry for a family + target: the entry
/// with the highest version (compare_toolchain_versions). Used to resolve
/// "the latest stable <family> for <target>" without a pinned version.
/// @param[in] catalog const Catalog& — The parsed catalog.
/// @param[in] family, target std::string_view — The identity to match.
/// @return const CatalogEntry* — The highest-version entry for
///         (family, target), or nullptr when none matches. The pointer is
///         valid while `catalog` outlives it.
const CatalogEntry *select_latest_stable(const Catalog &catalog,
                                         std::string_view family,
                                         std::string_view target);

} // namespace cap::toolchain

namespace cap::toolchain {
namespace {

/// Builds an invalid-input diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity invalid_input diagnostic.
core::Diagnostic catalog_invalid(std::string message) {
  return {core::ErrorCode::invalid_input, core::Severity::error,
          std::move(message), {}, {}, {}};
}

/// Builds an integrity-failure diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity integrity_failure diagnostic.
core::Diagnostic catalog_integrity(std::string message) {
  return {core::ErrorCode::integrity_failure, core::Severity::error,
          std::move(message), {}, {}, {}};
}

/// Trim ASCII whitespace from both ends.
/// @param[in] s std::string_view — Raw slice.
/// @return std::string_view — Trimmed slice.
std::string_view catalog_trim(std::string_view s) {
  const auto is_ws = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  };
  while (!s.empty() && is_ws(s.front()))
    s.remove_prefix(1);
  while (!s.empty() && is_ws(s.back()))
    s.remove_suffix(1);
  return s;
}

/// Parse the catalog TOML subset: `[section]` / `[[array-table]]` headers,
/// `key = "value"` and `key = <digits>` assignments, `#` comments. Array
/// entries are index-qualified ("toolchain[0].id").
/// @param[in] text std::string_view — File bytes.
/// @param[in] source const std::string& — Label for diagnostics.
/// @return core::Result<std::map<std::string, std::string>> — Parsed keys.
core::Result<std::map<std::string, std::string>>
catalog_parse_toml(std::string_view text, const std::string &source) {
  std::map<std::string, std::string> out;
  std::string array_section;
  std::size_t array_index = 0;
  std::size_t array_count = 0;
  std::size_t i = 0;
  std::size_t line_no = 0;
  while (i < text.size()) {
    const std::size_t eol = text.find('\n', i);
    std::string_view line =
        text.substr(i, (eol == std::string_view::npos ? text.size() : eol) - i);
    i = (eol == std::string_view::npos) ? text.size() : eol + 1;
    ++line_no;
    const std::string err = source + ":" + std::to_string(line_no) + ": ";
    if (const std::size_t hash = line.find('#'); hash != std::string_view::npos)
      line = line.substr(0, hash);
    line = catalog_trim(line);
    if (line.empty())
      continue;
    if (line.starts_with("[[")) {
      if (line.size() < 4 || !line.ends_with("]]"))
        return std::unexpected(
            catalog_invalid(err + "malformed array-table header"));
      array_section =
          std::string(catalog_trim(line.substr(2, line.size() - 4)));
      if (array_section.empty() || array_section.find('.') != std::string::npos)
        return std::unexpected(
            catalog_invalid(err + "malformed array-table name"));
      array_index = array_count++; // each header opens the next entry
      continue;
    }
    if (line.front() == '[') {
      if (line.size() < 2 || line.back() != ']')
        return std::unexpected(
            catalog_invalid(err + "malformed section header"));
      array_section.clear();
      continue; // plain sections are not used by the catalog schema
    }
    const std::size_t eq = line.find('=');
    if (eq == std::string_view::npos)
      return std::unexpected(
          catalog_invalid(err + "expected key = \"value\""));
    std::string key = std::string(catalog_trim(line.substr(0, eq)));
    std::string_view val = catalog_trim(line.substr(eq + 1));
    if (key.empty())
      return std::unexpected(
          catalog_invalid(err + "expected a non-empty key"));
    std::string value;
    if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
      value = std::string(val.substr(1, val.size() - 2));
    } else {
      // Unquoted decimal integer (catalog `size`).
      bool digits = !val.empty();
      for (const char c : val)
        if (c < '0' || c > '9')
          digits = false;
      if (!digits)
        return std::unexpected(catalog_invalid(
            err + "expected a double-quoted value or a decimal integer"));
      value = std::string(val);
    }
    std::string qualified = key;
    if (!array_section.empty())
      qualified = array_section + "[" + std::to_string(array_index) + "]." + key;
    out[qualified] = std::move(value);
  }
  return out;
}

/// Lowercase-hex string of an exact length.
/// @param[in] s std::string_view — Candidate.
/// @param[in] n std::size_t — Required length.
/// @return bool — True when s is exactly n lowercase hex characters.
bool catalog_is_hex_n(std::string_view s, std::size_t n) {
  if (s.size() != n)
    return false;
  for (const char c : s)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
  return true;
}

/// Version grammar: dot-separated decimal components.
/// @param[in] s std::string_view — Candidate.
/// @return bool — True when well-formed.
bool catalog_is_version(std::string_view s) {
  if (s.empty())
    return false;
  std::size_t digits = 0;
  for (const char c : s) {
    if (c >= '0' && c <= '9') {
      ++digits;
    } else if (c == '.') {
      if (digits == 0)
        return false;
      digits = 0;
    } else {
      return false;
    }
  }
  return digits > 0;
}

/// Family grammar: [a-z][a-z0-9_-.]*.
/// @param[in] s std::string_view — Candidate.
/// @return bool — True when well-formed.
bool catalog_is_family(std::string_view s) {
  if (s.empty() || !(s[0] >= 'a' && s[0] <= 'z'))
    return false;
  for (std::size_t i = 1; i < s.size(); ++i) {
    const char c = s[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
          c == '-' || c == '.'))
      return false;
  }
  return true;
}

/// Supported target whitelist (M0 amendment 2026-12-10 for the
/// platform-default toolchain goal). Covers the targets
/// cap.toolchain.host's default_toolchain_preference produces for the
/// goal's platforms — linux→gcc, freebsd/macos→clang, windows→msvc — on
/// x86_64 and aarch64, plus the original M0 x86_64-linux-gnu /
/// x86_64-pc-linux-gnu. An explicit whitelist (not a general triple
/// grammar) keeps the frozen catalog contract tight; the catalog is
/// signature-verified, so the whitelist is a defense-in-depth bound on
/// what a remote may offer.
/// @param[in] s std::string_view — Candidate target triple.
/// @return bool — True when the target is supported.
bool catalog_is_supported_target(std::string_view s) {
  static const std::string_view k_supported[] = {
      // Linux (gcc default).
      "x86_64-linux-gnu",
      "x86_64-pc-linux-gnu",
      "aarch64-linux-gnu",
      // FreeBSD (clang default).
      "x86_64-unknown-freebsd",
      "aarch64-unknown-freebsd",
      // macOS (clang default).
      "x86_64-apple-darwin",
      "aarch64-apple-darwin",
      // Windows (msvc default).
      "x86_64-pc-windows-msvc",
      "aarch64-pc-windows-msvc",
  };
  for (const std::string_view supported : k_supported)
    if (s == supported)
      return true;
  return false;
}

/// Relative bundle path safety: non-empty, no leading '/', no '..', no
/// backslash, no NUL.
/// @param[in] s std::string_view — Candidate.
/// @return bool — True when the path is archive-root-relative and safe.
bool catalog_is_safe_path(std::string_view s) {
  if (s.empty() || s.front() == '/' || s.find('\\') != std::string_view::npos ||
      s.find('\0') != std::string_view::npos)
    return false;
  // Reject any '..' path component.
  std::size_t pos = 0;
  while (pos <= s.size()) {
    const std::size_t slash = s.find('/', pos);
    const std::string_view part =
        s.substr(pos, slash == std::string_view::npos ? std::string_view::npos
                                                      : slash - pos);
    if (part == "..")
      return false;
    if (slash == std::string_view::npos)
      break;
    pos = slash + 1;
  }
  return true;
}

/// Decode standard-alphabet base64 (no padding accepted; exact length).
/// @param[in] text std::string_view — Base64 text.
/// @param[out] out std::vector<std::byte>& — Decoded bytes (cleared first).
/// @return bool — True when text decodes cleanly.
bool base64_decode(std::string_view text, std::vector<std::byte> &out) {
  out.clear();
  auto value = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  if (text.size() % 4 != 0)
    return false;
  std::uint32_t buffer = 0;
  int bits = 0;
  for (const char c : text) {
    const int v = value(c);
    if (v < 0)
      return false;
    buffer = (buffer << 6) | static_cast<std::uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<std::byte>((buffer >> bits) & 0xFF));
    }
  }
  // A multiple-of-4 base64 length always leaves bits < 8; the fixed 72-byte
  // (96-char) payload leaves exactly zero.
  return true;
}

} // namespace

core::Result<Catalog> parse_catalog(std::string_view bytes,
                                    std::string_view source) {
  auto parsed = catalog_parse_toml(bytes, std::string(source));
  if (!parsed)
    return std::unexpected(parsed.error());
  const auto &k = *parsed;
  const std::string label(source);

  const auto version_it = k.find("catalog-version");
  if (version_it == k.end())
    return std::unexpected(
        catalog_invalid(label + ": catalog-version is required"));
  if (version_it->second != "1")
    return std::unexpected(core::Diagnostic{
        core::ErrorCode::unsupported_capability, core::Severity::error,
        label + ": unsupported catalog-version \"" + version_it->second +
            "\" (this build requires 1)",
        {}, {}, {}});

  // Collect [[toolchain]] entry indices in declaration order; reject any
  // other unqualified key (strict schema).
  std::vector<std::size_t> indices;
  for (const auto &[key, value] : k) {
    (void)value;
    if (key == "catalog-version")
      continue;
    if (key.starts_with("toolchain[")) {
      const auto close = key.find(']');
      if (close == std::string::npos)
        continue;
      indices.push_back(std::stoull(key.substr(10, close - 10)));
      continue;
    }
    return std::unexpected(catalog_invalid(
        label + ": unknown catalog key \"" + key + "\""));
  }
  std::sort(indices.begin(), indices.end());
  indices.erase(std::unique(indices.begin(), indices.end()), indices.end());

  Catalog out;
  for (const std::size_t idx : indices) {
    const std::string prefix = "toolchain[" + std::to_string(idx) + "].";
    const auto need = [&](const char *field)
        -> core::Result<std::string> {
      const auto it = k.find(prefix + field);
      if (it == k.end() || it->second.empty())
        return std::unexpected(catalog_invalid(
            label + ": catalog entry " + std::to_string(idx) + " is missing " +
            prefix + field));
      return it->second;
    };
    CatalogEntry entry;
    auto id = need("id");
    if (!id) return std::unexpected(id.error());
    auto family = need("family");
    if (!family) return std::unexpected(family.error());
    auto version = need("version");
    if (!version) return std::unexpected(version.error());
    auto target = need("target");
    if (!target) return std::unexpected(target.error());
    auto sha = need("sha256");
    if (!sha) return std::unexpected(sha.error());
    auto size_text = need("size");
    if (!size_text) return std::unexpected(size_text.error());
    auto path = need("path");
    if (!path) return std::unexpected(path.error());

    entry.id = *id;
    entry.family = *family;
    entry.version = *version;
    entry.target = *target;
    entry.sha256 = *sha;
    entry.path = *path;
    try {
      entry.size = std::stoull(*size_text);
    } catch (const std::exception &) {
      return std::unexpected(catalog_invalid(
          label + ": catalog entry " + std::to_string(idx) +
          " has a non-numeric size"));
    }
    if (entry.size == 0)
      return std::unexpected(catalog_invalid(
          label + ": catalog entry " + std::to_string(idx) +
          " must have a positive size"));

    // Strict per-entry schema: only the seven known keys.
    for (const auto &[key, value] : k) {
      (void)value;
      if (!key.starts_with(prefix))
        continue;
      const std::string field = key.substr(prefix.size());
      if (field != "id" && field != "family" && field != "version" &&
          field != "target" && field != "sha256" && field != "size" &&
          field != "path")
        return std::unexpected(catalog_invalid(
            label + ": unknown catalog key \"" + key + "\""));
    }

    if (!catalog_is_family(entry.family))
      return std::unexpected(catalog_invalid(
          label + ": invalid family \"" + entry.family + "\""));
    if (!catalog_is_version(entry.version))
      return std::unexpected(catalog_invalid(
          label + ": invalid version \"" + entry.version + "\""));
    if (!catalog_is_supported_target(entry.target))
      return std::unexpected(catalog_invalid(
          label + ": unsupported target \"" + entry.target + "\""));
    if (!catalog_is_hex_n(entry.sha256, 64))
      return std::unexpected(catalog_invalid(
          label + ": sha256 must be 64-char lowercase hex"));
    if (!catalog_is_safe_path(entry.path))
      return std::unexpected(catalog_invalid(
          label + ": unsafe bundle path \"" + entry.path + "\""));
    // Canonical id: family-version-target.
    if (entry.id != entry.family + "-" + entry.version + "-" + entry.target)
      return std::unexpected(catalog_invalid(
          label + ": id \"" + entry.id +
          "\" does not equal family-version-target"));
    // Unique ids.
    for (const auto &existing : out.entries)
      if (existing.id == entry.id)
        return std::unexpected(catalog_invalid(
            label + ": duplicate catalog id \"" + entry.id + "\""));
    out.entries.push_back(std::move(entry));
  }
  return out;
}

core::Status verify_catalog_signature(
    std::span<const std::byte> catalog_bytes,
    std::string_view signature_file,
    std::span<const std::byte> anchor_public_key) {
  if (anchor_public_key.empty() || anchor_public_key.size() % 32 != 0)
    return std::unexpected(catalog_invalid(
        "trusted anchors must be a non-empty multiple of 32 bytes"));

  // Minisign text format: comment line + one base64 line (72 bytes).
  std::string_view text{signature_file};
  const auto eol = text.find('\n');
  if (eol == std::string_view::npos)
    return std::unexpected(catalog_invalid(
        "signature file must have a comment line and a base64 line"));
  const std::string_view comment = text.substr(0, eol);
  text = text.substr(eol + 1);
  // Tolerate a trailing newline / CR on the base64 line.
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.remove_suffix(1);
  if (comment.empty() || !comment.starts_with("untrusted comment:"))
    return std::unexpected(catalog_invalid(
        "signature file: expected an \"untrusted comment:\" line"));

  std::vector<std::byte> decoded;
  if (!base64_decode(text, decoded) || decoded.size() != 72)
    return std::unexpected(catalog_invalid(
        "signature file: base64 line must decode to exactly 72 bytes"));

  std::array<std::byte, 64> signature{};
  for (int i = 0; i < 64; ++i)
    signature[static_cast<std::size_t>(i)] = decoded[static_cast<std::size_t>(i)];

  // Try each trusted anchor (a flat concatenation of 32-byte keys): the one
  // whose SHA-512(key)[0:8] matches the minisig key id must verify the
  // signature over the exact catalog bytes (M0 key-id convention). Any
  // single verifying anchor succeeds; this is the embedded trusted-certificate
  // LIST (cap.toolchain.anchor's embedded_anchors).
  for (std::size_t off = 0; off < anchor_public_key.size(); off += 32) {
    const std::span<const std::byte> key = anchor_public_key.subspan(off, 32);
    const auto key_digest = sha512(key);
    bool key_id_matches = true;
    for (int i = 0; i < 8; ++i)
      if (decoded[static_cast<std::size_t>(64 + i)] !=
          key_digest[static_cast<std::size_t>(i)]) {
        key_id_matches = false;
        break;
      }
    if (!key_id_matches)
      continue; // not this anchor's key id; try the next trusted key
    if (!ed25519_verify(key, catalog_bytes, signature))
      return std::unexpected(
          catalog_integrity("catalog signature verification failed"));
    return {}; // verified under a trusted anchor
  }
  return std::unexpected(catalog_integrity(
      "signature key id does not match any trusted anchor"));
}

int compare_toolchain_versions(std::string_view a, std::string_view b) {
  std::size_t ia = 0, ib = 0;
  while (ia <= a.size() || ib <= b.size()) {
    const std::size_t ea = a.find('.', ia);
    const std::size_t eb = b.find('.', ib);
    const std::string_view sa = ea == std::string_view::npos
                                    ? a.substr(ia)
                                    : a.substr(ia, ea - ia);
    const std::string_view sb = eb == std::string_view::npos
                                    ? b.substr(ib)
                                    : b.substr(ib, eb - ib);
    unsigned long va = 0, vb = 0;
    for (const char c : sa)
      if (c >= '0' && c <= '9')
        va = va * 10 + static_cast<unsigned>(c - '0');
    for (const char c : sb)
      if (c >= '0' && c <= '9')
        vb = vb * 10 + static_cast<unsigned>(c - '0');
    if (va != vb)
      return va < vb ? -1 : 1;
    const bool a_done = ea == std::string_view::npos;
    const bool b_done = eb == std::string_view::npos;
    if (a_done && b_done)
      return 0;
    ia = a_done ? a.size() : ea + 1;
    ib = b_done ? b.size() : eb + 1;
  }
  return 0;
}

const CatalogEntry *select_latest_stable(const Catalog &catalog,
                                         std::string_view family,
                                         std::string_view target) {
  const CatalogEntry *best = nullptr;
  for (const auto &entry : catalog.entries) {
    if (entry.family != family || entry.target != target)
      continue;
    if (best == nullptr ||
        compare_toolchain_versions(entry.version, best->version) > 0)
      best = &entry;
  }
  return best;
}

} // namespace cap::toolchain
