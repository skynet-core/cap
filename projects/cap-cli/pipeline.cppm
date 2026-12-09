// cap-cli pipeline: dependency pipeline stage (G3).
// Normative contract: projects/cap-cli/CONTRACTS.md ("Frozen G3 slice —
// dependency pipeline", 2026-12-08; refined once before code: the fetch
// stage is the already-frozen awaitable fetch_cached, so the synchronous
// half is a plan function). Wires the frozen G2/G3 machinery into the
// build flow: map manifest dependencies -> resolve -> index digests ->
// lock projection (+ pre-fetch drift check). The fetch stage is
// cap.sources.coordinator::fetch_cached over the plan's requests.
module;

#include <boost/json.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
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
  /// One fetch request per fetched resolved dependency in resolution
  /// order (registry pins carry the index digest; Workspace-kind
  /// resolved dependencies produce no request — in-tree members are
  /// covered by the workspace build flow) plus the rendered lock text.
  std::vector<cap::sources::FetchRequest> requests;
  /// Rendered canonical ADR-0020 v1 lock text (workspace members only;
  /// external sources never enter the v1 lock).
  std::string lock_toml;
};

/// Loads and strictly validates the frozen v1 registry index (the JSON
/// format frozen in CONTRACTS.md "Standalone refinement"): an object
/// with exactly `index-version` (integer 1) and `records` (an array of
/// objects with exactly `name`, `version`, `digest` (64 lowercase hex
/// digits) and `base_url`, all strings). Unknown keys, a wrong version,
/// malformed JSON, non-string fields and malformed digests are
/// invalid_input; read errors propagate. The version text is not parsed
/// here (the pipeline parses it per record).
/// @param[in] fs Injected filesystem adapter; borrowed for the call.
/// @param[in] path Index file path; borrowed for the call.
/// @return Result<std::vector<RegistryIndexRecord>> The validated
///         records in file order, or the documented diagnostics.
/// @throws std::bad_alloc, std::length_error While building the result.
Result<std::vector<RegistryIndexRecord>> load_registry_index(
    const cap::core::IFileSystem &fs, const std::string &path);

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

Result<std::vector<RegistryIndexRecord>> load_registry_index(
    const cap::core::IFileSystem &fs, const std::string &path) {
  auto text = fs.read(path);
  if (!text)
    return std::unexpected<Diagnostic>(text.error());

  boost::json::value root;
  try {
    root = boost::json::parse(
        std::string_view(reinterpret_cast<const char *>(text->data()),
                         text->size()));
  } catch (const boost::system::system_error &) {
    return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
        ErrorCode::invalid_input,
        "registry index is not valid JSON",
        "fix the registry index file (frozen v1 JSON format)");
  }
  if (!root.is_object())
    return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
        ErrorCode::invalid_input, "registry index root must be an object",
        "fix the registry index file (frozen v1 JSON format)");

  // Exactly the two frozen top-level keys.
  const boost::json::value *version_field = nullptr;
  const boost::json::value *records_field = nullptr;
  for (auto &&[key, value] : root.as_object()) {
    if (key == "index-version")
      version_field = &value;
    else if (key == "records")
      records_field = &value;
    else
      return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
          ErrorCode::invalid_input,
          "unknown registry index key: " + std::string(key),
          "the frozen v1 index declares index-version and records");
  }
  if (version_field == nullptr || records_field == nullptr)
    return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
        ErrorCode::invalid_input,
        "registry index must declare index-version and records",
        "fix the registry index file (frozen v1 JSON format)");
  if (!version_field->is_int64() || version_field->as_int64() != 1)
    return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
        ErrorCode::invalid_input, "unsupported registry index version",
        "the frozen v1 index declares index-version = 1");
  if (!records_field->is_array())
    return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
        ErrorCode::invalid_input, "registry index records must be an array",
        "fix the registry index records array");

  std::vector<RegistryIndexRecord> records;
  for (const auto &entry : records_field->as_array()) {
    if (!entry.is_object())
      return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
          ErrorCode::invalid_input,
          "registry index record must be an object",
          "each record declares name, version, digest and base_url");
    std::optional<std::string> name, version, digest, base_url;
    for (auto &&[key, value] : entry.as_object()) {
      if (!value.is_string())
        return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
            ErrorCode::invalid_input,
            "registry index record field must be a string: " +
                std::string(key),
            "each record field is a string");
      const std::string field(value.as_string());
      if (key == "name")
        name = field;
      else if (key == "version")
        version = field;
      else if (key == "digest")
        digest = field;
      else if (key == "base_url")
        base_url = field;
      else
        return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
            ErrorCode::invalid_input,
            "unknown registry index record key: " + std::string(key),
            "each record declares name, version, digest and base_url");
    }
    if (!name || !version || !digest || !base_url)
      return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
          ErrorCode::invalid_input,
          "registry index record must declare name, version, digest and "
          "base_url",
          "fix the registry index record");
    // The digest: exactly 64 lowercase hex digits.
    cap::core::Digest parsed;
    if (digest->size() != 2 * cap::core::Digest::size)
      return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
          ErrorCode::invalid_input,
          "registry index digest must be 64 hex digits",
          "declare the full lowercase SHA-256 hex digest");
    for (std::size_t i = 0; i < digest->size(); ++i) {
      const char c = (*digest)[i];
      unsigned digit;
      if (c >= '0' && c <= '9')
        digit = static_cast<unsigned>(c - '0');
      else if (c >= 'a' && c <= 'f')
        digit = static_cast<unsigned>(c - 'a') + 10u;
      else
        return detail::pipeline_error<std::vector<RegistryIndexRecord>>(
            ErrorCode::invalid_input,
            "registry index digest must be lowercase hex",
            "declare the full lowercase SHA-256 hex digest");
      if (i % 2 == 0)
        parsed.bytes[i / 2] =
            static_cast<std::uint8_t>(digit << 4);
      else
        parsed.bytes[i / 2] |= static_cast<std::uint8_t>(digit);
    }
    records.push_back(RegistryIndexRecord{std::move(*name),
                                          std::move(*version), parsed,
                                          std::move(*base_url)});
  }
  return records;
}

} // namespace cap::cli
