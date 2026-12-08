// cap-cli pipeline: dependency pipeline stage (G3).
// Normative contract: projects/cap-cli/CONTRACTS.md ("Frozen G3 slice —
// dependency pipeline", 2026-12-08; refined once before code: the fetch
// stage is the already-frozen awaitable fetch_cached, so the synchronous
// half is a plan function). Wires the frozen G2/G3 machinery into the
// build flow: map manifest dependencies -> resolve -> index digests ->
// lock projection (+ pre-fetch drift check). The fetch stage is
// cap.sources.coordinator::fetch_cached over the plan's requests.
module;

#include <cstddef>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.cli.pipeline;

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.lock.project;
import cap.manifest;
import cap.resolver;
import cap.sources;
import cap.workspace;

export namespace cap::cli {

using cap::core::Diagnostic;
using cap::core::ErrorCode;
using cap::core::Result;

/// One injected registry index entry: a candidate package version and
/// its declared artifact digest (CONTRACTS.md frozen G3 slice). The
/// fixture flow supplies a checked-in index; the read-only registry
/// client's metadata will supply it later.
struct RegistryIndexRecord {
  /// Package name (resolver candidate identity).
  std::string name;
  /// Version text; parsed through resolver::Version::parse (malformed is
  /// invalid_input naming the record index).
  std::string version;
  /// Declared artifact content digest (registry fetch verification).
  cap::core::Digest artifact_digest;
  /// Registry base url serving the artifact; the fetch pin's registry
  /// (the manifest's registry name is retained for future multi-registry
  /// dispatch, not resolved in this slice).
  std::string base_url;
};

/// The synchronous pipeline outcome: fetch requests in resolution order
/// plus the rendered members lock text. The fetch stage is
/// cap.sources.coordinator::fetch_cached over \c requests; the caller
/// (CLI flow, tests) drives the awaitable and combines the verified
/// outcomes with \c lock_toml.
struct DependencyAcquisitionPlan {
  /// One fetch request per resolved dependency (resolution order);
  /// registry pins carry the index digest.
  std::vector<cap::sources::FetchRequest> requests;
  /// Rendered canonical ADR-0020 v1 lock text (workspace members only;
  /// external sources never enter the v1 lock).
  std::string lock_toml;
};

namespace detail {

/// Builds a failed value result carrying one diagnostic.
/// @tparam T Result value type.
/// @param[in] code Diagnostic error code.
/// @param[in] message Stable reason text.
/// @param[in] fix One-line remedy.
/// @return Result<T> Failed result carrying the diagnostic.
template <typename T>
Result<T> pipeline_error(ErrorCode code, std::string message,
                         std::string fix) {
  Diagnostic diagnostic;
  diagnostic.code = code;
  diagnostic.severity = cap::core::Severity::error;
  diagnostic.message = std::move(message);
  diagnostic.remediation = std::move(fix);
  return std::unexpected<Diagnostic>(std::move(diagnostic));
}

} // namespace detail

/// Plans the dependency acquisition for one consumer's declared
/// dependencies (CONTRACTS.md frozen G3 slice): manifest mapping
/// (path dependencies matched against the members), SemVer resolution
/// against the injected index, index digest lookup, lock projection and
/// the pre-fetch drift check. Synchronous; the fetch stage is
/// fetch_cached over the returned requests.
/// @param[in] workspace Loaded workspace; borrowed for the call (member
///        names + lock projection).
/// @param[in] consumer_root The declaring consumer member's root;
///        manifest dependency paths are member-relative.
/// @param[in] dependencies The consumer's declared manifest
///        dependencies, borrowed for the call.
/// @param[in] index The injected registry index, borrowed for the call.
/// @param[in] fs Injected filesystem adapter (path canonicalization,
///        lock projection + drift read); borrowed for the call.
/// @return Result<DependencyAcquisitionPlan> The plan, or the mapped /
///         resolver / index / projection / drift diagnostic verbatim
///         (invalid_input, missing_resource or integrity_failure as
///         documented per step).
/// @throws std::bad_alloc, std::length_error While building the result.
Result<DependencyAcquisitionPlan> plan_dependency_pipeline(
    const cap::workspace::Workspace &workspace,
    const std::string &consumer_root,
    std::span<const cap::manifest::Dependency> dependencies,
    std::span<const RegistryIndexRecord> index,
    const cap::core::IFileSystem &fs);

} // namespace cap::cli

namespace cap::cli {

Result<DependencyAcquisitionPlan> plan_dependency_pipeline(
    const cap::workspace::Workspace &workspace,
    const std::string &consumer_root,
    std::span<const cap::manifest::Dependency> dependencies,
    std::span<const RegistryIndexRecord> index,
    const cap::core::IFileSystem &fs) {
  // Step 1: map manifest dependencies to resolver dependencies.
  std::vector<cap::resolver::Dependency> mapped;
  mapped.reserve(dependencies.size());
  for (const auto &dep : dependencies) {
    cap::resolver::Dependency mapped_dep;
    mapped_dep.name = dep.name;
    switch (dep.kind) {
    case cap::manifest::DependencyKind::Path: {
      // Member-relative declaration: canonicalize against the consumer
      // root and match the members (CONTRACTS.md frozen G3 slice).
      auto canonical =
          fs.canonicalize(consumer_root + "/" + dep.path);
      if (!canonical)
        return std::unexpected<Diagnostic>(canonical.error());
      const cap::workspace::PackageMember *matched = nullptr;
      for (const auto &member : workspace.members)
        if (member.root == *canonical)
          matched = &member;
      if (matched != nullptr) {
        if (!matched->manifest.package ||
            matched->manifest.package->name != dep.name)
          return detail::pipeline_error<DependencyAcquisitionPlan>(
              ErrorCode::invalid_input,
              "dependency name mismatch: " + dep.name,
              "the dependency name must match the member's package name");
        // Workspace member: resolved by name, fetched never.
        mapped_dep.kind = cap::resolver::SourceKind::Workspace;
        break;
      }
      // External path dependency: the fetch pin is workspace-relative.
      std::error_code ec;
      const auto relative =
          std::filesystem::relative(*canonical, workspace.root, ec);
      if (ec)
        return detail::pipeline_error<DependencyAcquisitionPlan>(
            ErrorCode::invalid_input,
            "dependency path outside the workspace: " + dep.name,
            "declare a path inside the workspace");
      mapped_dep.kind = cap::resolver::SourceKind::Path;
      mapped_dep.path = relative.string();
      break;
    }
    case cap::manifest::DependencyKind::Git:
      mapped_dep.kind = cap::resolver::SourceKind::Git;
      mapped_dep.git_url = dep.git_url;
      mapped_dep.git_rev = dep.git_rev;
      break;
    case cap::manifest::DependencyKind::Registry:
      mapped_dep.kind = cap::resolver::SourceKind::Registry;
      mapped_dep.registry = dep.registry;
      mapped_dep.requirement = dep.version;
      break;
    }
    mapped.push_back(std::move(mapped_dep));
  }

  // Step 2: workspace member names (package-bearing members; virtual
  // roots contribute none).
  std::vector<std::string> member_names;
  for (const auto &member : workspace.members)
    if (member.manifest.package)
      member_names.push_back(member.manifest.package->name);

  // Step 3: index candidates (versions parsed; malformed is invalid).
  std::vector<cap::resolver::Candidate> candidates;
  candidates.reserve(index.size());
  for (std::size_t i = 0; i < index.size(); ++i) {
    auto version = cap::resolver::Version::parse(index[i].version);
    if (!version)
      return detail::pipeline_error<DependencyAcquisitionPlan>(
          ErrorCode::invalid_input,
          "registry index record " + std::to_string(i) +
              " has a malformed version",
          "declare full semantic-version texts in the registry index");
    candidates.push_back(
        cap::resolver::Candidate{index[i].name, *version});
  }

  // Step 4: resolve (diagnostics verbatim: unsatisfiable requirements,
  // shadowing, duplicates).
  auto resolved = cap::resolver::resolve(mapped, member_names, candidates);
  if (!resolved)
    return std::unexpected<Diagnostic>(resolved.error());

  // Steps 5-6: fetch pins + index digests (resolved order).
  DependencyAcquisitionPlan plan;
  plan.requests.reserve(resolved->size());
  for (const auto &dep : *resolved) {
    if (dep.kind == cap::resolver::SourceKind::Workspace)
      // In-tree member: no fetch request (the workspace build flow
      // covers it).
      continue;
    cap::sources::FetchRequest request;
    request.name = dep.name;
    switch (dep.kind) {
    case cap::resolver::SourceKind::Path:
      request.pin.kind = cap::sources::SourcePinKind::Path;
      request.pin.path = dep.path;
      break;
    case cap::resolver::SourceKind::Git:
      request.pin.kind = cap::sources::SourcePinKind::Git;
      request.pin.git_url = dep.git_url;
      request.pin.git_rev = dep.git_rev;
      break;
    case cap::resolver::SourceKind::Registry: {
      request.pin.kind = cap::sources::SourcePinKind::Registry;
      if (!dep.version)
        return detail::pipeline_error<DependencyAcquisitionPlan>(
            ErrorCode::internal,
            "resolved registry dependency without a version: " + dep.name,
            "the resolver contract guarantees a resolved version");
      request.pin.version = dep.version->to_string();
      // The index record supplies the digest and the registry base url.
      const RegistryIndexRecord *record = nullptr;
      for (const auto &entry : index) {
        auto entry_version =
            cap::resolver::Version::parse(entry.version);
        if (entry_version && *entry_version == *dep.version &&
            entry.name == dep.name) {
          record = &entry;
          break;
        }
      }
      if (record == nullptr)
        return detail::pipeline_error<DependencyAcquisitionPlan>(
            ErrorCode::invalid_input,
            "registry index has no record for " + dep.name + " " +
                request.pin.version,
            "every index candidate must declare its digest and base url");
      request.pin.registry = record->base_url;
      request.pin.digest = record->artifact_digest;
      break;
    }
    case cap::resolver::SourceKind::Workspace:
      // Unreachable: filtered above.
      return detail::pipeline_error<DependencyAcquisitionPlan>(
          ErrorCode::internal,
          "workspace-kind dependency reached the fetch pin switch",
          "internal invariant violation");
    }
    plan.requests.push_back(std::move(request));
  }

  // Step 7: lock projection (members only; external sources never
  // enter the v1 lock).
  auto lock = cap::lock::project_workspace_lock(fs, workspace);
  if (!lock)
    return std::unexpected<Diagnostic>(lock.error());
  plan.lock_toml = std::move(*lock);

  // Step 8: the pre-fetch drift check — a committed cap.lock must equal
  // the rendered bytes; a missing lock is fine (the caller writes it).
  auto committed = fs.read(workspace.root + "/cap.lock");
  if (committed) {
    const std::string_view rendered(plan.lock_toml);
    const auto *rendered_bytes =
        reinterpret_cast<const std::byte *>(rendered.data());
    const std::vector<std::byte> rendered_view(
        rendered_bytes, rendered_bytes + rendered.size());
    if (*committed != rendered_view)
      return detail::pipeline_error<DependencyAcquisitionPlan>(
          ErrorCode::invalid_input,
          "lockfile drift: cap.lock does not match the projected "
          "workspace lock",
          "regenerate cap.lock from the current manifests");
  } else if (committed.error().code != ErrorCode::missing_resource) {
    return std::unexpected<Diagnostic>(committed.error());
  }

  return plan;
}

} // namespace cap::cli
