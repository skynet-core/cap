// cap-lock: canonical workspace-local cap.lock v1 writer.
// Normative contract: docs/ADR/0020-workspace-lock-v1.md (ported and
// re-frozen 2026-12-08, goal G2). Pure writer: no filesystem, process,
// network, reader, resolution, CLI, install, toolchain/plugin-lock or
// bootstrap responsibilities. See projects/cap-lock/CONTRACTS.md.
module;

#include <algorithm>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

export module cap.lock.local;

import cap.core.diagnostic;
import cap.core.digest;

export namespace cap::lock {

/// One canonical workspace lock row (ADR-0020 LocalLockPackage).
///
/// Supply one row for each member in the whole validated workspace, not a
/// selected target closure.
struct LocalLockPackage {
  /// Member [package].name; package grammar, 1-255 bytes.
  std::string name;
  /// Member version; nonempty printable ASCII up to 255 bytes. The writer
  /// performs no SemVer interpretation.
  std::string version;
  /// Canonical workspace-relative directory; "." only for the single mixed
  /// root row. The writer never normalizes the spelling.
  std::string workspace_relative_path;
  /// SHA-256 of the member's exact verified cap.toml bytes. For the mixed
  /// root row this must equal the workspace root digest.
  cap::core::Digest manifest_digest;
  /// Direct dependency names in declaration order; validated against the
  /// supplied rows (unknown, self, duplicate and cyclic edges are
  /// rejected). Order is preserved exactly in the encoded output.
  std::vector<std::string> dependencies;
};

/// Renders the canonical workspace-local cap.lock v1 TOML (ADR-0020).
///
/// Inputs are borrowed synchronously and must remain unchanged until
/// return; nothing escapes by reference. The result is owned canonical
/// TOML or an invalid_input diagnostic with a stable reason, the offending
/// field and package/edge index where applicable, and a one-line remedy;
/// raw user strings and paths never appear in diagnostics. Only
/// std::bad_alloc and std::length_error may escape. Independent calls run
/// concurrently with no shared state.
///
/// Validation order is deterministic for a given input order: per-row
/// fields (name, version, path, dependency names) in input order, then
/// package and edge count limits, then mixed-root argument/row
/// consistency, then dependency graph checks (dangling, self, duplicate,
/// cycle), then the 8 MiB encoded-size accounting.
/// @param[in] workspace_manifest_digest SHA-256 of the exact
///            workspace-root cap.toml bytes (virtual roots included);
///            typed digests of any value are accepted, no byte provenance
///            is asserted.
/// @param[in] mixed_root_name Optional borrow of the root manifest's
///            [package].name; absent means a virtual root. Present:
///            requires exactly one "." row whose name equals this valid
///            package name and whose digest equals the root digest.
/// @param[in] packages One row per validated workspace member.
/// @return Result<std::string> Owned canonical TOML, or the invalid_input
///         diagnostic for the first violation in the documented order.
cap::core::Result<std::string> render_local_lock(
    const cap::core::Digest &workspace_manifest_digest,
    std::optional<std::string_view> mixed_root_name,
    std::span<const LocalLockPackage> packages);

} // namespace cap::lock

namespace cap::lock::detail {

/// Maximum encoded rows.
constexpr std::size_t kMaxPackages = 4096;
/// Maximum total direct dependency edges.
constexpr std::size_t kMaxEdges = 65536;
/// Maximum encoded TOML size (8 MiB).
constexpr std::size_t kMaxEncodedBytes = 8u * 1024u * 1024u;
/// Length of the exact "workspace:" id prefix.
constexpr std::size_t kIdPrefixLength = 10;
/// Maximum package name bytes.
constexpr std::size_t kMaxNameBytes = 255;
/// Maximum version bytes.
constexpr std::size_t kMaxVersionBytes = 255;
/// Maximum workspace-relative path bytes.
constexpr std::size_t kMaxPathBytes = 4095;
/// Maximum single path component bytes.
constexpr std::size_t kMaxComponentBytes = 255;
/// Digest hex encoding length.
constexpr std::size_t kDigestHexLength = 64;

/// True for one valid name character at position \p first.
/// @param[in] c Candidate byte.
/// @param[in] first True for the name's first byte.
/// @return bool True when ASCII letter/digit (first) or letter/digit/_/- .
constexpr bool name_char(char c, bool first) {
  const unsigned char u = static_cast<unsigned char>(c);
  if ((u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') ||
      (u >= 'a' && u <= 'z'))
    return true;
  return !first && (u == '_' || u == '-');
}

/// Validates the M1 package name grammar and length.
/// @param[in] name Candidate name.
/// @return bool True when 1-255 bytes with a letter/digit first byte.
constexpr bool valid_name(std::string_view name) {
  if (name.empty() || name.size() > kMaxNameBytes)
    return false;
  if (!name_char(name[0], true))
    return false;
  for (char c : name)
    if (!name_char(c, false))
      return false;
  return true;
}

/// True for one printable ASCII byte (0x20-0x7e).
/// @param[in] c Candidate byte.
/// @return bool True inside the printable ASCII range.
constexpr bool printable_ascii(char c) {
  const unsigned char u = static_cast<unsigned char>(c);
  return u >= 0x20 && u <= 0x7e;
}

/// Validates a version: nonempty printable ASCII up to 255 bytes.
/// @param[in] version Candidate version.
/// @return bool True when the grammar and length hold.
constexpr bool valid_version(std::string_view version) {
  if (version.empty() || version.size() > kMaxVersionBytes)
    return false;
  for (char c : version)
    if (!printable_ascii(c))
      return false;
  return true;
}

/// Validates one path component against the ADR-0020 suffix grammar.
/// @param[in] component Candidate component (no separators).
/// @return bool True when 1-255 printable ASCII bytes excluding / \ : and
///         not "." or "..".
constexpr bool valid_component(std::string_view component) {
  if (component.empty() || component.size() > kMaxComponentBytes)
    return false;
  if (component == "." || component == "..")
    return false;
  for (char c : component) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || u > 0x7e)
      return false;
    if (u == '/' || u == '\\' || u == ':')
      return false;
  }
  return true;
}

/// Validates a workspace-relative path (never "."; the caller handles the
/// mixed-root row separately).
/// @param[in] path Candidate path, 1-4095 bytes.
/// @return bool True when the grammar holds: /-separated valid components,
///         no leading/trailing/repeated separators, no absolute path.
constexpr bool valid_path(std::string_view path) {
  if (path.empty() || path.size() > kMaxPathBytes)
    return false;
  if (path == ".")
    return false;
  if (path.front() == '/' || path.back() == '/')
    return false;
  std::size_t start = 0;
  while (start < path.size()) {
    const std::size_t slash = path.find('/', start);
    const std::size_t end =
        slash == std::string_view::npos ? path.size() : slash;
    if (!valid_component(path.substr(start, end - start)))
      return false;
    if (slash == std::string_view::npos)
      break;
    start = slash + 1;
  }
  return true;
}

/// Encoded length of \p s with TOML double-quote escaping (" and \ only).
/// @param[in] s Candidate string.
/// @return std::size_t Escaped byte length.
inline std::size_t escaped_length(std::string_view s) {
  std::size_t length = s.size();
  for (char c : s)
    if (c == '"' || c == '\\')
      ++length;
  return length;
}

/// Appends \p s with TOML double-quote escaping to \p out (no quotes).
/// @param[in,out] out Destination.
/// @param[in] s Source string.
inline void append_escaped(std::string &out, std::string_view s) {
  for (char c : s) {
    if (c == '"' || c == '\\')
      out.push_back('\\');
    out.push_back(c);
  }
}

/// Checked running total enforcing the encoded-size limit before any
/// allocation (ADR-0020: verify each increment fits the remaining allowed
/// capacity before adding it).
struct CheckedSize {
  /// Bytes accounted so far; never exceeds \p limit.
  std::size_t total = 0;
  /// Allowed capacity for this accounting run.
  std::size_t limit;

  /// Accounts one increment.
  /// @param[in] increment Bytes to account for.
  /// @return bool False when the increment would exceed the limit.
  bool add(std::size_t increment) {
    if (increment > limit - total)
      return false;
    total += increment;
    return true;
  }
};

/// Builds an invalid_input diagnostic with reason, field/index and remedy.
/// @param[in] message Stable reason including field and index where applicable.
/// @param[in] fix One-line remedy.
/// @return Result<std::string> Failed result carrying the diagnostic.
inline cap::core::Result<std::string> lock_error(std::string message,
                                                 std::string fix) {
  cap::core::Diagnostic d;
  d.code = cap::core::ErrorCode::invalid_input;
  d.severity = cap::core::Severity::error;
  d.message = std::move(message);
  d.remediation = std::move(fix);
  return std::unexpected<cap::core::Diagnostic>(std::move(d));
}

/// One validated row: encoded identity plus its graph position.
struct ValidatedRow {
  /// Row index in the caller's input order.
  std::size_t index;
  /// Canonical id ("workspace:" + name).
  std::string id;
  /// Escaped-safe name (raw; escaping happens at render).
  std::string name;
  /// Raw version.
  std::string version;
  /// Raw workspace-relative path.
  std::string path;
  /// True for the single mixed-root "." row.
  bool root_row;
  /// Member manifest digest.
  cap::core::Digest manifest_digest;
  /// Direct dependency names in declaration order (pass-1 validated).
  std::vector<std::string> dependency_names;
  /// Direct dependency row indices in declaration order (pass-2 resolved).
  std::vector<std::size_t> dependency_rows;
  /// Encoded dependency ids in declaration order (escaped at render).
  std::vector<std::string> dependency_ids;
};

} // namespace cap::lock::detail

namespace cap::lock {

cap::core::Result<std::string> render_local_lock(
    const cap::core::Digest &workspace_manifest_digest,
    std::optional<std::string_view> mixed_root_name,
    std::span<const LocalLockPackage> packages) {
  using cap::core::Diagnostic;
  using detail::CheckedSize;
  using detail::ValidatedRow;

  // Count limits first: they bound every later loop.
  if (packages.size() > detail::kMaxPackages)
    return detail::lock_error(
        "package count exceeds the 4096 limit",
        "reduce the workspace member count");

  if (mixed_root_name.has_value() &&
      !detail::valid_name(*mixed_root_name))
    return detail::lock_error("mixed root package name malformed",
                              "use a valid package name for the root");

  // Per-row field validation in input order (deterministic diagnostics).
  std::vector<ValidatedRow> rows;
  rows.reserve(packages.size());
  std::unordered_map<std::string_view, std::size_t> name_index;
  std::unordered_map<std::string_view, std::size_t> path_index;
  name_index.reserve(packages.size() * 2);
  path_index.reserve(packages.size() * 2);
  std::size_t total_edges = 0;
  std::size_t root_row_count = 0;

  for (std::size_t i = 0; i < packages.size(); ++i) {
    const LocalLockPackage &pkg = packages[i];
    if (!detail::valid_name(pkg.name))
      return detail::lock_error(
          "package name malformed at package index " + std::to_string(i),
          "use 1-255 bytes: first ASCII letter or digit, then letters, "
          "digits, _ or -");
    if (!detail::valid_version(pkg.version))
      return detail::lock_error(
          "package version malformed at package index " + std::to_string(i),
          "use nonempty printable ASCII up to 255 bytes");

    const bool root_path = pkg.workspace_relative_path == ".";
    if (root_path) {
      if (!mixed_root_name.has_value())
        return detail::lock_error(
            "mixed-root path used without a mixed root name at package "
            "index " + std::to_string(i),
            "pass mixed_root_name for a mixed root or use "
            "workspace-relative directories");
      if (pkg.name != *mixed_root_name)
        return detail::lock_error(
            "mixed root row name does not match the root package name at "
            "package index " + std::to_string(i),
            "the single \".\" row must carry the root package name");
      if (pkg.manifest_digest != workspace_manifest_digest)
        return detail::lock_error(
            "mixed root row digest does not equal the workspace manifest "
            "digest at package index " + std::to_string(i),
            "hash the exact root cap.toml bytes once and supply that "
            "digest for both fields");
      ++root_row_count;
    } else if (!detail::valid_path(pkg.workspace_relative_path)) {
      return detail::lock_error(
          "package relative path malformed at package index " +
              std::to_string(i),
          "use 1-4095 bytes of /-separated components (1-255 printable "
          "ASCII bytes, no . or .. components, no leading, trailing or "
          "repeated /)");
    }

    if (!name_index.emplace(pkg.name, i).second)
      return detail::lock_error(
          "duplicate package name at package index " + std::to_string(i),
          "use unique package names");
    if (!path_index.emplace(pkg.workspace_relative_path, i).second)
      return detail::lock_error(
          "duplicate package relative path at package index " +
              std::to_string(i),
          "use unique workspace-relative directories");

    ValidatedRow row;
    row.index = i;
    row.id.reserve(detail::kIdPrefixLength + pkg.name.size());
    row.id.append("workspace:", detail::kIdPrefixLength);
    row.id.append(pkg.name);
    row.name = pkg.name;
    row.version = pkg.version;
    row.path = pkg.workspace_relative_path;
    row.root_row = root_path;
    row.manifest_digest = pkg.manifest_digest;
    row.dependency_names.reserve(pkg.dependencies.size());
    row.dependency_rows.reserve(pkg.dependencies.size());
    row.dependency_ids.reserve(pkg.dependencies.size());

    std::unordered_map<std::string_view, bool> seen_dependency;
    seen_dependency.reserve(pkg.dependencies.size() * 2);
    for (std::size_t j = 0; j < pkg.dependencies.size(); ++j) {
      const std::string_view dep = pkg.dependencies[j];
      if (!detail::valid_name(dep))
        return detail::lock_error(
            "dependency name malformed at package index " +
                std::to_string(i) + " edge " + std::to_string(j),
            "use valid package names for direct dependencies");
      if (dep == pkg.name)
        return detail::lock_error(
            "self dependency at package index " + std::to_string(i) +
                " edge " + std::to_string(j),
            "remove the self dependency");
      if (!seen_dependency.emplace(dep, true).second)
        return detail::lock_error(
            "duplicate dependency at package index " + std::to_string(i) +
                " edge " + std::to_string(j),
            "list each direct dependency once per row");
      row.dependency_names.emplace_back(dep);
    }
    rows.push_back(std::move(row));
  }

  // Mixed-root row presence (the "." rows were validated above; two "."
  // rows are impossible: both would carry the root name and fail the
  // duplicate-name check first).
  if (mixed_root_name.has_value() && root_row_count == 0)
    return detail::lock_error("mixed root package row missing",
                              "supply exactly one \".\" row for the "
                              "mixed root");

  // Pass 2: resolve dependency references after every name is indexed, so
  // forward references are valid; row/edge order stays deterministic.
  for (std::size_t i = 0; i < rows.size(); ++i) {
    ValidatedRow &row = rows[i];
    for (std::size_t j = 0; j < row.dependency_names.size(); ++j) {
      const std::string_view dep = row.dependency_names[j];
      const auto found = name_index.find(dep);
      if (found == name_index.end())
        return detail::lock_error(
            "unknown dependency name at package index " + std::to_string(i) +
                " edge " + std::to_string(j),
            "declare every direct dependency as a workspace member");
      if (total_edges >= detail::kMaxEdges)
        return detail::lock_error(
            "edge count exceeds the 65536 limit",
            "reduce the number of direct dependency edges");
      ++total_edges;
      row.dependency_rows.push_back(found->second);
      std::string dependency_id;
      dependency_id.reserve(detail::kIdPrefixLength + dep.size());
      dependency_id.append("workspace:", detail::kIdPrefixLength);
      dependency_id.append(dep);
      row.dependency_ids.push_back(std::move(dependency_id));
    }
  }

  // Deterministic cycle check: iterative DFS, roots and edges in input
  // order; the reported member is the one that remained blocked, not
  // necessarily on the cycle (ADR-0020).
  {
    std::vector<unsigned char> color(rows.size(), 0); // 0 white, 1 gray, 2 black
    std::vector<std::pair<std::size_t, std::size_t>> stack;
    for (std::size_t root = 0; root < rows.size(); ++root) {
      if (color[root] != 0)
        continue;
      color[root] = 1;
      stack.emplace_back(root, 0);
      while (!stack.empty()) {
        auto &[node, edge] = stack.back();
        if (edge < rows[node].dependency_rows.size()) {
          const std::size_t next = rows[node].dependency_rows[edge++];
          if (color[next] == 1)
            return detail::lock_error(
                "dependency cycle: member at package index " +
                    std::to_string(rows[next].index) +
                    " remained blocked during deterministic cycle checking",
                "remove the dependency cycle");
          if (color[next] == 0) {
            color[next] = 1;
            stack.emplace_back(next, 0);
          }
          continue;
        }
        color[node] = 2;
        stack.pop_back();
      }
    }
  }

  // Checked encoded-size accounting before any output allocation.
  const auto over_limit = [] {
    return detail::lock_error(
        "encoded lock exceeds the 8 MiB limit",
        "reduce package count, names, versions, paths or dependency counts");
  };
  detail::CheckedSize accounting{17 + 31 + detail::kDigestHexLength + 2,
                                 detail::kMaxEncodedBytes};
  // The header is a fixed 114 bytes — provably under the 8 MiB limit — so
  // it seeds the running total without a checked increment.
  for (const ValidatedRow &row : rows) {
    // "\n[[package]]\n" plus the six field lines.
    if (!accounting.add(13) ||
        !accounting.add(5 + detail::escaped_length(row.id) + 3) ||
        !accounting.add(7 + detail::escaped_length(row.name) + 3) ||
        !accounting.add(10 + detail::escaped_length(row.version) + 3) ||
        // "source = \"path:" (15) + escaped path + quote + LF.
        !accounting.add(15 + detail::escaped_length(row.path) + 2) ||
        !accounting.add(11 + detail::kDigestHexLength + 3) ||
        // "dependencies = [" plus quoted ids joined by ", " plus "]\n".
        !accounting.add(16) || !accounting.add(2))
      return over_limit();
    for (std::size_t j = 0; j < row.dependency_ids.size(); ++j) {
      const std::size_t quoted =
          detail::escaped_length(row.dependency_ids[j]) + 2;
      if (!accounting.add(quoted) ||
          (j + 1 < row.dependency_ids.size() && !accounting.add(2)))
        return over_limit();
    }
  }

  // Row order: unsigned bytewise lexicographic order of id (serialization
  // order only; consumers derive traversal independently).
  std::vector<std::size_t> order(rows.size());
  for (std::size_t i = 0; i < order.size(); ++i)
    order[i] = i;
  std::sort(order.begin(), order.end(),
            [&rows](std::size_t a, std::size_t b) {
              return rows[a].id < rows[b].id;
            });

  // Render: the accounting above is exact, so the reserve holds and no
  // append reallocates or overflows.
  std::string out;
  out.reserve(accounting.total);
  out.append("lock-version = 1\n", 17);
  out.append("workspace-manifest-checksum = \"");
  out.append(workspace_manifest_digest.hex());
  out.append("\"\n");
  for (std::size_t position = 0; position < order.size(); ++position) {
    const ValidatedRow &row = rows[order[position]];
    out.append("\n[[package]]\n", 13);
    out.append("id = \"");
    detail::append_escaped(out, row.id);
    out.append("\"\n");
    out.append("name = \"");
    detail::append_escaped(out, row.name);
    out.append("\"\n");
    out.append("version = \"");
    detail::append_escaped(out, row.version);
    out.append("\"\n");
    out.append("source = \"path:");
    detail::append_escaped(out, row.path);
    out.append("\"\n");
    out.append("checksum = \"");
    out.append(row.manifest_digest.hex());
    out.append("\"\n");
    out.append("dependencies = [", 16);
    for (std::size_t j = 0; j < row.dependency_ids.size(); ++j) {
      if (j != 0)
        out.append(", ", 2);
      out.push_back('"');
      detail::append_escaped(out, row.dependency_ids[j]);
      out.push_back('"');
    }
    out.append("]\n", 2);
  }
  return out;
}

} // namespace cap::lock
