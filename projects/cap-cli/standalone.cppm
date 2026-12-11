module;
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

export module cap.cli.standalone;
import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;
import cap.core.stop_token;
import cap.manifest;
import cap.manifest.sources;
import cap.sources;
import cap.sources.coordinator;
import cap.workspace;
import cap.workspace.dependencies;
import cap.toolchain.host;
import cap.toolchain.capabilities;
import cap.toolchain.store;
import cap.build.actions;
import cap.build.modules;
import cap.build.native_binary;
import cap.build.scheduler;
import cap.compdb;
import cap.cli.build_options;
import cap.cli.toolchain_source;
import cap.cli.pipeline;
import cap.cli.workspace_targets;

export namespace cap::cli {
/// Owned result of a standalone or workspace build, or a non-executing help
/// request.
/// One built artifact with its install identity.
struct BuiltArtifact {
  /// std::string — Manifest-validated target name (the install name).
  std::string name;
  /// std::string — Absolute built output path.
  std::string path;
  /// bool — True for a static-library archive, false for a binary.
  bool library = false;
};
/// Standalone build result: installed-eligible artifacts, database and
/// help text.
struct StandaloneOutput {
  /// std::vector<std::string> — Absolute artifact paths in selection order.
  std::vector<std::string> artifacts;
  /// std::vector<BuiltArtifact> — Named artifacts in selection order
  /// (CONTRACTS.md "Frozen G4 slice — install command").
  std::vector<BuiltArtifact> built;
  /// std::string — Absolute published database path on success, otherwise
  /// empty.
  std::string compdb;
  /// std::string — Owned help text for a help request, otherwise empty.
  std::string help;
};
/// Build standalone or workspace targets, or return a structured diagnostic.
/// The caller-borrowed span and argument views need only remain valid for the
/// call.
/// @param[in] args std::span<const std::string_view> — Borrowed tokens after
/// `build`.
/// @return core::Result<StandaloneOutput> — Owned paths or help on success;
///         a core diagnostic on option, input, IO, tool or execution failure.
/// @throws std::bad_alloc If allocating an owned value fails.
/// @throws std::length_error If a constructed value exceeds its maximum size.
/// @throws std::exception If a dependency throws an untranslated exception.
core::Result<StandaloneOutput>
run_standalone(std::span<const std::string_view> args,
               const core::StopToken *stop = nullptr);

/// Result of `cap run`: one built binary executed to completion.
struct RunOutput {
  /// std::string — Absolute path of the artifact that ran.
  std::string artifact;
  /// int — Program exit code (negative = terminated by signal -signum).
  int exit_code;
  /// std::string — Captured program stdout.
  std::string stdout_text;
  /// std::string — Captured program stderr.
  std::string stderr_text;
};
/// Build, then run (`cap run`, cargo-UX): resolve and build exactly like
/// `cap build` — the tokens before `--` are build options — then execute the
/// single resulting binary with the tokens after `--` as its argv[1..]. The
/// program's environment is PATH + HOME (the cap-test runner convention);
/// its output is captured (not streamed) and its exit code is returned
/// verbatim (negative = signal). A build yielding no binary, only a static
/// library, or several binaries (select one with --bin) is a diagnostic.
/// @param[in] args std::span<const std::string_view> — Borrowed tokens after
///        `run`.
/// @param[in] stop const core::StopToken* — Optional process-lifetime
///        cancellation token for the build phase.
/// @return core::Result<RunOutput> — The executed program's result, or a
///         core diagnostic.
/// @throws std::bad_alloc If allocating an owned value fails.
/// @throws std::length_error If a constructed value exceeds its maximum size.
/// @throws std::exception If a dependency throws an untranslated exception.
core::Result<RunOutput>
run_command(std::span<const std::string_view> args,
            const core::StopToken *stop = nullptr);
} // namespace cap::cli

namespace cap::cli {
namespace {
namespace fs = std::filesystem;
/// Validated input paths for one selected binary or static library.
struct SelectedTarget {
  /// std::string — Validated manifest target name.
  std::string name;
  /// bool — True for a static library, false for a binary.
  bool library;
  /// std::vector<std::string> — Canonical source files in selection order.
  std::vector<std::string> sources;
  /// std::vector<std::string> — Canonical include directories in manifest
  /// order.
  std::vector<std::string> includes;
};
/// Workspace-local build inputs and precomputed link plan for one target.
struct Prepared {
  /// TargetId — Workspace target whose manifest owns this build input.
  TargetId id;
  /// SelectedTarget — Canonical sources and inherited include paths.
  SelectedTarget target;
  /// std::vector<std::string> — Manifest SDK names for this target.
  std::vector<std::string> sdk;
  /// build::LinkInputs — Preplanned requester-first binary link operands.
  build::LinkInputs links;
  /// std::set<std::size_t> — Transitive dependency archive member indices.
  std::set<std::size_t> archive_members;
  /// std::string — Validated C standard for this member.
  std::string c_standard;
  /// std::string — Validated C++ standard for this member.
  std::string cpp_standard;
  /// fs::path — Private output directory, assigned during output preparation.
  fs::path directory;
  /// std::string — Absolute archive or executable path, assigned before
  /// execution.
  std::string output;
};
/// Owned workspace and selected execution closure for one request.
struct BuildContext {
  /// workspace::Workspace — Loaded, validated workspace.
  workspace::Workspace loaded;
  /// bool — Whether the loaded manifest declares a workspace.
  bool is_workspace;
  /// std::vector<TargetId> — Requested roots in publication order.
  std::vector<TargetId> selected;
  /// workspace::DependencyPlan — Validated workspace dependency edges.
  workspace::DependencyPlan dependencies;
  /// std::vector<TargetId> — Targets to build in execution order.
  std::vector<TargetId> work_targets;
};
/// Validated target inputs and archive facts for one build.
struct PreparedInputs {
  /// std::vector<Prepared> — Targets in execution order.
  std::vector<Prepared> targets;
  /// std::map<std::size_t, build::ArchiveLinkFact> — Facts keyed by member.
  std::map<std::size_t, build::ArchiveLinkFact> facts;
};
/// Output paths, link operands and toolchain ready for execution.
struct ExecutionPlan {
  /// std::vector<Prepared> — Validated targets with planned link operands.
  std::vector<Prepared> targets;
  /// fs::path — Private invocation directory.
  fs::path invocation;
  /// std::vector<std::string> — Selected artifact paths in request order.
  std::vector<std::string> artifacts;
  /// std::vector<BuiltArtifact> — Named artifacts in selection order.
  std::vector<BuiltArtifact> built;
  /// toolchain::HostToolchain — Probed explicit tools.
  toolchain::HostToolchain host;
  /// std::string — Cross-compilation `--target=<triple>` flag injected into
  /// compile/link actions (empty for host builds and dedicated cross
  /// toolchains; cap build --platform).
  std::string cross_target;
  /// bool — Run the per-action P1689R5 module scan (false only for
  /// module-free builds on compilers without -fdeps-format support — the
  /// cross --platform clang-family path; the CLI enforces module-free).
  bool module_scan = true;
  /// fs::path — Action cache root (<build root>/.action-cache; created
  /// and canonical; CONTRACTS.md "Refinement — depfile prerequisites in
  /// the action key": the CLI enables the compile action cache here).
  fs::path cache_root;
};
/// Convert a workspace member index to its stable archive identity.
/// @param[in] index std::size_t — Index in the loaded workspace.
/// @return std::string — Owned decimal identity.
/// @throws std::bad_alloc If allocation fails.
/// @throws std::length_error If the identity exceeds its size limit.
std::string member_id(std::size_t index) { return std::to_string(index); }
/// Return an invalid-input diagnostic owning the supplied message.
/// @param[in] message std::string — Message moved into the diagnostic.
/// @return core::Diagnostic — Error-severity invalid-input diagnostic.
/// @throws std::bad_alloc If allocating a diagnostic field fails.
core::Diagnostic invalid(std::string message) {
  return {core::ErrorCode::invalid_input,
          core::Severity::error,
          std::move(message),
          {},
          {},
          {}};
}

/// Apply the CAP_TOOLCHAIN_<PLATFORM>_CC/_CXX/_AR cross toolchain
/// override (the platform name uppercased). Any member set requires all
/// three (absolute paths, like the flags); no member set leaves the
/// flags/config resolution standing.
/// @param[in] platform const std::string& — Lowercase platform name.
/// @param[in,out] options BuildOptions& — Tool paths replaced on success.
/// @return core::Status — Success, or an invalid_input diagnostic.
/// @throws std::bad_alloc If allocating the diagnostic fails.
core::Status apply_platform_toolchain_env(const std::string &platform,
                                          BuildOptions &options) {
  std::string prefix = "CAP_TOOLCHAIN_";
  for (char c : platform)
    prefix += (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
  prefix += "_";
  const char *cc = std::getenv((prefix + "CC").c_str());
  const char *cxx = std::getenv((prefix + "CXX").c_str());
  const char *ar = std::getenv((prefix + "AR").c_str());
  if (cc == nullptr && cxx == nullptr && ar == nullptr)
    return {};
  if (cc == nullptr || cxx == nullptr || ar == nullptr)
    return std::unexpected(invalid("incomplete " + prefix +
                                   "CC/CXX/AR override: set all three to "
                                   "absolute paths"));
  for (const char *tool : {cc, cxx, ar})
    if (!fs::path(tool).is_absolute())
      return std::unexpected(
          invalid(prefix + "tool paths must be absolute"));
  options.cc = cc;
  options.cxx = cxx;
  options.ar = ar;
  return {};
}
/// Return whether the canonical child path is inside or equal to root.
/// @param[in] root const fs::path& — Canonical root.
/// @param[in] child const fs::path& — Canonical candidate.
/// @return bool — True when root is a component prefix of child.
/// @throws std::exception If path iteration fails; no failure result.
bool inside(const fs::path &root, const fs::path &child) {
  auto a = root.begin(), b = child.begin();
  for (; a != root.end(); ++a, ++b)
    if (b == child.end() || *a != *b)
      return false;
  return true;
}
/// Resolve a package-relative path to a canonical contained directory or file.
/// Return invalid-input on an invalid, escaping, missing or wrong-type path.
/// @param[in] root const fs::path& — Canonical package root.
/// @param[in] relative const std::string& — Package-relative path.
/// @param[in] dir bool — Require a directory if true, regular file otherwise.
/// @return core::Result<std::string> — Owned canonical path or diagnostic.
/// @throws std::bad_alloc If constructing paths or diagnostics fails.
/// @throws std::filesystem::filesystem_error If path operations throw.
/// @throws std::length_error If constructing a string exceeds its limit.
core::Result<std::string> contained(const fs::path &root,
                                    const std::string &relative, bool dir) {
  fs::path p(relative);
  if (relative.empty() || p.is_absolute() ||
      relative.find('\0') != relative.npos)
    return std::unexpected(invalid("invalid package path: " + relative));
  for (const auto &part : p)
    if (part == "..")
      return std::unexpected(invalid("package path traversal: " + relative));
  std::error_code ec;
  auto resolved = fs::canonical(root / p, ec);
  if (ec || !inside(root, resolved) ||
      !(dir ? fs::is_directory(resolved, ec)
            : fs::is_regular_file(resolved, ec)) ||
      ec)
    return std::unexpected(invalid("invalid package path: " + relative));
  return resolved.string();
}
/// Verify that path names a regular output without following a final symlink.
/// Return invalid-input when metadata is unavailable or has another type.
/// @param[in] path const std::string& — Output path to inspect.
/// @return core::Status — Success for a regular file, diagnostic otherwise.
/// @throws std::bad_alloc If constructing a path or diagnostic fails.
/// @throws std::filesystem::filesystem_error If path construction throws.
core::Status regular(const std::string &path) {
  std::error_code ec;
  if (!fs::is_regular_file(fs::symlink_status(path, ec)) || ec)
    return std::unexpected(invalid("expected regular output: " + path));
  return {};
}
/// Load and select targets and their workspace dependency closure.
/// @param[in] options const BuildOptions& — Parsed non-help request.
/// @param[in] filesystem const core::IFileSystem& — Workspace read adapter.
/// @return core::Result<BuildContext> — Owned context or original diagnostic.
/// @throws std::bad_alloc If allocation fails.
/// @throws std::length_error If owned storage exceeds its maximum size.
/// @throws std::filesystem::filesystem_error If a path operation fails.
/// @throws std::exception If a dependency or adapter throws another exception.
core::Result<BuildContext>
resolve_context(const BuildOptions &options,
                const core::IFileSystem &filesystem) {
  fs::path start = fs::current_path();
  fs::path explicit_manifest;
  if (options.manifest_path) {
    fs::path given(*options.manifest_path);
    std::error_code ec;
    if (given.filename() != "cap.toml" || !fs::is_regular_file(given, ec) || ec)
      return std::unexpected(invalid("manifest must be an existing cap.toml"));
    explicit_manifest = fs::canonical(given);
    if (explicit_manifest.filename() != "cap.toml")
      return std::unexpected(invalid("manifest must resolve to cap.toml"));
    start = explicit_manifest.parent_path();
  }
  auto loaded = workspace::load_workspace(start.string(), filesystem);
  if (!loaded)
    return std::unexpected(loaded.error());
  const bool is_workspace = loaded->manifest.workspace.has_value();
  if (!is_workspace && options.workspace)
    return std::unexpected(invalid("workspaces are unsupported"));
  if (!explicit_manifest.empty() &&
      explicit_manifest != fs::path(loaded->root) / "cap.toml" &&
      std::none_of(
          loaded->members.begin(), loaded->members.end(),
          /// Matches a loaded member's canonical manifest.
          /// @param[in] m const workspace::PackageMember& — Candidate member.
          /// @return bool — Whether the explicit manifest identifies it.
          /// @throws std::filesystem::filesystem_error If path construction
          /// fails.
          [&explicit_manifest](const auto &m) {
            return explicit_manifest == fs::path(m.root) / "cap.toml";
          }))
    return std::unexpected(invalid("manifest does not identify package"));
  auto selected_packages = workspace::select_packages(
      *loaded,
      options.package ? std::optional<std::string_view>(*options.package)
                      : std::nullopt,
      options.workspace);
  if (!selected_packages)
    return std::unexpected(selected_packages.error());
  auto selected = select_build_targets(*loaded, options);
  if (!selected)
    return std::unexpected(selected.error());
  workspace::DependencyPlan dependencies;
  std::vector<TargetId> work_targets = *selected;
  if (is_workspace) {
    auto resolved = workspace::resolve_dependencies(*loaded, *selected_packages,
                                                    filesystem);
    if (!resolved)
      return std::unexpected(resolved.error());
    dependencies = std::move(*resolved);
    auto planned = plan_workspace_targets(*selected, dependencies);
    if (!planned)
      return std::unexpected(planned.error());
    work_targets = std::move(*planned);
  } else if (!loaded->members[selected->front().member]
                  .manifest.dependencies.empty()) {
    return std::unexpected(
        invalid("dependencies and SDK libraries are unsupported"));
  }
  return BuildContext{std::move(*loaded), is_workspace, std::move(*selected),
                      std::move(dependencies), std::move(work_targets)};
}
/// Resolve and validate the build root, creating the default directories.
/// @param[in] options const BuildOptions& — Parsed build options.
/// @param[in] loaded const workspace::Workspace& — Validated workspace.
/// @param[in] selected const std::vector<TargetId>& — Nonempty selected roots.
/// @param[in] is_workspace bool — Whether the workspace root owns outputs.
/// @return core::Result<fs::path> — Canonical root or invalid-input diagnostic.
/// @throws std::bad_alloc If allocation fails.
/// @throws std::length_error If owned storage exceeds its maximum size.
/// @throws std::filesystem::filesystem_error If a path operation fails.
core::Result<fs::path> resolve_build_root(const BuildOptions &options,
                                          const workspace::Workspace &loaded,
                                          const std::vector<TargetId> &selected,
                                          bool is_workspace) {
  fs::path root =
      options.build_root
          ? fs::path(*options.build_root)
          : fs::path(is_workspace
                         ? loaded.root
                         : loaded.members[selected.front().member].root) /
                ".cap" / "build";
  if (!options.build_root) {
    auto base =
        fs::path(is_workspace ? loaded.root
                              : loaded.members[selected.front().member].root);
    for (const auto *component : {".cap", "build"}) {
      auto next = base / component;
      fs::create_directory(next);
      base = fs::canonical(next);
      if (!inside(is_workspace
                      ? fs::path(loaded.root)
                      : fs::path(loaded.members[selected.front().member].root),
                  base))
        return std::unexpected(invalid("default build root escapes package"));
    }
    root = base;
  } else {
    root = fs::canonical(root);
    if (!fs::is_directory(root))
      return std::unexpected(invalid("build root is not a directory"));
  }
  if (root.string().find_first_of("\r\n") != std::string::npos)
    return std::unexpected(invalid("newline in build root"));
  return root;
}
/// Merge verified providers from the target's prepared archive closure.
/// @param[in] members const std::set<std::size_t>& — Dependency member indices.
/// @param[in] archives const std::map<std::size_t, build::ModuleMap>& —
/// Successfully built archives keyed by member index.
/// @return core::Result<build::ModuleMap> — Visible bindings or a diagnostic
/// for a missing archive or duplicate module name.
/// @throws std::bad_alloc If allocation fails.
/// @throws std::length_error If owned storage exceeds its maximum size.
core::Result<build::ModuleMap>
visible_modules(const std::set<std::size_t> &members,
                const std::map<std::size_t, build::ModuleMap> &archives) {
  build::ModuleMap visible;
  for (auto member : members) {
    auto archive = archives.find(member);
    if (archive == archives.end())
      return std::unexpected(invalid("dependency archive was not built"));
    for (const auto &[name, path] : archive->second)
      if (!visible.emplace(name, path).second)
        return std::unexpected(invalid("duplicate module provider: " + name));
  }
  return visible;
}
/// Execute prepared targets in order using the supplied process and file
/// adapters.
/// @param[in] prepared const std::vector<Prepared>& — Validated target inputs.
/// @param[in] is_workspace bool — Enable closure-scoped module bindings.
/// @param[in] host const toolchain::HostToolchain& — Probed explicit tools.
/// @param[in] cross_target const std::string& — Cross-compilation
///        `--target=<triple>` flag injected into every compile/link action
///        (empty for host builds and dedicated cross toolchains).
/// @param[in] module_scan bool — Run the per-action P1689R5 module scan
///        (false: no-scan mode for module-free builds on compilers without
///        -fdeps-format support).
/// @param[in] runner const core::IProcessRunner& — Process adapter.
/// @param[in] filesystem const core::IFileSystem& — Scan report reader and
/// atomic private mapper writer.
/// @param[in] cache_root const fs::path& — Action cache root
/// (<build root>/.action-cache; the compile action cache).
/// @return core::Result<std::vector<build::Action>> — Executed compile actions
/// or diagnostic.
/// @throws std::bad_alloc If allocation fails.
/// @throws std::length_error If owned storage exceeds its maximum size.
/// @throws std::filesystem::filesystem_error If a path operation fails.
/// @throws std::exception If a dependency or adapter throws another exception.
core::Result<std::vector<build::Action>>
execute_targets(const std::vector<Prepared> &prepared, bool is_workspace,
                const toolchain::HostToolchain &host,
                const std::string &cross_target, bool module_scan,
                const core::IProcessRunner &runner,
                const core::IFileSystem &filesystem,
                const fs::path &cache_root, const core::StopToken &stop,
                const core::IAsyncProcessRunner &async_runner) {
  const std::string cache = cache_root.string();
  // Parallel admission + cancellation (CONTRACTS.md "Frozen G4 slice —
  // parallel build and cancellation"): the schedule carries the borrowed
  // stop token; the native runners execute through the async runner view
  // so a stop terminates the in-flight process group.
  const std::size_t workers =
      std::max<std::size_t>(1, std::thread::hardware_concurrency());
  const build::ScheduleLimits limits{
      workers, 8ULL << 30, workers, std::max<std::size_t>(1, workers / 2),
      std::max<std::size_t>(1, workers / 2)};
  const build::NativeSchedule schedule{limits, &stop};
  std::vector<build::Action> actions;
  std::map<std::size_t, build::ModuleMap> archives;
  for (const auto &item : prepared) {
    std::optional<build::ModuleMap> modules;
    if (is_workspace) {
      auto visible = visible_modules(item.archive_members, archives);
      if (!visible)
        return std::unexpected(visible.error());
      modules = std::move(*visible);
    }
    const auto &directory = item.directory;
    std::vector<build::CompileRequest> compiles;
    for (std::size_t i = 0; i < item.target.sources.size(); ++i) {
      bool is_c = item.target.sources[i].ends_with(".c");
      compiles.push_back(
          {is_c ? host.tools.c_compiler : host.tools.cpp_compiler,
           directory.string(), item.target.sources[i],
           (directory / ("object-" + std::to_string(i) + ".o")).string(),
           is_c ? item.c_standard : item.cpp_standard, item.target.includes,
           !is_c, cross_target});
    }
    if (item.target.library) {
      auto result = build::run_native_archive(
          {directory.string(), host.tools.archiver, item.output,
           std::move(compiles), std::move(modules), module_scan},
          runner, filesystem, regular, &schedule, &cache, &async_runner);
      if (!result)
        return std::unexpected(result.error());
      actions.insert(actions.end(), result->compile_actions.begin(),
                     result->compile_actions.end());
      if (is_workspace)
        archives.emplace(item.id.member, std::move(result->provided_modules));
    } else {
      build::NativeBinaryRequest request{
          directory.string(), host.tools.cpp_compiler,
          item.output,        std::move(compiles),
          item.links,         std::move(modules),
          cross_target,       module_scan};
      auto result = build::run_native_binary(request, runner, filesystem,
                                             regular, &schedule, &cache,
                                             &async_runner);
      if (!result)
        return std::unexpected(result.error());
      actions.insert(actions.end(), result->compile_actions.begin(),
                     result->compile_actions.end());
    }
  }
  return actions;
}
/// Publish the exact executed compile actions after all targets succeed.
/// @param[in] actions const std::vector<build::Action>& — Executed actions.
/// @param[in] invocation const fs::path& — Private invocation directory.
/// @param[in] filesystem const core::IFileSystem& — Publication adapter.
/// @return core::Result<std::string> — Database path or serialization/IO
/// diagnostic.
/// @throws std::bad_alloc If allocation fails.
/// @throws std::length_error If owned storage exceeds its maximum size.
/// @throws std::filesystem::filesystem_error If a path operation fails.
/// @throws std::exception If a dependency or adapter throws another exception.
core::Result<std::string>
publish_database(const std::vector<build::Action> &actions,
                 const fs::path &invocation,
                 const core::IFileSystem &filesystem) {
  auto db = (invocation / "compile_commands.json").string();
  auto status = compdb::publish_json(db, actions, filesystem);
  if (!status)
    return std::unexpected(status.error());
  return db;
}
/// Validate selected target inputs and assemble archive facts.
/// @param[in] context_value const BuildContext& — Resolved workspace and
/// targets.
/// @param[in] filesystem const core::IFileSystem& — Source selection adapter.
/// @return core::Result<PreparedInputs> — Owned inputs or validation
/// diagnostic.
/// @throws std::bad_alloc If allocation fails.
/// @throws std::length_error If owned storage exceeds its maximum size.
/// @throws std::filesystem::filesystem_error If a path operation fails.
/// @throws std::exception If a dependency or adapter throws another exception.
core::Result<PreparedInputs>
prepare_inputs(const BuildContext &context_value,
               const core::IFileSystem &filesystem) {
  const auto &loaded = context_value.loaded;
  const auto &dependencies = context_value.dependencies;
  const auto &work_targets = context_value.work_targets;
  const bool is_workspace = context_value.is_workspace;

  std::vector<Prepared> prepared;
  std::set<std::string> owned_sources;
  std::map<std::size_t, build::ArchiveLinkFact> facts;
  for (auto id : work_targets) {
    const auto &member = loaded.members[id.member];
    const auto &model = member.manifest;
    const auto *binary = id.bin ? &model.bins[*id.bin] : nullptr;
    const auto *library =
        binary ? nullptr : (model.library ? &*model.library : nullptr);
    if (!binary && !library)
      return std::unexpected(invalid("selected library is missing"));
    if ((library && library->type != "static") ||
        (!is_workspace && binary && !binary->depends_on.empty()) ||
        (!is_workspace && binary && !binary->system_libraries.empty()) ||
        (!is_workspace && library && !library->system_libraries.empty()))
      return std::unexpected(invalid("dependencies, SDK libraries and "
                                     "non-static libraries are unsupported"));
    auto sources =
        binary ? manifest::select_sources(member.root, *binary, filesystem)
               : manifest::select_sources(member.root, *library, filesystem);
    if (!sources)
      return std::unexpected(sources.error());
    auto c = model.language.c.value_or("c23");
    auto cpp = model.language.cpp.value_or("c++26");
    if ((c != "c11" && c != "c17" && c != "c23") ||
        (cpp != "c++20" && cpp != "c++23" && cpp != "c++26"))
      return std::unexpected(invalid("unsupported language standard"));
    Prepared item{{id.member, id.bin},
                  {binary ? binary->name : library->name, !binary, {}, {}},
                  {},
                  {},
                  {},
                  std::move(c),
                  std::move(cpp),
                  {},
                  {}};
    for (const auto &source : *sources) {
      auto path = contained(member.root, source, false);
      if (!path)
        return std::unexpected(path.error());
      if (!owned_sources.insert(*path).second)
        return std::unexpected(invalid("duplicate canonical source: " + *path));
      item.target.sources.push_back(std::move(*path));
    }
    for (const auto &include :
         binary ? binary->include_dirs : library->public_include_dirs) {
      auto path = contained(member.root, include, true);
      if (!path)
        return std::unexpected(path.error());
      item.target.includes.push_back(std::move(*path));
    }
    const auto &sdk_names =
        binary ? binary->system_libraries : library->system_libraries;
    if (is_workspace) {
      std::vector<std::size_t> pending;
      if (id.bin)
        pending = dependencies.binary_edges[id.member][*id.bin];
      else
        pending = dependencies.edges[id.member];
      while (!pending.empty()) {
        auto dep = pending.back();
        pending.pop_back();
        if (!item.archive_members.insert(dep).second)
          continue;
        pending.insert(pending.end(), dependencies.edges[dep].begin(),
                       dependencies.edges[dep].end());
      }
      for (auto dep : item.archive_members) {
        const auto &dep_member = loaded.members[dep];
        if (!dep_member.manifest.library)
          return std::unexpected(invalid("dependency library is missing"));
        for (const auto &include :
             dep_member.manifest.library->public_include_dirs) {
          auto path = contained(dep_member.root, include, true);
          if (!path)
            return std::unexpected(path.error());
          item.target.includes.push_back(std::move(*path));
        }
      }
    }
    if (!binary) {
      build::ArchiveLinkFact fact{member_id(id.member), {}, {}, sdk_names};
      for (auto dep : dependencies.edges.empty()
                          ? std::vector<std::size_t>{}
                          : dependencies.edges[id.member])
        fact.direct_prerequisites.push_back(member_id(dep));
      facts.emplace(id.member, std::move(fact));
    }
    item.sdk = sdk_names;
    prepared.push_back(std::move(item));
  }
  return PreparedInputs{std::move(prepared), std::move(facts)};
}
/// Reserve output directories and resolve link operands before compilation.
/// @param[in] options_value const BuildOptions& — Parsed non-help request.
/// @param[in] context_value const BuildContext& — Resolved workspace and
/// targets.
/// @param[in] inputs PreparedInputs — Owned validated inputs to complete.
/// @param[in] runner const core::IProcessRunner& — Tool probe adapter.
/// @param[in] platform const std::string& — The --platform name this
///        invocation builds ("linux" = the host).
/// @param[in] platform_root_subdir bool — Place the invocation under
///        <build-root>/<platform> (explicit cross platforms and
///        multi-platform lists; a single linux build keeps the classic
///        <build-root> layout).
/// @return core::Result<ExecutionPlan> — Owned execution plan or diagnostic.
/// @throws std::bad_alloc If allocation fails.
/// @throws std::length_error If owned storage exceeds its maximum size.
/// @throws std::filesystem::filesystem_error If a path operation fails.
/// @throws std::exception If a dependency or adapter throws another exception.
core::Result<ExecutionPlan>
prepare_outputs(const BuildOptions &options_value,
                const BuildContext &context_value, PreparedInputs inputs,
                const core::IProcessRunner &runner,
                const std::string &platform, bool platform_root_subdir) {
  const auto &options = options_value;
  const auto &loaded = context_value.loaded;
  const auto &selected = context_value.selected;
  const auto &dependencies = context_value.dependencies;
  const bool is_workspace = context_value.is_workspace;
  auto &prepared = inputs.targets;
  auto &facts = inputs.facts;
  auto root = resolve_build_root(options, loaded, selected, is_workspace);
  if (!root)
    return std::unexpected(root.error());
  // Per-platform build root (<build-root>/<platform>) for explicit cross
  // platforms and multi-platform lists; a single linux build keeps the
  // classic layout.
  fs::path root_path = *root;
  if (platform_root_subdir) {
    root_path /= platform;
    std::error_code ec;
    fs::create_directories(root_path, ec);
    if (ec)
      return std::unexpected(invalid("cannot create platform build "
                                     "directory " +
                                     root_path.string() + ": " +
                                     ec.message()));
  }
  // --platform: cross compilation (cap build --platform). linux (the
  // default) probes the host toolchain exactly as before; any other
  // platform maps to its triple and probes a cross toolchain — a
  // clang-based driver gets an injected --target=<triple>, a dedicated
  // cross driver must report the platform's own triple.
  std::string cross_target;
  toolchain::HostToolchain host;
  if (platform != "linux") {
    auto spec = toolchain::platform_cross_target(platform);
    if (!spec)
      return std::unexpected(invalid(
          "unknown --platform: " + platform +
          " (valid: linux, windows, freebsd, macos, wasm)"));
    auto probe = toolchain::probe_cross_toolchain(
        {options.cc, options.cxx, options.ar}, runner, spec->triple);
    if (!probe)
      return std::unexpected(probe.error());
    host = std::move(probe->host);
    cross_target = std::move(probe->inject_target);
  } else {
    auto probed = toolchain::probe_host_toolchain(
        {options.cc, options.cxx, options.ar}, runner);
    if (!probed)
      return std::unexpected(probed.error());
    host = std::move(*probed);
  }
  // M3 pre-flight: the resolved C++ compiler must accept cap's module
  // and dependency flags BEFORE any build work (fail early with a
  // structured diagnostic instead of a raw mid-build compiler error).
  auto caps = toolchain::probe_build_capabilities(host.tools.cpp_compiler,
                                                  runner);
  if (!caps)
    return std::unexpected(caps.error());
  // The P1689R5 dependency scan is required for builds with C++ module
  // (.cppm) sources (module ordering); module-free builds run on any
  // compiler with cap's module mode — the cross --platform clang-family
  // toolchains lack -fdeps-format support and build in no-scan mode.
  bool has_modules = false;
  for (const auto &item : prepared)
    for (const auto &source : item.target.sources)
      if (source.ends_with(".cppm"))
        has_modules = true;
  auto required = toolchain::require_build_capabilities(
      *caps, host.tools.cpp_compiler, has_modules);
  if (!required)
    return std::unexpected(required.error());
  const bool module_scan = caps->deps_format;

  for (auto &[member_index, fact] : facts) {
    const auto &library = *loaded.members[member_index].manifest.library;
    auto resolved = toolchain::resolve_system_libraries(
        host, library.system_libraries, runner);
    if (!resolved)
      return std::unexpected(resolved.error());
    fact.system_libraries = std::move(*resolved);
  }
  // Output paths are deterministic within this invocation and feed the same
  // planner used by the native linker; no compiler starts before this phase
  // ends.
  std::string reserved = (root_path / "cap-XXXXXX").string();
  if (!::mkdtemp(reserved.data()))
    return std::unexpected(
        invalid("cannot create private invocation directory"));
  const auto invocation = fs::path(reserved);
  // Action cache root: <build root>/.action-cache (created, canonical;
  // wiped with the build root, survives across invocations within it).
  const fs::path cache_candidate = root_path / ".action-cache";
  std::error_code cache_ec;
  fs::create_directories(cache_candidate, cache_ec);
  if (cache_ec)
    return std::unexpected(
        invalid("cannot create the action cache directory"));
  auto canonical_cache = fs::canonical(cache_candidate, cache_ec);
  if (cache_ec)
    return std::unexpected(
        invalid("cannot canonicalize the action cache directory"));
  for (auto &item : prepared) {
    item.directory =
        !is_workspace && prepared.size() == 1
            ? invocation
            : invocation /
                  (is_workspace ? "member-" + std::to_string(item.id.member)
                                : std::string{}) /
                  ((item.target.library ? "lib." : "") + item.target.name);
    if (item.directory != invocation && !fs::create_directories(item.directory))
      return std::unexpected(invalid("cannot create target directory"));
    if (item.target.library) {
      item.output =
          (item.directory / ("lib" + item.target.name + ".a")).string();
      facts[item.id.member].output = item.output;
    } else {
      // Windows cross builds: the PE linker/driver appends `.exe` when
      // the output has no extension (cargo names target binaries that
      // way too), so the planned artifact carries the suffix up front.
      const std::string exe_suffix = platform == "windows" ? ".exe" : "";
      item.output = (item.directory / ("artifact" + exe_suffix)).string();
    }
  }
  std::vector<build::ArchiveLinkFact> archive_facts;
  for (const auto &[_, fact] : facts)
    archive_facts.push_back(fact);
  std::vector<std::string> artifacts;
  std::vector<BuiltArtifact> built;
  for (auto id : selected) {
    auto item_it = std::find_if(
        prepared.begin(), prepared.end(),
        /// Finds the prepared selected target.
        /// @param[in] p const Prepared& — Candidate execution target.
        /// @return bool — True when its identity matches the selected ID.
        /// @note Does not throw.
        [&id](const auto &p) { return p.id == id; });
    if (item_it == prepared.end())
      return std::unexpected(invalid("selected target was not prepared"));
    auto &item = *item_it;
    artifacts.push_back(item.output);
    built.push_back(BuiltArtifact{item.target.name, item.output,
                                  item.target.library});
    if (id.bin) {
      std::vector<std::string> direct;
      if (is_workspace)
        for (auto dep : dependencies.binary_edges[id.member][*id.bin])
          direct.push_back(member_id(dep));
      auto sdk = toolchain::resolve_system_libraries(host, item.sdk, runner);
      if (!sdk)
        return std::unexpected(sdk.error());
      auto links = build::plan_link_inputs(direct, archive_facts, *sdk);
      if (!links)
        return std::unexpected(links.error());
      item.links = std::move(*links);
    }
  }

  return ExecutionPlan{std::move(prepared), invocation, std::move(artifacts),
                       std::move(built), std::move(host),
                       std::move(cross_target), module_scan,
                       std::move(canonical_cache)};
}

/// Stages the workspace dependency pipeline (CONTRACTS.md "Standalone
/// refinement"): plans every declaring member through
/// cap.cli.pipeline, fetches the accumulated requests over the
/// CAS-backed coordinator (store root <workspace root>/.cap/store) and
/// writes the rendered lock atomically. Runs before any build work.
/// @param[in] context_value const BuildContext& — Resolved workspace.
/// @param[in] options const BuildOptions& — Parsed build options.
/// @param[in,out] filesystem core::IFileSystem& — Process filesystem.
/// @param[in] runner const core::IAsyncProcessRunner& — Process adapter
///        for the fetchers.
/// @return core::Result<void> — Success or the pipeline/fetch/store
///         diagnostic verbatim.
/// @throws std::bad_alloc If result storage fails.
/// @throws std::length_error If owned storage exceeds its maximum size.
/// @throws std::filesystem::filesystem_error If store creation fails.
core::Result<void> stage_dependencies(const BuildContext &context_value,
                                      const BuildOptions &options,
                                      core::IFileSystem &filesystem,
                                      const core::IAsyncProcessRunner &runner,
                                      const core::StopToken &stop) {
  // Survey the declared kinds to gate the optional flags.
  bool needs_git = false, needs_index = false, needs_curl = false;
  for (const auto &member : context_value.loaded.members)
    for (const auto &dep : member.manifest.dependencies) {
      if (dep.kind == cap::manifest::DependencyKind::Git)
        needs_git = true;
      else if (dep.kind == cap::manifest::DependencyKind::Registry) {
        needs_index = true;
        needs_curl = true;
      }
    }
  if (needs_index && !options.registry_index)
    return std::unexpected(
        invalid("--registry-index is required for registry dependencies"));
  if (needs_git && !options.git)
    return std::unexpected(invalid("--git is required for git dependencies"));
  if (needs_curl && !options.curl)
    return std::unexpected(
        invalid("--curl is required for registry dependencies"));

  std::vector<cap::cli::RegistryIndexRecord> index;
  if (needs_index) {
    auto loaded =
        cap::cli::load_registry_index(filesystem, *options.registry_index);
    if (!loaded)
      return std::unexpected(loaded.error());
    index = std::move(*loaded);
  }

  // Plan every declaring member (the projection is workspace-wide and
  // identical; the drift check runs with each plan).
  std::vector<cap::sources::FetchRequest> requests;
  std::string lock_toml;
  bool planned = false;
  for (const auto &member : context_value.loaded.members) {
    if (member.manifest.dependencies.empty())
      continue;
    auto plan = cap::cli::plan_dependency_pipeline(
        context_value.loaded, member.root, member.manifest.dependencies,
        index, filesystem);
    if (!plan)
      return std::unexpected(plan.error());
    for (auto &request : plan->requests)
      requests.push_back(std::move(request));
    lock_toml = std::move(plan->lock_toml);
    planned = true;
  }
  if (!planned) {
    // No declarations anywhere: still project + drift-check (the empty
    // mapping never uses the consumer root).
    if (context_value.loaded.members.empty())
      return {};
    auto plan = cap::cli::plan_dependency_pipeline(
        context_value.loaded, context_value.loaded.members.front().root, {},
        index, filesystem);
    if (!plan)
      return std::unexpected(plan.error());
    lock_toml = std::move(plan->lock_toml);
  }

  // Fetch the accumulated requests (CAS-cached registry artifacts).
  if (!requests.empty()) {
    cap::sources::PathSourceFetcher path_fetcher(filesystem,
                                                 context_value.loaded.root);
    std::optional<cap::sources::GitSourceFetcher> git_fetcher;
    std::optional<cap::sources::RegistrySourceFetcher> registry_fetcher;
    if (needs_git)
      git_fetcher.emplace(runner, filesystem, *options.git);
    if (needs_curl)
      registry_fetcher.emplace(runner, filesystem, *options.curl);
    const cap::sources::FetchDispatch dispatch{
        &path_fetcher,
        git_fetcher ? &*git_fetcher : nullptr,
        registry_fetcher ? &*registry_fetcher : nullptr};

    const std::string store_dir =
        context_value.loaded.root + "/.cap/store";
    std::filesystem::create_directories(store_dir);
    auto canonical_store = filesystem.canonicalize(store_dir);
    if (!canonical_store)
      return std::unexpected(canonical_store.error());

    // Drive the awaitable to completion — the documented non-coroutine
    // poll (CONTRACTS.md frozen G2 slice); the fetchers' internal
    // process timeouts bound the wait, with a generous CLI backstop. A
    // requested stop terminates the fetch process groups (G4 slice).
    auto awaitable = cap::sources::fetch_cached(*canonical_store, requests,
                                                dispatch, filesystem, stop);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::minutes(10);
    while (!awaitable.await_ready()) {
      if (std::chrono::steady_clock::now() > deadline)
        return std::unexpected(invalid("dependency fetch timed out"));
      std::this_thread::yield();
    }
    auto fetched = awaitable.await_resume();
    if (!fetched)
      return std::unexpected(fetched.error());
  }

  // Write the rendered lock atomically (idempotent when the drift
  // check passed).
  const auto *lock_bytes =
      reinterpret_cast<const std::byte *>(lock_toml.data());
  auto written = filesystem.write_atomic(
      context_value.loaded.root + "/cap.lock",
      std::span<const std::byte>(lock_bytes, lock_toml.size()));
  if (!written)
    return std::unexpected(written.error());
  return {};
}
} // namespace

core::Result<StandaloneOutput>
run_standalone(std::span<const std::string_view> args,
               const core::StopToken *stop) {
  // Cancellation (CONTRACTS.md "Frozen G4 slice — parallel build and
  // cancellation"): the caller's token when supplied, else a local
  // never-stop token.
  core::StopToken local_stop;
  const core::StopToken &stop_ref = stop != nullptr ? *stop : local_stop;
  auto options = parse_build_options(args);
  if (!options)
    return std::unexpected(options.error());
  if (options->help)
    return StandaloneOutput{{}, {}, "", std::string(build_help())};
  try {
    core::LocalFileSystem filesystem;
    core::LocalProcessRunner runner;
    auto context = resolve_context(*options, filesystem);
    if (!context)
      return std::unexpected(context.error());
    // cargo-UX #3 + M1 selection: resolve the toolchain from flags, the
    // project's committed pin (managed store) or .cap/config.local.toml;
    // a build requires all three tools. This is the BASE toolchain; each
    // --platform may override it with the CAP_TOOLCHAIN_<PLATFORM>_*
    // trio (see apply_platform_toolchain_env).
    cap::toolchain::LocalStoreIo store_io;
    auto toolchain = resolve_project_toolchain(context->loaded.root,
                                               options->cc, options->cxx,
                                               options->ar, filesystem,
                                               store_io, runner);
    if (!toolchain)
      return std::unexpected(toolchain.error());
    if (!toolchain->cc)
      return std::unexpected(toolchain_not_configured("cc"));
    if (!toolchain->cxx)
      return std::unexpected(toolchain_not_configured("cxx"));
    if (!toolchain->ar)
      return std::unexpected(toolchain_not_configured("ar"));
    options->cc = *toolchain->cc;
    options->cxx = *toolchain->cxx;
    options->ar = *toolchain->ar;
    if (context->is_workspace) {
      // The dependency pipeline stage (CONTRACTS.md "Standalone
      // refinement"): plan, fetch and lock before any build work
      // (platform-independent; runs once).
      auto staged =
          stage_dependencies(*context, *options, filesystem, runner, stop_ref);
      if (!staged)
        return std::unexpected(staged.error());
    }
    // cap build --platform: a comma-separated list (default: the host).
    // The pipeline runs once per platform with a per-platform build root
    // (<build-root>/<platform>, except a single linux build keeps the
    // classic layout) and per-platform artifact names (artifact.exe for
    // windows). The first platform's compdb is the reported database;
    // every platform's compdb lives in its invocation directory.
    std::vector<std::string> platforms =
        options->platforms.empty()
            ? std::vector<std::string>{"linux"}
            : options->platforms;
    StandaloneOutput out{{}, {}, "", ""};
    for (const auto &platform : platforms) {
      BuildOptions platform_options = *options;
      if (auto applied =
              apply_platform_toolchain_env(platform, platform_options);
          !applied)
        return std::unexpected(applied.error());
      const bool platform_root =
          !(platforms.size() == 1 && platform == "linux");
      auto inputs = prepare_inputs(*context, filesystem);
      if (!inputs)
        return std::unexpected(inputs.error());
      auto plan = prepare_outputs(platform_options, *context,
                                  std::move(*inputs), runner, platform,
                                  platform_root);
      if (!plan)
        return std::unexpected(plan.error());
      auto actions = execute_targets(plan->targets, context->is_workspace,
                                     plan->host, plan->cross_target,
                                     plan->module_scan, runner, filesystem,
                                     plan->cache_root, stop_ref, runner);
      if (!actions)
        return std::unexpected(actions.error());
      auto db = publish_database(*actions, plan->invocation, filesystem);
      if (!db)
        return std::unexpected(db.error());
      out.artifacts.insert(
          out.artifacts.end(),
          std::make_move_iterator(plan->artifacts.begin()),
          std::make_move_iterator(plan->artifacts.end()));
      out.built.insert(
          out.built.end(),
          std::make_move_iterator(plan->built.begin()),
          std::make_move_iterator(plan->built.end()));
      if (out.compdb.empty())
        out.compdb = std::move(*db);
    }
    return out;
  } catch (const fs::filesystem_error &error) {
    return std::unexpected(invalid(error.what()));
  }
}

core::Result<RunOutput> run_command(std::span<const std::string_view> args,
                                    const core::StopToken *stop) {
  // Split at the first "--": build options before, program argv after.
  std::size_t sep = args.size();
  for (std::size_t i = 0; i < args.size(); ++i)
    if (args[i] == "--") {
      sep = i;
      break;
    }
  // cap run executes the built binary on the host: a cross-built binary
  // cannot run here — reject early with a clear diagnostic instead of an
  // exec failure (cross targets are built with cap build).
  for (std::size_t i = 0; i < sep; ++i)
    if (args[i] == "--platform" && i + 1 < sep && args[i + 1] != "linux")
      return std::unexpected(invalid(
          "cap run executes the built binary on the host; --platform " +
          std::string(args[i + 1]) +
          " binaries cannot run here — build them with cap build"));
  auto built = run_standalone(args.subspan(0, sep), stop);
  if (!built)
    return std::unexpected(built.error());
  const BuiltArtifact *binary = nullptr;
  std::string names;
  std::size_t binaries = 0;
  for (const auto &artifact : built->built)
    if (!artifact.library) {
      ++binaries;
      if (!names.empty())
        names += ", ";
      names += artifact.name;
      binary = &artifact;
    }
  if (binaries == 0)
    return std::unexpected(invalid(
        built->built.empty()
            ? "the build produced no artifacts; cap run needs a binary "
              "([[bin]]) target"
            : "the build produced only a static library; cap run needs a "
              "binary ([[bin]]) target"));
  if (binaries > 1)
    return std::unexpected(invalid("multiple binary targets were built (" +
                                   names +
                                   "); pass --bin NAME to select one"));
  core::ProcessSpec spec;
  spec.argv.emplace_back(binary->path);
  // Program argv starts AFTER the "--" separator (sep+1; no separator ->
  // sep == args.size(), the loop body never runs).
  for (std::size_t i = sep + 1; i < args.size(); ++i)
    spec.argv.emplace_back(args[i]);
  // The program sees PATH + HOME — the cap-test runner's env convention.
  spec.env_allowlist = {"PATH", "HOME"};
  core::LocalProcessRunner runner;
  auto ran = runner.run(spec);
  if (!ran)
    return std::unexpected(ran.error());
  return RunOutput{binary->path, ran->exit_code,
                   std::move(ran->stdout_text), std::move(ran->stderr_text)};
}
} // namespace cap::cli
