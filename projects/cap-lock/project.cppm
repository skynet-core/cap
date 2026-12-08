// cap-lock project: workspace-to-lock projection.
// Normative contract: docs/ADR/0020-workspace-lock-v1.md (workspace-local
// v1 subset) and projects/cap-lock/CONTRACTS.md. The projector consumes a
// loaded workspace (independently validated M1 discovery), re-reads exact
// manifest bytes for the digests ADR-0020 normatively requires, and renders
// the canonical lock through cap.lock.local's render_local_lock. External
// sources, local overrides and toolchain/plugin locks are out of the v1
// subset and never reach this module.
module;

#include <algorithm>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.lock.project;

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.lock.local;
import cap.manifest;
import cap.workspace;

export namespace cap::lock {

using cap::core::Diagnostic;
using cap::core::ErrorCode;
using cap::core::Result;
using cap::core::Severity;

/// Projects a loaded workspace into the canonical workspace-local cap.lock
/// (ADR-0020 v1 subset).
///
/// One row per discovered member: the member's own [package].name/version,
/// its workspace-relative directory (the root member of a mixed root uses
/// "."), the SHA-256 of its exact cap.toml bytes, and its direct dependency
/// names in declaration order. The root manifest digest fills
/// workspace-manifest-checksum; a mixed root additionally produces the "."
/// row whose digest equals the root digest (the same file). Row order,
/// escaping and validation limits are render_local_lock's frozen rules.
///
/// The workspace must have been loaded against a stable tree: the digests
/// re-read the exact manifest bytes, so a manifest edited between load and
/// projection is rejected by render_local_lock's consistency rules rather
/// than silently locked.
/// @param[in] fs Injected filesystem adapter; borrowed for the call.
/// @param[in] workspace Loaded workspace; borrowed for the call.
/// @return Result<std::string> Owned canonical lock text, or the
///         propagated filesystem diagnostic / render_local_lock
///         invalid_input.
/// @throws std::bad_alloc, std::length_error While building the result.
Result<std::string> project_workspace_lock(const cap::core::IFileSystem &fs,
                                           const cap::workspace::Workspace &workspace);

} // namespace cap::lock

namespace cap::lock::detail {

/// Builds a failed value result carrying one diagnostic.
/// @tparam T Result value type.
/// @param[in] code Diagnostic error code.
/// @param[in] message Stable reason text.
/// @param[in] fix One-line remedy.
/// @return Result<T> Failed result carrying the diagnostic.
template <typename T>
Result<T> project_error(ErrorCode code, std::string message, std::string fix) {
  Diagnostic d;
  d.code = code;
  d.severity = Severity::error;
  d.message = std::move(message);
  d.remediation = std::move(fix);
  return std::unexpected<Diagnostic>(std::move(d));
}

} // namespace cap::lock::detail

namespace cap::lock {

Result<std::string> project_workspace_lock(const cap::core::IFileSystem &fs,
                                           const cap::workspace::Workspace &workspace) {
  // Root manifest bytes: the workspace-manifest-checksum input and (for a
  // mixed root) the root row's checksum — one read, one hash.
  auto root_manifest =
      fs.read(workspace.root + "/cap.toml");
  if (!root_manifest)
    return std::unexpected<Diagnostic>(root_manifest.error());
  const cap::core::Digest root_digest =
      cap::core::Digest::from_bytes(*root_manifest);

  const std::optional<std::string_view> mixed_root_name =
      workspace.manifest.package
          ? std::optional<std::string_view>(workspace.manifest.package->name)
          : std::nullopt;

  std::vector<LocalLockPackage> rows;
  rows.reserve(workspace.members.size());
  // Member package names: only these become v1 lock edges (external
  // git/registry/non-member declarations never enter the v1 lock —
  // CONTRACTS.md "Projector refinement", ADR-0020's v1 subset rule).
  std::vector<std::string> member_names;
  member_names.reserve(workspace.members.size());
  for (const cap::workspace::PackageMember &member : workspace.members)
    if (member.manifest.package)
      member_names.push_back(member.manifest.package->name);
  for (const cap::workspace::PackageMember &member : workspace.members) {
    if (!member.manifest.package)
      return detail::project_error<std::string>(
          ErrorCode::invalid_input,
          "workspace member without a package: " + member.root,
          "every member declares [package] name and version");

    // Workspace-relative directory: the root member uses "."; contained
    // members carry the suffix after the canonical root prefix.
    std::string relative;
    if (member.root == workspace.root) {
      if (!mixed_root_name.has_value())
        return detail::project_error<std::string>(
            ErrorCode::integrity_failure,
            "root member without a root package: " + member.root,
            "a virtual root contributes no package row");
      relative = ".";
    } else {
      const std::string prefix = workspace.root + "/";
      if (member.root.size() <= prefix.size() ||
          member.root.compare(0, prefix.size(), prefix) != 0)
        return detail::project_error<std::string>(
            ErrorCode::integrity_failure,
            "member path is not contained in the workspace root: " +
                member.root,
            "reload the workspace from inside the root");
      relative = member.root.substr(prefix.size());
    }

    // Exact manifest bytes: reused for the root member (same file as the
    // root manifest) so its digest equals the root digest by construction.
    cap::core::Digest manifest_digest;
    if (member.root == workspace.root) {
      manifest_digest = root_digest;
    } else {
      auto bytes = fs.read(member.root + "/cap.toml");
      if (!bytes)
        return std::unexpected<Diagnostic>(bytes.error());
      manifest_digest = cap::core::Digest::from_bytes(*bytes);
    }

    LocalLockPackage row;
    row.name = member.manifest.package->name;
    row.version = member.manifest.package->version;
    row.workspace_relative_path = std::move(relative);
    row.manifest_digest = manifest_digest;
    for (const cap::manifest::Dependency &dependency :
         member.manifest.dependencies)
      if (std::find(member_names.begin(), member_names.end(),
                    dependency.name) != member_names.end())
        row.dependencies.push_back(dependency.name);
    rows.push_back(std::move(row));
  }

  return render_local_lock(root_digest, mixed_root_name, rows);
}

} // namespace cap::lock
