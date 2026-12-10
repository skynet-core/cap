// cap-cli toolchain source: resolve a project's build toolchain from local
// config and the committed pin (cargo-UX #3). M1 selection: the committed
// `cap-toolchain.toml` pin resolves against the managed toolchain store
// (authoritative; missing → missing_resource, no silent fallthrough);
// explicit flags always win; `.cap/config.local.toml` fills in when no pin
// is present. Pure configuration resolution — the only IO is reading the
// two small config files and store manifests through injected adapters.
module;

#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.cli.toolchain_source;

import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;
import cap.toolchain.anchor;
import cap.toolchain.bundle;
import cap.toolchain.host;
import cap.toolchain.provision;
import cap.toolchain.store;

export namespace cap::cli {

/// Resolved toolchain for one project/build. Each tool is resolved
/// independently (explicit flag, then `.cap/config.local.toml`); a tool
/// absent from both is nullopt — callers enforce which tools they need.
struct ToolchainSource {
  /// Resolved C compiler (absolute), when flagged or configured.
  std::optional<std::string> cc;
  /// Resolved C++ compiler (absolute), when flagged or configured.
  std::optional<std::string> cxx;
  /// Resolved archiver (absolute), when flagged or configured.
  std::optional<std::string> ar;
  /// Committed `cap-toolchain.toml` pin identity, when a pin is present.
  /// Authoritative via managed-store selection (M1): a present pin
  /// resolves to an installed store toolchain or fails.
  std::optional<std::string> pin_family;
  std::optional<std::string> pin_version;
  std::optional<std::string> pin_target;
  /// The `.cap/config.local.toml` that was read, when one was present
  /// (nullopt when no config file exists).
  std::optional<std::string> config_path;
};

/// Resolve a project's toolchain.
/// @param[in] project_dir const std::string& — Discovered project/workspace
///        root (the directory holding cap.toml).
/// @param[in] flag_cc, flag_cxx, flag_ar std::string_view — Explicit
///        --cc/--cxx/--ar overrides; empty when the flag was not given. A
///        non-empty flag always wins over config.
/// @param[in] filesystem const core::IFileSystem& — Adapter used to read the
///        config/pin files; must outlive the call and is not retained.
/// @return core::Result<ToolchainSource> — The resolved tools and pin, or a
///         diagnostic. invalid_input when a present config or pin is
///         malformed or a resolved path is not absolute. An absent config or
///         pin is not an error (both optional); a tool absent from both flag
///         and config is nullopt, not an error (callers decide requirement).
/// @throws std::bad_alloc If constructing the result fails.
core::Result<ToolchainSource> resolve_toolchain_source(
    const std::string &project_dir, std::string_view flag_cc,
    std::string_view flag_cxx, std::string_view flag_ar,
    const core::IFileSystem &filesystem);

/// Resolve a project's toolchain with pin-aware managed-store selection
/// (M1) and M2 auto-provisioning. Precedence: explicit flags > committed
/// pin (`cap-toolchain.toml`) via the managed store >
/// `.cap/config.local.toml` > absent (callers enforce requirement via
/// toolchain_not_configured).
///
/// A present pin (or, without one, the user's configured default in
/// `~/.cap/config.toml [toolchain]`) is authoritative over config: it
/// resolves to the installed store toolchain matching its identity. When
/// the identity is not installed (`missing_resource`) and
/// `CAP_TOOLCHAIN_ARCHIVE` names an archive source, the toolchain is
/// auto-provisioned on demand (fetch + full signature/digest verification +
/// install — identical lifecycle to `cap toolchain install`). Without an
/// archive source: `missing_resource` with install guidance. There is no
/// silent fallthrough to config or the system toolchain. The store root
/// resolves from $CAP_TOOLCHAIN_STORE, else $HOME/.cap/toolchains (the
/// managed path is only consulted when an identity is configured).
/// @param[in] project_dir const std::string& — Discovered project/workspace
///        root (the directory holding cap.toml).
/// @param[in] flag_cc, flag_cxx, flag_ar std::string_view — Explicit
///        overrides; empty when not given. A non-empty flag wins over the
///        pin and config.
/// @param[in] filesystem const core::IFileSystem& — Adapter for the config/
///        pin files, store manifests and archive; must outlive the call.
/// @param[in] io const cap::toolchain::IStoreIo& — Store directory seam.
/// @param[in] runner const core::IProcessRunner& — Extraction seam for
///        auto-provisioning.
/// @return core::Result<ToolchainSource> — The resolved tools (and pin
///         identity), or a diagnostic. Tools absent from every source are
///         nullopt (callers decide requirement).
/// @throws std::bad_alloc If constructing the result fails.
core::Result<ToolchainSource> resolve_project_toolchain(
    const std::string &project_dir, std::string_view flag_cc,
    std::string_view flag_cxx, std::string_view flag_ar,
    const core::IFileSystem &filesystem,
    const cap::toolchain::IStoreIo &io, const core::IProcessRunner &runner);

/// Diagnostic for a tool that is neither flagged nor configured.
/// @param[in] tool std::string_view — Tool name: "cc", "cxx" or "ar".
/// @return core::Diagnostic — Error-severity invalid_input diagnostic.
/// @throws std::bad_alloc If constructing the diagnostic fails.
core::Diagnostic toolchain_not_configured(std::string_view tool);

/// Ensure the platform-default toolchain is provisioned and recorded
/// (rustup-like) for `cap new` / `cap init`. Behaviour:
///  - Resolve the host platform default (family + target) via
///    cap.toolchain.host; a platform with no default (unknown OS/arch) does
///    nothing (no lines).
///  - If a user default is already configured (`~/.cap/config.toml
///    [toolchain]`), do NOTHING for provisioning (idempotent — the goal's
///    "when default toolchain is already available, do nothing") but still
///    record the project's `.cap/config.local.toml` pointing at the
///    installed default toolchain (when installed).
///  - Otherwise, when a remote archive source is configured
///    (`CAP_TOOLCHAIN_REMOTE`), provision the latest stable toolchain for
///    the platform default (cap.toolchain.provision's provision_latest_stable
///    over the remote), set it as the user default, and record the project's
///    `.cap/config.local.toml`.
///  - When no remote is configured and no user default exists, do NOTHING
///    (silent) so `cap new`/`init` behave exactly as before — this keeps
///    scaffolding working (and its output stable) without a configured
///    remote.
/// The returned lines are appended to the scaffold report (empty when
/// nothing was done). A configured-but-failing remote (unreachable,
/// verification failure) is returned as an error.
/// @param[in] project_dir const std::string& — The scaffolded project root.
/// @param[in] filesystem const core::IFileSystem& — Read/verify seam.
/// @param[in] io const cap::toolchain::IStoreIo& — Store directory seam.
/// @param[in] runner const core::IProcessRunner& — curl + extraction seam.
/// @return core::Result<std::vector<std::string>> — Report lines (possibly
///         empty), or a diagnostic on a provisioning failure.
/// @throws std::bad_alloc If storage cannot allocate.
core::Result<std::vector<std::string>> ensure_default_toolchain(
    const std::string &project_dir, const core::IFileSystem &filesystem,
    const cap::toolchain::IStoreIo &io, const core::IProcessRunner &runner);

} // namespace cap::cli

namespace cap::cli {
namespace {

/// Builds an invalid-input diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity invalid_input diagnostic.
core::Diagnostic toolchain_invalid(std::string message) {
  return {core::ErrorCode::invalid_input, core::Severity::error,
          std::move(message), {}, {}, {}};
}

/// Trim ASCII whitespace from both ends.
/// @param[in] s std::string_view — Raw slice.
/// @return std::string_view — Trimmed slice.
std::string_view trim_ws(std::string_view s) {
  const auto is_ws = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  };
  while (!s.empty() && is_ws(s.front()))
    s.remove_prefix(1);
  while (!s.empty() && is_ws(s.back()))
    s.remove_suffix(1);
  return s;
}

/// Parse the simple TOML subset used by the two config files: `[section]`
/// headers, `key = "double-quoted-value"` assignments, `#` comments and
/// blank lines. Deliberately NOT a general TOML parser — `.cap/config.local.
/// toml` and `cap-toolchain.toml` use only this subset, keeping the reader
/// and its test matrix small. Keys are returned section-qualified
/// ("toolchain.cc"); a key before any section is unqualified.
/// @param[in] text std::string_view — File bytes.
/// @param[in] source const std::string& — Path, for diagnostics.
/// @return core::Result<std::map<std::string, std::string>> — Parsed keys,
///         or a diagnostic on a malformed line (1-based line numbers).
/// @throws std::bad_alloc If allocation fails.
core::Result<std::map<std::string, std::string>>
parse_config_toml(std::string_view text, const std::string &source) {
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
    const std::string err_prefix = source + ":" + std::to_string(line_no) + ": ";
    if (const std::size_t hash = line.find('#'); hash != std::string_view::npos)
      line = line.substr(0, hash);
    line = trim_ws(line);
    if (line.empty())
      continue;
    if (line.front() == '[') {
      if (line.size() < 2 || line.back() != ']')
        return std::unexpected(
            toolchain_invalid(err_prefix + "malformed section header"));
      section = std::string(trim_ws(line.substr(1, line.size() - 2)));
      continue;
    }
    const std::size_t eq = line.find('=');
    if (eq == std::string_view::npos)
      return std::unexpected(
          toolchain_invalid(err_prefix + "expected key = \"value\""));
    std::string key = std::string(trim_ws(line.substr(0, eq)));
    std::string_view val = trim_ws(line.substr(eq + 1));
    if (key.empty() || val.size() < 2 || val.front() != '"' || val.back() != '"')
      return std::unexpected(toolchain_invalid(
          err_prefix + "expected a non-empty key and a double-quoted value"));
    out[section.empty() ? key : section + "." + key] =
        std::string(val.substr(1, val.size() - 2));
  }
  return out;
}

/// Read and parse an optional config file through the adapter.
/// @param[in] path const std::string& — File to read.
/// @param[in] filesystem const core::IFileSystem& — Read adapter.
/// @return core::Result<std::optional<std::map<std::string, std::string>>> —
///         nullopt when the file is absent (missing_resource); the parsed
///         keys when present; a diagnostic when present but unreadable or
///         malformed.
/// @throws std::bad_alloc If allocation fails.
core::Result<std::optional<std::map<std::string, std::string>>>
read_optional_config(const std::string &path,
                     const core::IFileSystem &filesystem) {
  auto file = filesystem.canonicalize(path);
  if (!file) {
    if (file.error().code == core::ErrorCode::missing_resource)
      return std::nullopt;
    return std::unexpected(file.error());
  }
  auto bytes = filesystem.read(*file);
  if (!bytes)
    return std::unexpected(bytes.error());
  std::string text(reinterpret_cast<const char *>(bytes->data()), bytes->size());
  auto parsed = parse_config_toml(text, path);
  if (!parsed)
    return std::unexpected(parsed.error());
  return parsed;
}

} // namespace

core::Result<ToolchainSource> resolve_toolchain_source(
    const std::string &project_dir, std::string_view flag_cc,
    std::string_view flag_cxx, std::string_view flag_ar,
    const core::IFileSystem &filesystem) {
  namespace fs = std::filesystem;
  ToolchainSource out;

  // Local config: .cap/config.local.toml (optional).
  const std::string config_path =
      (fs::path(project_dir) / ".cap" / "config.local.toml").string();
  auto config = read_optional_config(config_path, filesystem);
  if (!config)
    return std::unexpected(config.error());
  std::map<std::string, std::string> cfg;
  if (config->has_value()) {
    cfg = **config;
    out.config_path = config_path;
  }

  // Committed pin: cap-toolchain.toml (optional; identity advisory until
  // M0). A present pin must declare family, version and target.
  const std::string pin_path =
      (fs::path(project_dir) / "cap-toolchain.toml").string();
  auto pin = read_optional_config(pin_path, filesystem);
  if (!pin)
    return std::unexpected(pin.error());
  if (pin->has_value()) {
    const auto &p = **pin;
    const auto need = [&](const char *key)
        -> core::Result<std::string> {
      const auto it = p.find(std::string("toolchain.") + key);
      if (it == p.end() || it->second.empty())
        return std::unexpected(toolchain_invalid(
            pin_path + ": [toolchain] " + key + " is required"));
      return it->second;
    };
    auto fam = need("family");
    if (!fam)
      return std::unexpected(fam.error());
    auto ver = need("version");
    if (!ver)
      return std::unexpected(ver.error());
    auto tgt = need("target");
    if (!tgt)
      return std::unexpected(tgt.error());
    out.pin_family = *fam;
    out.pin_version = *ver;
    out.pin_target = *tgt;
  }

  // Tool resolution: explicit flag wins, then config; absent from both is
  // nullopt (the caller decides which tools it requires).
  const auto pick = [&cfg](std::string_view flag, const char *key)
      -> std::optional<std::string> {
    if (!flag.empty())
      return std::string(flag);
    const auto it = cfg.find(std::string("toolchain.") + key);
    if (it != cfg.end() && !it->second.empty())
      return it->second;
    return std::nullopt;
  };
  out.cc = pick(flag_cc, "cc");
  out.cxx = pick(flag_cxx, "cxx");
  out.ar = pick(flag_ar, "ar");
  for (const auto &tool : {out.cc, out.cxx, out.ar})
    if (tool.has_value() && !fs::path(*tool).is_absolute())
      return std::unexpected(
          toolchain_invalid("resolved toolchain paths must be absolute"));
  return out;
}

core::Diagnostic toolchain_not_configured(std::string_view tool) {
  return toolchain_invalid(std::string("--") + tool +
                           " is not configured: pass --" + tool +
                           " or set [toolchain] " + tool +
                           " in .cap/config.local.toml");
}

namespace {

/// Default managed store root: $CAP_TOOLCHAIN_STORE, else
/// $HOME/.cap/toolchains.
/// @return core::Result<std::string> — Store root or a diagnostic.
core::Result<std::string> default_store_root() {
  if (const char *env = std::getenv("CAP_TOOLCHAIN_STORE");
      env != nullptr && *env != '\0')
    return std::string(env);
  if (const char *home = std::getenv("HOME"); home != nullptr && *home != '\0')
    return std::string(home) + "/.cap/toolchains";
  return std::unexpected(toolchain_invalid(
      "no managed store root: set CAP_TOOLCHAIN_STORE or HOME "
      "(the project pins a toolchain)"));
}

} // namespace

namespace {

/// A configured toolchain identity.
struct ToolchainIdentity {
  std::string family, version, target;
};

/// Read the user's configured default toolchain from
/// `$HOME/.cap/config.toml` `[toolchain]` (the same grammar as the project
/// pin). No HOME, no file or no `[toolchain]` section → nullopt (the
/// flags/config path applies); a present section must declare family,
/// version and target (strict, like the pin).
/// @param[in] filesystem const core::IFileSystem& — Read adapter.
/// @return core::Result<std::optional<ToolchainIdentity>> — The identity
///         or a diagnostic on a malformed file.
/// @throws std::bad_alloc If allocation fails.
core::Result<std::optional<ToolchainIdentity>>
read_user_default(const core::IFileSystem &filesystem) {
  const char *home = std::getenv("HOME");
  if (home == nullptr || *home == '\0')
    return std::nullopt;
  const std::string path = std::string(home) + "/.cap/config.toml";
  auto cfg = read_optional_config(path, filesystem);
  if (!cfg)
    return std::unexpected(cfg.error());
  std::optional<ToolchainIdentity> out;
  if (cfg->has_value()) {
    const auto &k = **cfg;
    const auto need = [&](const char *key) -> core::Result<std::string> {
      const auto it = k.find(std::string("toolchain.") + key);
      if (it == k.end() || it->second.empty())
        return std::unexpected(toolchain_invalid(
            path + ": [toolchain] " + key + " is required"));
      return it->second;
    };
    ToolchainIdentity id;
    auto fam = need("family");
    if (!fam)
      return std::unexpected(fam.error());
    auto ver = need("version");
    if (!ver)
      return std::unexpected(ver.error());
    auto tgt = need("target");
    if (!tgt)
      return std::unexpected(tgt.error());
    id.family = *fam;
    id.version = *ver;
    id.target = *tgt;
    out = id;
  }
  return out;
}

} // namespace

core::Result<ToolchainSource> resolve_project_toolchain(
    const std::string &project_dir, std::string_view flag_cc,
    std::string_view flag_cxx, std::string_view flag_ar,
    const core::IFileSystem &filesystem,
    const cap::toolchain::IStoreIo &io, const core::IProcessRunner &runner) {
  // Config-only resolution + pin identity (flags are reapplied last).
  auto src = resolve_toolchain_source(project_dir, "", "", "", filesystem);
  if (!src)
    return std::unexpected(src.error());
  // Managed identity (M1 selection): the project pin, else the user's
  // configured default (~/.cap/config.toml [toolchain]).
  std::optional<std::string> fam = src->pin_family;
  std::optional<std::string> ver = src->pin_version;
  std::optional<std::string> tgt = src->pin_target;
  if (!fam.has_value()) {
    auto def = read_user_default(filesystem);
    if (!def)
      return std::unexpected(def.error());
    if (def->has_value()) {
      fam = (*def)->family;
      ver = (*def)->version;
      tgt = (*def)->target;
    }
  }
  if (fam.has_value()) {
    if (src->pin_family.has_value() &&
        (!ver.has_value() || !tgt.has_value()))
      return std::unexpected(toolchain_invalid(
          "incomplete cap-toolchain.toml pin: family, version and target "
          "are all required"));
    auto store_root = default_store_root();
    if (!store_root)
      return std::unexpected(store_root.error());
    auto selected = cap::toolchain::select_installed_toolchain(
        *store_root, *fam, *ver, *tgt, filesystem, io);
    if (!selected) {
      // M2 auto-provisioning: a missing identity triggers an on-demand
      // fetch when an archive source is configured. A corrupted/ambiguous
      // store (integrity_failure / invalid_input) is NOT auto-fixed —
      // surface it.
      const char *archive_env = std::getenv("CAP_TOOLCHAIN_ARCHIVE");
      if (archive_env == nullptr || *archive_env == '\0' ||
          selected.error().code != core::ErrorCode::missing_resource)
        return std::unexpected(selected.error());
      auto provisioned = cap::toolchain::provision_pinned(
          archive_env, *store_root, *fam, *ver, *tgt,
          cap::toolchain::embedded_anchors(), "/usr/bin/tar", "/usr/bin/zstd",
          filesystem, runner, io);
      if (!provisioned)
        return std::unexpected(provisioned.error());
      selected = std::move(provisioned);
    }
    src->cc = selected->cc;
    src->cxx = selected->cxx;
    src->ar = selected->ar;
    // The tools came from the managed store, not from config.
    src->config_path = std::nullopt;
  }
  // No identity (no pin, no user default) and no tools from config or
  // flags: resolve the platform DEFAULT toolchain — the installed default
  // for the host (family, target), else the remote latest stable when an
  // archive source is configured. Unresolvable (unknown platform, no
  // store, nothing installed, no remote) leaves the tools nullopt and the
  // caller reports the not-configured diagnostic.
  if (!fam.has_value() && flag_cc.empty() && flag_cxx.empty() &&
      flag_ar.empty() && !src->cc.has_value() && !src->cxx.has_value() &&
      !src->ar.has_value()) {
    const auto platform = cap::toolchain::host_platform();
    const auto pref = cap::toolchain::default_toolchain_preference(
        platform.os, platform.arch);
    if (pref.has_value()) {
      auto store_root = default_store_root();
      if (store_root) {
        auto selected = cap::toolchain::select_installed_default(
            *store_root, pref->family, pref->target, filesystem, io);
        if (!selected) {
          const bool missing =
              selected.error().code == core::ErrorCode::missing_resource;
          const char *remote = std::getenv("CAP_TOOLCHAIN_REMOTE");
          if (missing && remote != nullptr && *remote != '\0') {
            auto provisioned = cap::toolchain::provision_latest_stable(
                remote, *store_root, pref->family, pref->target,
                cap::toolchain::embedded_anchors(), "/usr/bin/tar",
                "/usr/bin/zstd", "/usr/bin/curl", filesystem, runner, io);
            if (!provisioned)
              return std::unexpected(provisioned.error());
            selected = std::move(provisioned);
          } else if (!missing) {
            // A corrupted/ambiguous store entry is surfaced, not auto-fixed
            // (same rule as the pinned path above).
            return std::unexpected(selected.error());
          }
        }
        if (selected) {
          src->cc = selected->cc;
          src->cxx = selected->cxx;
          src->ar = selected->ar;
          // The tools came from the default, not from config.
          src->config_path = std::nullopt;
        }
      }
    }
  }
  // Explicit flags win over the pin and config.
  if (!flag_cc.empty())
    src->cc = std::string(flag_cc);
  if (!flag_cxx.empty())
    src->cxx = std::string(flag_cxx);
  if (!flag_ar.empty())
    src->ar = std::string(flag_ar);
  // Flag-supplied tools must be absolute (parse-time validation exists in
  // the build/test option parsers; this keeps the seam safe for any
  // future caller).
  for (const auto *tool : {&src->cc, &src->cxx, &src->ar})
    if (tool->has_value() && !std::filesystem::path(**tool).is_absolute())
      return std::unexpected(
          toolchain_invalid("resolved toolchain paths must be absolute"));
  return src;
}

namespace {

/// Write a small config file, creating its parent directory.
/// @param[in] path const std::string& — File to write.
/// @param[in] content const std::string& — Text.
/// @return core::Status — Success, or a transient_io diagnostic.
core::Status write_config_text(const std::string &path,
                               const std::string &content) {
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path(path).parent_path(),
                                      ec);
  if (ec)
    return std::unexpected(core::Diagnostic{
        core::ErrorCode::transient_io, core::Severity::error,
        "cannot create directory for " + path + ": " + ec.message(), {}, {},
        {}});
  std::ofstream out(path, std::ios::binary);
  if (!out)
    return std::unexpected(core::Diagnostic{
        core::ErrorCode::transient_io, core::Severity::error,
        "cannot open " + path + " for writing", {}, {}, {}});
  out << content;
  out.flush();
  if (!out)
    return std::unexpected(core::Diagnostic{
        core::ErrorCode::transient_io, core::Severity::error,
        "write failed for " + path, {}, {}, {}});
  return {};
}

/// Write the project's `.cap/config.local.toml` [toolchain] cc/cxx/ar.
/// @param[in] project_dir const std::string& — Project root.
/// @param[in] cc, cxx, ar const std::string& — Absolute tool paths.
/// @return core::Status — Success, or a diagnostic.
core::Status write_project_config_local(const std::string &project_dir,
                                        const std::string &cc,
                                        const std::string &cxx,
                                        const std::string &ar) {
  const std::string path =
      (std::filesystem::path(project_dir) / ".cap" / "config.local.toml")
          .string();
  return write_config_text(
      path, "[toolchain]\ncc = \"" + cc + "\"\ncxx = \"" + cxx +
                "\"\nar = \"" + ar + "\"\n");
}

} // namespace

core::Result<std::vector<std::string>> ensure_default_toolchain(
    const std::string &project_dir, const core::IFileSystem &filesystem,
    const cap::toolchain::IStoreIo &io, const core::IProcessRunner &runner) {
  std::vector<std::string> lines;

  // 1. Platform default (family + target). A platform with no default
  // (unknown OS/arch) does nothing.
  const auto platform = cap::toolchain::host_platform();
  const auto pref = cap::toolchain::default_toolchain_preference(
      platform.os, platform.arch);
  if (!pref.has_value())
    return lines;

  // 2. Idempotency: a configured user default means the toolchain is
  // "already available" — do nothing for provisioning, but still record
  // the project config.local.toml when it is installed.
  auto user_def = read_user_default(filesystem);
  if (!user_def)
    return std::unexpected(user_def.error());
  if (user_def->has_value()) {
    const auto &id = **user_def;
    auto store_root = default_store_root();
    if (!store_root)
      return std::unexpected(store_root.error());
    auto selected = cap::toolchain::select_installed_toolchain(
        *store_root, id.family, id.version, id.target, filesystem, io);
    if (selected) {
      auto w = write_project_config_local(project_dir, selected->cc,
                                          selected->cxx, selected->ar);
      if (!w)
        return std::unexpected(w.error());
      lines.push_back("toolchain: default " + id.family + "-" + id.version +
                      "-" + id.target + " recorded in .cap/config.local.toml");
    }
    return lines;
  }

  // 3. No user default: provision only when a remote archive is configured.
  // Without one (and without a default) cap new/init stay exactly as before.
  const char *remote = std::getenv("CAP_TOOLCHAIN_REMOTE");
  if (remote == nullptr || *remote == '\0')
    return lines;

  auto store_root = default_store_root();
  if (!store_root)
    return std::unexpected(store_root.error());
  auto provisioned = cap::toolchain::provision_latest_stable(
      remote, *store_root, pref->family, pref->target,
      cap::toolchain::embedded_anchors(), "/usr/bin/tar", "/usr/bin/zstd",
      "/usr/bin/curl", filesystem, runner, io);
  if (!provisioned)
    return std::unexpected(provisioned.error());

  // Read back the installed manifest for the selected identity (version).
  const std::string manifest_path = provisioned->root + "/manifest.toml";
  auto manifest_bytes = filesystem.read(manifest_path);
  if (!manifest_bytes)
    return std::unexpected(manifest_bytes.error());
  std::string manifest_text(
      reinterpret_cast<const char *>(manifest_bytes->data()),
      manifest_bytes->size());
  auto manifest =
      cap::toolchain::parse_bundle_manifest(manifest_text, manifest_path);
  if (!manifest)
    return std::unexpected(manifest.error());

  // Set the rustup-like user default (~/.cap/config.toml [toolchain]).
  const char *home = std::getenv("HOME");
  if (home == nullptr || *home == '\0')
    return std::unexpected(
        toolchain_invalid("cannot set default toolchain: HOME is not set"));
  const std::string user_config = std::string(home) + "/.cap/config.toml";
  auto wu = write_config_text(
      user_config,
      "[toolchain]\nfamily = \"" + manifest->family + "\"\nversion = \"" +
          manifest->version + "\"\ntarget = \"" + manifest->target + "\"\n");
  if (!wu)
    return std::unexpected(wu.error());

  // Record the project's .cap/config.local.toml pointing at the default.
  auto wl = write_project_config_local(project_dir, provisioned->cc,
                                       provisioned->cxx, provisioned->ar);
  if (!wl)
    return std::unexpected(wl.error());

  lines.push_back("toolchain: provisioned " + manifest->family + "-" +
                  manifest->version + "-" + manifest->target +
                  " (latest stable from " + std::string(remote) + ")");
  lines.push_back("toolchain: set as default (" + user_config + ")");
  lines.push_back("toolchain: recorded .cap/config.local.toml");
  return lines;
}

} // namespace cap::cli
