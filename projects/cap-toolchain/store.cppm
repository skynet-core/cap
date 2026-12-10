// cap-toolchain store: the immutable content-addressed toolchain store
// (T01 "M0 store", ADR-0028 §4). Verified bundles install to
// `<store_root>/<64-hex-digest>/`; installs are atomic (stage under the
// store root, validate, rename), de-duplicated by digest, and there is no
// PATH fallback — a toolchain is used only when it is verified in the
// store. Extraction runs `zstd -d` + `tar -xf` through the injected process
// runner (direct argv, empty environment, bounded); every extracted entry
// is validated (no symlinks anywhere; the exact frozen layout; component
// digests match the bundle manifest) before the atomic commit.
//
// Directory-level operations (staging rename, tree removal, typed listing)
// are not part of core::IFileSystem, so the store defines its own narrow
// seam (IStoreIo) — injected for the same DIP reason host.cppm injects the
// process runner; tests substitute a fake to exercise failure paths
// (interrupted install leaves no partial state).
module;

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.toolchain.store;

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.core.process;
import cap.toolchain.bundle;
import cap.toolchain.catalog;

export namespace cap::toolchain {

/// One typed directory entry from a store listing.
struct StoreEntry {
  /// Full path of the entry.
  std::string path;
  bool is_dir = false;
  bool is_symlink = false;
  bool is_regular = false;
  /// True for regular files with at least one execute permission bit.
  bool executable = false;
};

/// Narrow directory-level IO seam for the store (IFileSystem covers bytes;
/// this covers directories, renames and typed listings).
class IStoreIo {
public:
  virtual ~IStoreIo() = default;

  /// Create `path` and missing parents.
  virtual core::Status
  create_directories(const std::string &path) const = 0;

  /// Atomically rename `from` to `to` (same filesystem).
  virtual core::Status
  rename(const std::string &from, const std::string &to) const = 0;

  /// Remove a file or directory tree (never follows symlinks).
  virtual core::Status remove_tree(const std::string &path) const = 0;

  /// Create a uniquely-named temporary directory under `parent` with the
  /// given prefix; the result path is written to `out`.
  virtual core::Status
  create_temp_dir(const std::string &parent, const std::string &prefix,
                  std::string &out) const = 0;

  /// True when `path` exists (any type).
  virtual bool exists(const std::string &path) const = 0;

  /// Recursively list a directory tree with entry types (deterministic
  /// path order; symlinks are entries, never recursed into).
  virtual core::Result<std::vector<StoreEntry>>
  list_tree(const std::string &root) const = 0;
};

/// Local-filesystem IStoreIo (std::filesystem-backed).
class LocalStoreIo final : public IStoreIo {
public:
  core::Status
  create_directories(const std::string &path) const override;
  core::Status rename(const std::string &from,
                      const std::string &to) const override;
  core::Status remove_tree(const std::string &path) const override;
  core::Status
  create_temp_dir(const std::string &parent, const std::string &prefix,
                  std::string &out) const override;
  bool exists(const std::string &path) const override;
  core::Result<std::vector<StoreEntry>>
  list_tree(const std::string &root) const override;
};

/// An installed, verified toolchain.
struct InstalledToolchain {
  /// 64-char lowercase hex bundle archive digest.
  std::string digest;
  /// Canonical store path `<store_root>/<digest>`.
  std::string root;
};

/// A toolchain selected from the store by identity (M1 selection).
struct SelectedToolchain {
  /// Store directory name (64-char lowercase hex digest).
  std::string digest;
  /// Canonical store path `<store_root>/<digest>`.
  std::string root;
  /// Absolute tool paths under `<root>/bin`.
  std::string cc, cxx, ar;
};

/// Select the installed toolchain matching an identity.
///
/// Scans the store root's top-level digest directories (skipping
/// `.staging-*`), reads and parses each `manifest.toml`, and matches
/// `(family, version, target)`. Unreadable or malformed manifests are
/// skipped (they cannot match; a corrupt store entry is surfaced by
/// install/list, not here). Zero matches: `missing_resource` with install
/// guidance. Multiple matches: `invalid_input` (ambiguous — the store is
/// content-addressed; identical identities over different bytes mean a
/// confused store). One match: its `bin/{cc,cxx,ar}` must exist
/// (`integrity_failure` otherwise).
/// @param[in] store_root const std::string& — Absolute store root.
/// @param[in] family, version, target std::string_view — Identity to match.
/// @param[in] filesystem const core::IFileSystem& — Byte IO seam.
/// @param[in] io const IStoreIo& — Directory seam.
/// @return core::Result<SelectedToolchain> — The selection or diagnostic.
/// @throws std::bad_alloc If selection storage cannot allocate.
core::Result<SelectedToolchain> select_installed_toolchain(
    const std::string &store_root, std::string_view family,
    std::string_view version, std::string_view target,
    const core::IFileSystem &filesystem, const IStoreIo &io);

/// Select the DEFAULT installed toolchain for a family + target: the
/// highest-version entry matching (family, target) — no pinned version
/// (compare_toolchain_versions picks the winner). Used to resolve the
/// platform default when no pin, user default or config selects an
/// identity. The scan and the integrity rules match
/// select_installed_toolchain; multiple entries sharing the highest
/// version are ambiguous (a confused store).
/// @param[in] store_root const std::string& — Absolute store root.
/// @param[in] family, target std::string_view — Identity to match.
/// @param[in] filesystem const core::IFileSystem& — Byte IO seam.
/// @param[in] io const IStoreIo& — Directory seam.
/// @return core::Result<SelectedToolchain> — The selection or diagnostic.
/// @throws std::bad_alloc If selection storage cannot allocate.
core::Result<SelectedToolchain> select_installed_default(
    const std::string &store_root, std::string_view family,
    std::string_view target, const core::IFileSystem &filesystem,
    const IStoreIo &io);

/// Install a digest-verified bundle archive into the store.
///
/// Steps (T01 verification order, install side): verify the archive SHA-256
/// against `expected_digest` → de-duplicate (an existing `<digest>/` with a
/// parseable manifest is reused) → stage under the store root → extract via
/// the runner (`zstd -d`, `tar -xf`, absolute tool paths, empty environment,
/// bounded) → validate every entry (no symlinks anywhere; top level exactly
/// {manifest.toml, bin, lib, include}; `bin/` exactly {cc, cxx, ar}
/// regular+executable; `lib/`/`include/` unrestricted runtime/header
/// content) → verify component digests against the parsed manifest → atomic
/// rename to `<digest>/`. Any failure cleans the staging directory and
/// leaves no partial state.
/// @param[in] store_root const std::string& — Absolute store root (created
///        if missing).
/// @param[in] archive std::span<const std::byte> — Exact bundle bytes.
/// @param[in] expected_digest std::string_view — 64-char lowercase hex
///        sha256 the catalog signed for the archive.
/// @param[in] tar_tool const std::string& — Absolute tar executable path
///        (the runner environment is empty; bare names cannot resolve).
/// @param[in] zstd_tool const std::string& — Absolute zstd executable path.
/// @param[in] filesystem const core::IFileSystem& — Byte IO seam.
/// @param[in] runner const core::IProcessRunner& — Extraction seam.
/// @param[in] io const IStoreIo& — Directory seam.
/// @return core::Result<InstalledToolchain> — The install, or a diagnostic
///         (integrity_failure on digest/layout/component mismatch,
///         transient_io on extraction/IO failure, invalid_input on grammar
///         violations, missing_resource on an unusable store root).
/// @throws std::bad_alloc If storage cannot allocate.
core::Result<InstalledToolchain> install_verified_bundle(
    const std::string &store_root, std::span<const std::byte> archive,
    std::string_view expected_digest, const std::string &tar_tool,
    const std::string &zstd_tool, const core::IFileSystem &filesystem,
    const core::IProcessRunner &runner, const IStoreIo &io);

/// Remove an installed toolchain by digest.
/// @param[in] store_root const std::string& — Absolute store root.
/// @param[in] digest std::string_view — 64-char lowercase hex digest.
/// @param[in] io const IStoreIo& — Directory seam.
/// @return core::Status — Success, or missing_resource/invalid_input.
/// @throws std::bad_alloc If storage cannot allocate.
core::Status uninstall_toolchain(const std::string &store_root,
                                 std::string_view digest,
                                 const IStoreIo &io);

} // namespace cap::toolchain

namespace cap::toolchain {
namespace {

/// Per-step extraction timeout: a real compiler bundle is large, but every
/// step stays bounded (T01 "bounded invocations").
constexpr std::chrono::milliseconds k_extract_timeout{600000};

/// Builds an invalid-input diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity invalid_input diagnostic.
core::Diagnostic store_invalid(std::string message) {
  return {core::ErrorCode::invalid_input, core::Severity::error,
          std::move(message), {}, {}, {}};
}

/// Builds an integrity-failure diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity integrity_failure diagnostic.
core::Diagnostic store_integrity(std::string message) {
  return {core::ErrorCode::integrity_failure, core::Severity::error,
          std::move(message), {}, {}, {}};
}

/// Builds a transient-io diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity transient_io diagnostic.
core::Diagnostic store_transient(std::string message) {
  return {core::ErrorCode::transient_io, core::Severity::error,
          std::move(message), {}, {}, {}};
}

/// 64-char lowercase hex of a digest.
/// @param[in] digest const core::Digest& — Digest.
/// @return std::string — Owned hex text.
std::string store_hex(const core::Digest &digest) {
  static const char k_hex[] = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (std::uint8_t byte : digest.bytes) {
    out.push_back(k_hex[byte >> 4]);
    out.push_back(k_hex[byte & 0x0F]);
  }
  return out;
}

/// 64-char lowercase hex grammar.
/// @param[in] s std::string_view — Candidate.
/// @return bool — True when well-formed.
bool store_is_hex64(std::string_view s) {
  if (s.size() != 64)
    return false;
  for (const char c : s)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
  return true;
}

/// Syntactic store-root validation: absolute, NUL-free, no trailing slash.
/// @param[in] root const std::string& — Candidate.
/// @return core::Result<std::string> — The root or an invalid_input
///         diagnostic.
core::Result<std::string> store_validate_root(const std::string &root) {
  if (root.empty() || root.front() != '/' ||
      root.find('\0') != std::string::npos)
    return std::unexpected(
        store_invalid("store root must be an absolute path"));
  std::string trimmed = root;
  while (trimmed.size() > 1 && trimmed.back() == '/')
    trimmed.pop_back();
  return trimmed;
}

/// Map an errno-style failure to a transient_io diagnostic.
/// @param[in] what const std::string& — Operation description.
/// @param[in] ec const std::error_code& — Failure.
/// @param[in] path const std::string& — Path context.
/// @return core::Diagnostic — The diagnostic.
core::Diagnostic store_fs_error(const std::string &what,
                                const std::error_code &ec,
                                const std::string &path) {
  return store_transient(what + ": " + path + ": " + ec.message());
}

} // namespace

// ---------------------------------------------------------------------------
// LocalStoreIo
// ---------------------------------------------------------------------------

core::Status LocalStoreIo::create_directories(const std::string &path) const {
  std::error_code ec;
  std::filesystem::create_directories(path, ec);
  if (ec)
    return std::unexpected(
        store_fs_error("create_directories", ec, path));
  return {};
}

core::Status LocalStoreIo::rename(const std::string &from,
                                  const std::string &to) const {
  std::error_code ec;
  std::filesystem::rename(from, to, ec);
  if (ec)
    return std::unexpected(store_fs_error("rename " + from + " -> " + to, ec,
                                          from));
  return {};
}

core::Status LocalStoreIo::remove_tree(const std::string &path) const {
  std::error_code ec;
  std::filesystem::remove_all(path, ec);
  if (ec)
    return std::unexpected(store_fs_error("remove_tree", ec, path));
  return {};
}

core::Status LocalStoreIo::create_temp_dir(const std::string &parent,
                                           const std::string &prefix,
                                           std::string &out) const {
  // Thread-local entropy: no shared mutable state across instances.
  static thread_local std::mt19937_64 rng{std::random_device{}()};
  std::uniform_int_distribution<std::uint64_t> dist;
  for (int attempt = 0; attempt < 64; ++attempt) {
    char suffix[17];
    std::snprintf(suffix, sizeof(suffix), "%016llx",
                  static_cast<unsigned long long>(dist(rng)));
    const std::string candidate = parent + "/" + prefix + suffix;
    std::error_code ec;
    if (std::filesystem::create_directory(candidate, ec)) {
      out = candidate;
      return {};
    }
    if (!ec || ec == std::errc::file_exists)
      continue; // collision: retry
    return std::unexpected(store_fs_error("create_temp_dir", ec, candidate));
  }
  return std::unexpected(
      store_transient("create_temp_dir: could not allocate a unique name"));
}

bool LocalStoreIo::exists(const std::string &path) const {
  std::error_code ec;
  return std::filesystem::exists(path, ec) && !ec;
}

core::Result<std::vector<StoreEntry>>
LocalStoreIo::list_tree(const std::string &root) const {
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec) || ec)
    return std::unexpected(store_fs_error("list_tree root", ec, root));
  std::vector<StoreEntry> out;
  for (std::filesystem::recursive_directory_iterator it(root, ec), end;
       it != end; it.increment(ec)) {
    if (ec)
      return std::unexpected(store_fs_error("list_tree iterate", ec, root));
    const std::filesystem::path &p = it->path();
    const std::filesystem::file_status status =
        std::filesystem::symlink_status(p, ec);
    if (ec)
      return std::unexpected(
          store_fs_error("list_tree status", ec, p.string()));
    StoreEntry entry;
    entry.path = p.string();
    entry.is_symlink = std::filesystem::is_symlink(status);
    entry.is_dir = std::filesystem::is_directory(status);
    entry.is_regular = std::filesystem::is_regular_file(status);
    entry.executable =
        entry.is_regular &&
        (status.permissions() &
         std::filesystem::perms::owner_exec) !=
            std::filesystem::perms::none;
    out.push_back(std::move(entry));
  }
  std::sort(out.begin(), out.end(),
            [](const StoreEntry &a, const StoreEntry &b) {
              return a.path < b.path;
            });
  return out;
}

namespace {

/// Run one bounded extraction step (direct argv, empty environment).
/// @param[in] runner const core::IProcessRunner& — Process seam.
/// @param[in] argv const std::vector<std::string>& — Direct argv.
/// @param[in] what const std::string& — Step description for diagnostics.
/// @return core::Status — Success or transient_io.
core::Status store_run_step(const core::IProcessRunner &runner,
                            const std::vector<std::string> &argv,
                            const std::string &what) {
  core::ProcessSpec spec;
  spec.argv = argv;
  spec.env_allowlist = {};
  spec.timeout = k_extract_timeout;
  auto result = runner.run(spec);
  if (!result)
    return std::unexpected(result.error());
  if (result->exit_code != 0)
    return std::unexpected(store_transient(
        what + " failed (exit " + std::to_string(result->exit_code) + "): " +
        result->stderr_text));
  return {};
}

/// Validate the extracted tree against the frozen bundle layout (T01,
/// amended for real toolchains during M0 completion): the TOP LEVEL is
/// exactly {manifest.toml, bin, lib, include}; `bin/` contains exactly
/// {cc, cxx, ar} (regular, executable); `lib/` and `include/` carry
/// unrestricted runtime/header content; NO symlinks anywhere.
/// @param[in] entries const std::vector<StoreEntry>& — Typed listing of the
///        staging root.
/// @param[in] staging const std::string& — Staging root path.
/// @return core::Status — Success or an integrity_failure diagnostic.
core::Status store_validate_layout(const std::vector<StoreEntry> &entries,
                                   const std::string &staging) {
  const std::string prefix = staging + "/";
  for (const auto &entry : entries) {
    if (entry.is_symlink)
      return std::unexpected(store_integrity(
          "bundle contains a symlink: " + entry.path));
    if (!entry.path.starts_with(prefix))
      return std::unexpected(store_integrity(
          "bundle entry escapes the root: " + entry.path));
    const std::string rel = entry.path.substr(prefix.size());
    if (rel == "manifest.toml") {
      if (!entry.is_regular)
        return std::unexpected(store_integrity(
            "manifest.toml is not a regular file"));
      continue;
    }
    if (rel == "bin" || rel == "lib" || rel == "include") {
      if (!entry.is_dir)
        return std::unexpected(store_integrity(
            "bundle entry is not a directory: " + entry.path));
      continue;
    }
    if (rel.starts_with("bin/")) {
      const std::string tool = rel.substr(4);
      if ((tool != "cc" && tool != "cxx" && tool != "ar") ||
          !entry.is_regular || !entry.executable)
        return std::unexpected(store_integrity(
            "unexpected bundle entry: " + entry.path));
      continue;
    }
    if (rel.starts_with("lib/") || rel.starts_with("include/"))
      continue; // unrestricted runtime/header content
    return std::unexpected(store_integrity(
        "unexpected bundle entry: " + entry.path));
  }
  // Required structure: the four top-level entries must all be present.
  const auto find_top = [&](const std::string &name) {
    for (const auto &entry : entries)
      if (entry.path == prefix + name)
        return true;
    return false;
  };
  for (const char *required : {"manifest.toml", "bin", "lib", "include"})
    if (!find_top(required))
      return std::unexpected(store_integrity(
          std::string("bundle is missing ") + required));
  for (const char *tool : {"cc", "cxx", "ar"})
    if (!find_top(std::string("bin/") + tool))
      return std::unexpected(store_integrity(
          std::string("bundle is missing bin/") + tool));
  return {};
}

} // namespace

core::Result<InstalledToolchain> install_verified_bundle(
    const std::string &store_root_in, std::span<const std::byte> archive,
    std::string_view expected_digest, const std::string &tar_tool,
    const std::string &zstd_tool, const core::IFileSystem &filesystem,
    const core::IProcessRunner &runner, const IStoreIo &io) {
  auto root = store_validate_root(store_root_in);
  if (!root)
    return std::unexpected(root.error());
  if (!store_is_hex64(expected_digest))
    return std::unexpected(
        store_invalid("expected digest must be 64-char lowercase hex"));
  if (archive.empty())
    return std::unexpected(store_invalid("bundle archive is empty"));
  // The extraction runner uses an empty environment: tools must be
  // absolute paths.
  if (tar_tool.empty() || tar_tool.front() != '/' ||
      tar_tool.find('\0') != std::string::npos)
    return std::unexpected(
        store_invalid("tar tool must be an absolute path"));
  if (zstd_tool.empty() || zstd_tool.front() != '/' ||
      zstd_tool.find('\0') != std::string::npos)
    return std::unexpected(
        store_invalid("zstd tool must be an absolute path"));

  // 1. Archive digest vs the catalog-signed expectation.
  const std::string actual = store_hex(core::Digest::from_bytes(archive));
  if (actual != expected_digest)
    return std::unexpected(store_integrity(
        "bundle digest mismatch: signed " + std::string(expected_digest) +
        ", archive " + actual));

  const std::string target = *root + "/" + std::string(expected_digest);

  // 2. De-duplicate: an existing entry is reused after a manifest check.
  if (io.exists(target)) {
    auto existing = filesystem.read(target + "/manifest.toml");
    if (!existing)
      return std::unexpected(store_integrity(
          "installed toolchain " + target + " has no readable manifest"));
    std::string text(reinterpret_cast<const char *>(existing->data()),
                     existing->size());
    auto manifest = cap::toolchain::parse_bundle_manifest(
        text, target + "/manifest.toml");
    if (!manifest)
      return std::unexpected(
          store_integrity("installed toolchain manifest is invalid: " +
                          manifest.error().message));
    return InstalledToolchain{std::string(expected_digest), target};
  }

  // 3. Stage under the store root.
  auto created = io.create_directories(*root);
  if (!created)
    return std::unexpected(created.error());
  std::string staging;
  auto staged = io.create_temp_dir(*root, ".staging-", staging);
  if (!staged)
    return std::unexpected(staged.error());

  // Cleanup lambda: any failure after staging removes the staging tree
  // through the seam and leaves no partial state (T01 interrupted-install
  // fixture); errors are ignored (best-effort cleanup).
  auto cleanup = [&io, &staging]() { (void)io.remove_tree(staging); };

  // 4. Write the archive + extract (zstd -d, then tar -xf).
  const std::string archive_path = staging + "/bundle.tar.zst";
  auto written = filesystem.write_atomic(
      archive_path, archive);
  if (!written) {
    cleanup();
    return std::unexpected(written.error());
  }
  auto decompressed = store_run_step(
      runner,
      {zstd_tool, "-d", "-f", archive_path, "-o", staging + "/bundle.tar"},
      "zstd decompression");
  if (!decompressed) {
    cleanup();
    return std::unexpected(decompressed.error());
  }
  auto extracted = store_run_step(
      runner, {tar_tool, "-xf", staging + "/bundle.tar", "-C", staging},
      "tar extraction");
  if (!extracted) {
    cleanup();
    return std::unexpected(extracted.error());
  }
  auto removed_tar = io.remove_tree(staging + "/bundle.tar");
  if (!removed_tar) {
    cleanup();
    return std::unexpected(removed_tar.error());
  }
  auto removed_zst = io.remove_tree(archive_path);
  if (!removed_zst) {
    cleanup();
    return std::unexpected(removed_zst.error());
  }

  // 5. Validate the extracted tree (layout + no symlinks).
  auto listing = io.list_tree(staging);
  if (!listing) {
    cleanup();
    return std::unexpected(listing.error());
  }
  auto validated = store_validate_layout(*listing, staging);
  if (!validated) {
    cleanup();
    return std::unexpected(validated.error());
  }

  // 6. Manifest + component digests.
  auto manifest_bytes = filesystem.read(staging + "/manifest.toml");
  if (!manifest_bytes) {
    cleanup();
    return std::unexpected(manifest_bytes.error());
  }
  std::string manifest_text(
      reinterpret_cast<const char *>(manifest_bytes->data()),
      manifest_bytes->size());
  auto manifest = cap::toolchain::parse_bundle_manifest(
      manifest_text, staging + "/manifest.toml");
  if (!manifest) {
    cleanup();
    return std::unexpected(manifest.error());
  }
  const struct {
    std::string path;
    const std::string *digest;
  } components[] = {{staging + "/bin/cc", &manifest->cc_digest},
                    {staging + "/bin/cxx", &manifest->cxx_digest},
                    {staging + "/bin/ar", &manifest->ar_digest}};
  for (const auto &component : components) {
    auto bytes = filesystem.read(component.path);
    if (!bytes) {
      cleanup();
      return std::unexpected(bytes.error());
    }
    const std::string hex = store_hex(core::Digest::from_bytes(*bytes));
    if (hex != *component.digest) {
      cleanup();
      return std::unexpected(store_integrity(
          "component digest mismatch for " + component.path + ": manifest " +
          *component.digest + ", file " + hex));
    }
  }

  // 7. Atomic commit.
  auto renamed = io.rename(staging, target);
  if (!renamed) {
    cleanup();
    return std::unexpected(renamed.error());
  }
  return InstalledToolchain{std::string(expected_digest), target};
}

core::Status uninstall_toolchain(const std::string &store_root_in,
                                 std::string_view digest,
                                 const IStoreIo &io) {
  auto root = store_validate_root(store_root_in);
  if (!root)
    return std::unexpected(root.error());
  if (!store_is_hex64(digest))
    return std::unexpected(
        store_invalid("digest must be 64-char lowercase hex"));
  const std::string target = *root + "/" + std::string(digest);
  if (!io.exists(target))
    return std::unexpected(
        core::Diagnostic{core::ErrorCode::missing_resource,
                         core::Severity::error,
                         "no such installed toolchain: " + target, {}, {}, {}});
  return io.remove_tree(target);
}

core::Result<SelectedToolchain> select_installed_toolchain(
    const std::string &store_root, std::string_view family,
    std::string_view version, std::string_view target,
    const core::IFileSystem &filesystem, const IStoreIo &io) {
  if (store_root.empty() || store_root.front() != '/' ||
      store_root.find('\0') != std::string::npos)
    return std::unexpected(
        store_invalid("store root must be an absolute path"));
  const std::string identity =
      std::string(family) + " " + std::string(version) + " " +
      std::string(target);
  if (!io.exists(store_root))
    return std::unexpected(core::Diagnostic{
        core::ErrorCode::missing_resource, core::Severity::error,
        "toolchain store does not exist: " + store_root +
            "; install a toolchain with 'cap toolchain install <archive-dir>'",
        {}, {}, {}});
  auto listing = io.list_tree(store_root);
  if (!listing)
    return std::unexpected(listing.error());
  const std::string prefix = store_root + "/";
  std::vector<std::string> matches;
  for (const auto &entry : listing.value()) {
    if (!entry.path.starts_with(prefix))
      continue;
    const std::string rel = entry.path.substr(prefix.size());
    if (!entry.is_dir || rel.find('/') != std::string::npos ||
        rel.starts_with(".staging-"))
      continue; // top-level digest directories only
    auto bytes = filesystem.read(entry.path + "/manifest.toml");
    if (!bytes)
      continue; // unreadable entry cannot match; install/list surface it
    std::string text(reinterpret_cast<const char *>(bytes->data()),
                     bytes->size());
    auto manifest = cap::toolchain::parse_bundle_manifest(
        text, entry.path + "/manifest.toml");
    if (!manifest)
      continue; // malformed entry cannot match
    if (manifest->family == family && manifest->version == version &&
        manifest->target == target)
      matches.push_back(entry.path);
  }
  if (matches.empty())
    return std::unexpected(core::Diagnostic{
        core::ErrorCode::missing_resource, core::Severity::error,
        "toolchain " + identity + " is not installed in " + store_root +
            "; install it with 'cap toolchain install <archive-dir>' or set "
            "CAP_TOOLCHAIN_ARCHIVE to auto-provision toolchains",
        {}, {}, {}});
  if (matches.size() > 1) {
    std::string digests;
    for (const auto &match : matches) {
      if (!digests.empty())
        digests += ", ";
      digests += match.substr(match.rfind('/') + 1);
    }
    return std::unexpected(store_invalid(
        "ambiguous toolchain store: " + std::to_string(matches.size()) +
        " entries match " + identity + ": " + digests));
  }
  SelectedToolchain out;
  out.root = matches.front();
  out.digest = out.root.substr(out.root.rfind('/') + 1);
  out.cc = out.root + "/bin/cc";
  out.cxx = out.root + "/bin/cxx";
  out.ar = out.root + "/bin/ar";
  for (const auto *tool : {&out.cc, &out.cxx, &out.ar})
    if (!io.exists(*tool))
      return std::unexpected(store_integrity(
          "installed toolchain " + out.digest + " is incomplete: missing " +
          *tool));
  return out;
}

core::Result<SelectedToolchain> select_installed_default(
    const std::string &store_root, std::string_view family,
    std::string_view target, const core::IFileSystem &filesystem,
    const IStoreIo &io) {
  if (store_root.empty() || store_root.front() != '/' ||
      store_root.find('\0') != std::string::npos)
    return std::unexpected(
        store_invalid("store root must be an absolute path"));
  if (!io.exists(store_root))
    return std::unexpected(core::Diagnostic{
        core::ErrorCode::missing_resource, core::Severity::error,
        "toolchain store does not exist: " + store_root +
            "; install a toolchain with 'cap toolchain install <archive-dir>'",
        {}, {}, {}});
  auto listing = io.list_tree(store_root);
  if (!listing)
    return std::unexpected(listing.error());
  const std::string prefix = store_root + "/";
  std::vector<std::string> matches;
  std::string best_version;
  for (const auto &entry : listing.value()) {
    if (!entry.path.starts_with(prefix))
      continue;
    const std::string rel = entry.path.substr(prefix.size());
    if (!entry.is_dir || rel.find('/') != std::string::npos ||
        rel.starts_with(".staging-"))
      continue; // top-level digest directories only
    auto bytes = filesystem.read(entry.path + "/manifest.toml");
    if (!bytes)
      continue; // unreadable entry cannot match; install/list surface it
    std::string text(reinterpret_cast<const char *>(bytes->data()),
                     bytes->size());
    auto manifest = cap::toolchain::parse_bundle_manifest(
        text, entry.path + "/manifest.toml");
    if (!manifest)
      continue; // malformed entry cannot match
    if (manifest->family != family || manifest->target != target)
      continue;
    const int cmp = matches.empty()
                        ? 1
                        : compare_toolchain_versions(manifest->version,
                                                     best_version);
    if (cmp > 0) {
      matches.assign(1, entry.path);
      best_version = manifest->version;
    } else if (cmp == 0) {
      matches.push_back(entry.path);
    }
  }
  if (matches.empty())
    return std::unexpected(core::Diagnostic{
        core::ErrorCode::missing_resource, core::Severity::error,
        "no installed toolchain for family " + std::string(family) +
            " target " + std::string(target) + " in " + store_root +
            "; install one with 'cap toolchain install <archive-dir>'",
        {}, {}, {}});
  if (matches.size() > 1) {
    std::string digests;
    for (const auto &match : matches) {
      if (!digests.empty())
        digests += ", ";
      digests += match.substr(match.rfind('/') + 1);
    }
    return std::unexpected(store_invalid(
        "ambiguous toolchain store: " + std::to_string(matches.size()) +
        " entries match family " + std::string(family) + " version " +
        best_version + " target " + std::string(target) + ": " + digests));
  }
  SelectedToolchain out;
  out.root = matches.front();
  out.digest = out.root.substr(out.root.rfind('/') + 1);
  out.cc = out.root + "/bin/cc";
  out.cxx = out.root + "/bin/cxx";
  out.ar = out.root + "/bin/ar";
  for (const auto *tool : {&out.cc, &out.cxx, &out.ar})
    if (!io.exists(*tool))
      return std::unexpected(store_integrity(
          "installed toolchain " + out.digest + " is incomplete: missing " +
          *tool));
  return out;
}

} // namespace cap::toolchain
