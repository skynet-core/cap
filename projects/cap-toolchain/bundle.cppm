// cap-toolchain bundle manifest: parse and validate the `manifest.toml`
// inside a toolchain bundle archive (T01 frozen schema, ADR-0028 §2/§6):
//
//   manifest-version = 1
//   [toolchain]  family / version / target
//   [source]     upstream-url (https://) / upstream-commit (40-hex)
//   [components] cc / cxx / ar (64-char lowercase hex sha256 each)
//
// Strict by design: `manifest-version` must be exactly 1 (a foreign version
// is `unsupported_capability` — migrations require an ADR + golden fixture),
// and unknown sections/keys are rejected (a typo'd key must not silently
// pass). The reader is the same minimal TOML subset the config files use
// ([section] headers, double-quoted values or decimal integers, # comments);
// it is deliberately not a general TOML parser.
module;

#include <cstddef>
#include <expected>
#include <map>
#include <string>
#include <string_view>
#include <utility>

export module cap.toolchain.bundle;

import cap.core.diagnostic;

export namespace cap::toolchain {

/// Owned, validated bundle manifest.
struct BundleManifest {
  /// Toolchain family (e.g. "gcc").
  std::string family;
  /// Toolchain version (e.g. "16.2.1").
  std::string version;
  /// Target triple (M0: x86_64-linux-gnu or x86_64-pc-linux-gnu).
  std::string target;
  /// Official upstream stable-release tarball URL (https://).
  std::string upstream_url;
  /// 40-char lowercase hex commit of the release tag the tarball carries.
  std::string upstream_commit;
  /// 64-char lowercase hex sha256 of each bundle component executable.
  std::string cc_digest, cxx_digest, ar_digest;
};

/// Parse and validate a bundle manifest.
/// @param[in] bytes std::string_view — Manifest text (borrowed until the
///        call returns).
/// @param[in] source std::string_view — Path/label for diagnostics.
/// @return core::Result<BundleManifest> — The owned manifest, or a
///         diagnostic: invalid_input for grammar/layout violations,
///         unsupported_capability for a foreign manifest-version.
/// @throws std::bad_alloc If parsing or result storage cannot allocate.
core::Result<BundleManifest> parse_bundle_manifest(std::string_view bytes,
                                                   std::string_view source);

} // namespace cap::toolchain

namespace cap::toolchain {
namespace {

/// Builds an invalid-input diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity invalid_input diagnostic.
core::Diagnostic bundle_invalid(std::string message) {
  return {core::ErrorCode::invalid_input, core::Severity::error,
          std::move(message), {}, {}, {}};
}

/// Builds an unsupported-capability diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity unsupported_capability
///         diagnostic.
core::Diagnostic bundle_unsupported(std::string message) {
  return {core::ErrorCode::unsupported_capability, core::Severity::error,
          std::move(message), {}, {}, {}};
}

/// Trim ASCII whitespace from both ends.
/// @param[in] s std::string_view — Raw slice.
/// @return std::string_view — Trimmed slice.
std::string_view bundle_trim(std::string_view s) {
  const auto is_ws = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  };
  while (!s.empty() && is_ws(s.front()))
    s.remove_prefix(1);
  while (!s.empty() && is_ws(s.back()))
    s.remove_suffix(1);
  return s;
}

/// Parse the bundle-manifest TOML subset into section-qualified keys
/// ("toolchain.family"). Malformed lines carry 1-based line numbers.
/// @param[in] text std::string_view — File bytes.
/// @param[in] source const std::string& — Label for diagnostics.
/// @return core::Result<std::map<std::string, std::string>> — Parsed keys.
core::Result<std::map<std::string, std::string>>
bundle_parse_toml(std::string_view text, const std::string &source) {
  std::map<std::string, std::string> out;
  std::string section;
  std::size_t i = 0;
  std::size_t line_no = 0;
  while (i < text.size()) {
    const std::size_t eol = text.find('\n', i);
    std::string_view line =
        text.substr(i, (eol == std::string_view::npos ? text.size() : eol) - i);
    i = (eol == std::string_view::npos) ? text.size() : eol + 1;
    ++line_no;
    const std::string err =
        source + ":" + std::to_string(line_no) + ": ";
    if (const std::size_t hash = line.find('#'); hash != std::string_view::npos)
      line = line.substr(0, hash);
    line = bundle_trim(line);
    if (line.empty())
      continue;
    if (line.front() == '[') {
      if (line.size() < 2 || line.back() != ']')
        return std::unexpected(
            bundle_invalid(err + "malformed section header"));
      section = std::string(bundle_trim(line.substr(1, line.size() - 2)));
      continue;
    }
    const std::size_t eq = line.find('=');
    if (eq == std::string_view::npos)
      return std::unexpected(bundle_invalid(err + "expected key = \"value\""));
    std::string key = std::string(bundle_trim(line.substr(0, eq)));
    std::string_view val = bundle_trim(line.substr(eq + 1));
    if (key.empty())
      return std::unexpected(
          bundle_invalid(err + "expected a non-empty key"));
    std::string value;
    if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
      value = std::string(val.substr(1, val.size() - 2));
    } else {
      // Unquoted decimal integer (manifest-version).
      bool digits = !val.empty();
      for (const char c : val)
        if (c < '0' || c > '9')
          digits = false;
      if (!digits)
        return std::unexpected(bundle_invalid(
            err + "expected a double-quoted value or a decimal integer"));
      value = std::string(val);
    }
    out[section.empty() ? key : section + "." + key] = std::move(value);
  }
  return out;
}

/// Lowercase-hex string of an exact length.
/// @param[in] s std::string_view — Candidate.
/// @param[in] n std::size_t — Required length.
/// @return bool — True when s is exactly n lowercase hex characters.
bool is_hex_n(std::string_view s, std::size_t n) {
  if (s.size() != n)
    return false;
  for (const char c : s)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
  return true;
}

/// Version grammar: one or more dot-separated decimal components.
/// @param[in] s std::string_view — Candidate.
/// @return bool — True when well-formed.
bool is_version(std::string_view s) {
  if (s.empty())
    return false;
  std::size_t digits = 0;
  for (std::size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (c >= '0' && c <= '9') {
      ++digits;
    } else if (c == '.') {
      if (digits == 0)
        return false; // empty component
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
bool is_family(std::string_view s) {
  if (s.empty() || !((s[0] >= 'a' && s[0] <= 'z')))
    return false;
  for (std::size_t i = 1; i < s.size(); ++i) {
    const char c = s[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
          c == '-' || c == '.'))
      return false;
  }
  return true;
}

} // namespace

core::Result<BundleManifest> parse_bundle_manifest(std::string_view bytes,
                                                   std::string_view source) {
  auto parsed = bundle_parse_toml(bytes, std::string(source));
  if (!parsed)
    return std::unexpected(parsed.error());
  const auto &k = *parsed;
  const std::string label(source);

  // manifest-version must be exactly 1.
  const auto version_it = k.find("manifest-version");
  if (version_it == k.end())
    return std::unexpected(
        bundle_invalid(label + ": manifest-version is required"));
  if (version_it->second != "1")
    return std::unexpected(bundle_unsupported(
        label + ": unsupported manifest-version \"" + version_it->second +
        "\" (this build requires 1)"));

  // Strict schema: every key must be known.
  static const std::map<std::string, int> k_known = {
      {"manifest-version", 0},
      {"toolchain.family", 0}, {"toolchain.version", 0},
      {"toolchain.target", 0}, {"source.upstream-url", 0},
      {"source.upstream-commit", 0}, {"components.cc", 0},
      {"components.cxx", 0}, {"components.ar", 0}};
  for (const auto &[key, unused] : k_known) {
    (void)unused;
    if (k.count(key) == 0)
      return std::unexpected(bundle_invalid(label + ": missing required key " +
                                            key));
  }
  for (const auto &[key, value] : k) {
    (void)value;
    if (k_known.count(key) == 0)
      return std::unexpected(bundle_invalid(
          label + ": unknown key \"" + key + "\""));
  }

  BundleManifest out;
  out.family = k.at("toolchain.family");
  out.version = k.at("toolchain.version");
  out.target = k.at("toolchain.target");
  out.upstream_url = k.at("source.upstream-url");
  out.upstream_commit = k.at("source.upstream-commit");
  out.cc_digest = k.at("components.cc");
  out.cxx_digest = k.at("components.cxx");
  out.ar_digest = k.at("components.ar");

  if (!is_family(out.family))
    return std::unexpected(
        bundle_invalid(label + ": invalid toolchain family \"" + out.family +
                       "\""));
  if (!is_version(out.version))
    return std::unexpected(
        bundle_invalid(label + ": invalid toolchain version \"" + out.version +
                       "\""));
  if (out.target != "x86_64-linux-gnu" && out.target != "x86_64-pc-linux-gnu")
    return std::unexpected(bundle_invalid(
        label + ": unsupported target \"" + out.target +
        "\" (M0 supports the x86_64-linux-gnu host triples)"));
  if (out.upstream_url.rfind("https://", 0) != 0)
    return std::unexpected(bundle_invalid(
        label + ": source.upstream-url must be an https:// URL"));
  if (!is_hex_n(out.upstream_commit, 40))
    return std::unexpected(bundle_invalid(
        label + ": source.upstream-commit must be 40-char lowercase hex"));
  if (!is_hex_n(out.cc_digest, 64) || !is_hex_n(out.cxx_digest, 64) ||
      !is_hex_n(out.ar_digest, 64))
    return std::unexpected(bundle_invalid(
        label + ": component digests must be 64-char lowercase hex"));
  return out;
}

} // namespace cap::toolchain
