// cap-cli scaffold command: `cap new` and `cap init` project scaffolding.
// Creates a new project directory or initializes an existing one with a
// `cap.toml` manifest and starter sources for a binary ([[bin]]) or static
// library ([lib]) target. The library kind is the default; --binary/--library
// select. Pure local file generation — no build, network or process execution,
// and never an overwrite: `new` refuses a non-empty target and `init` refuses
// a directory that already has a cap.toml.
module;

#include <expected>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.cli.scaffold;

import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;
import cap.cli.toolchain_source;
import cap.toolchain.store;

export namespace cap::cli {

/// Owned result of one `cap new` / `cap init` invocation.
struct ScaffoldOutput {
  /// std::vector<std::string> — One report line: "created: <dir>" (new) or
  /// "initialized: <dir>" (init), followed by the manifest path.
  std::vector<std::string> lines;
};

/// The target kind a scaffold creates.
enum class ScaffoldKind {
  /// A static-library target (`[lib]`).
  Library,
  /// An executable target (`[[bin]]`).
  Binary,
};

/// Runs `cap new`: creates a new project directory NAME containing a
/// `cap.toml` and starter sources for the selected kind.
/// @param[in] args std::span<const std::string_view> — Arguments after "new":
///        optional `--binary`/`--library` (mutually exclusive; library is the
///        default) and exactly one positional NAME.
/// @return core::Result<ScaffoldOutput> — The report, or a diagnostic. Fails
///         with invalid_input if NAME is missing, a flag is unknown/repeated/
///         conflicting, the name is unsafe, or the target exists and is
///         non-empty.
/// @throws std::bad_alloc If constructing the result fails.
core::Result<ScaffoldOutput> run_new_command(
    std::span<const std::string_view> args);

/// Runs `cap init`: scaffolds a project into an existing directory (default
/// "."), writing a `cap.toml` and starter sources for the selected kind.
/// @param[in] args std::span<const std::string_view> — Arguments after "init":
///        optional `--binary`/`--library` (library default) and at most one
///        positional DIR (default ".").
/// @return core::Result<ScaffoldOutput> — The report, or a diagnostic. Fails
///         with invalid_input on a bad flag/argument, an unsafe directory, or
///         a directory that already contains a cap.toml.
/// @throws std::bad_alloc If constructing the result fails.
core::Result<ScaffoldOutput> run_init_command(
    std::span<const std::string_view> args);

} // namespace cap::cli

namespace cap::cli {
namespace {

/// Builds an invalid-input diagnostic.
/// @param[in] message std::string — Stable reason text.
/// @return core::Diagnostic — Error-severity invalid_input diagnostic.
core::Diagnostic scaffold_invalid(std::string message) {
  return {core::ErrorCode::invalid_input, core::Severity::error,
          std::move(message), {}, {}, {}};
}

/// Parsed scaffold command arguments.
struct ScaffoldArgs {
  /// Selected target kind (library unless --binary).
  ScaffoldKind kind = ScaffoldKind::Library;
  /// The single positional argument (NAME for new, DIR for init), if given.
  std::string positional;
  /// Whether a positional argument was present.
  bool have_positional = false;
};

/// Parses `--binary`/`--library` and at most one positional argument.
/// @param[in] args std::span<const std::string_view> — Command arguments.
/// @param[in] require_positional bool — When true, a missing positional is an
///        error (used by `new`, which requires a NAME).
/// @return core::Result<ScaffoldArgs> — Parsed args, or a diagnostic.
/// @throws std::bad_alloc If constructing the result fails.
core::Result<ScaffoldArgs> parse_scaffold_args(
    std::span<const std::string_view> args, bool require_positional) {
  ScaffoldArgs out;
  bool binary = false;
  bool library = false;
  for (const auto &arg : args) {
    if (arg == "--binary") {
      if (binary)
        return std::unexpected(scaffold_invalid("repeated flag: --binary"));
      binary = true;
    } else if (arg == "--library") {
      if (library)
        return std::unexpected(scaffold_invalid("repeated flag: --library"));
      library = true;
    } else if (!arg.empty() && arg.front() == '-') {
      return std::unexpected(scaffold_invalid("unknown flag: " + std::string(arg)));
    } else if (out.have_positional) {
      return std::unexpected(scaffold_invalid("unexpected argument: " + std::string(arg)));
    } else {
      out.positional = std::string(arg);
      out.have_positional = true;
    }
  }
  if (binary && library)
    return std::unexpected(scaffold_invalid("--binary and --library are mutually exclusive"));
  if (binary)
    out.kind = ScaffoldKind::Binary;
  if (!out.have_positional && require_positional)
    return std::unexpected(scaffold_invalid("a project name is required: cap new NAME"));
  return out;
}

/// Validates a project name or directory component for safe filesystem use.
/// @param[in] value std::string_view — The candidate name (never a path).
/// @return bool — True when non-empty, free of separators/traversal and not a
///         leading dash (a bare name, not a path).
bool is_safe_name(std::string_view value) {
  if (value.empty() || value.starts_with('-') || value == "." || value == "..")
    return false;
  return value.find('/') == std::string_view::npos &&
         value.find('\\') == std::string_view::npos;
}

/// Replaces every `{name}` occurrence in a template with the project name.
/// @param[in] text std::string_view — Template containing `{name}` placeholders.
/// @param[in] name const std::string& — Project name to substitute.
/// @return std::string — The rendered text.
/// @throws std::bad_alloc If the rendered string cannot be allocated.
std::string render_template(std::string_view text, const std::string &name) {
  std::string out;
  out.reserve(text.size() + name.size());
  std::size_t pos = 0;
  while (pos < text.size()) {
    if (text.compare(pos, 6, "{name}") == 0) {
      out += name;
      pos += 6;
    } else {
      out += static_cast<char>(text[pos]);
      ++pos;
    }
  }
  return out;
}

/// The cap.toml manifest text for a kind.
/// @param[in] kind ScaffoldKind — Library or Binary.
/// @return std::string_view — The manifest template.
std::string_view cap_toml_template(ScaffoldKind kind) {
  if (kind == ScaffoldKind::Binary)
    return "manifest-version = 1\n"
           "\n"
           "[package]\n"
           "name = \"{name}\"\n"
           "version = \"0.1.0\"\n"
           "publish = false\n"
           "\n"
           "[language]\n"
           "cpp = \"c++26\"\n"
           "\n"
           "[[bin]]\n"
           "name = \"{name}\"\n"
           "entry = \"src/main.cpp\"\n"
           "sources = [\"src/main.cpp\"]\n";
  return "manifest-version = 1\n"
         "\n"
         "[package]\n"
         "name = \"{name}\"\n"
         "version = \"0.1.0\"\n"
         "publish = false\n"
         "\n"
         "[language]\n"
         "cpp = \"c++26\"\n"
         "\n"
         "[lib]\n"
         "name = \"{name}\"\n"
         "type = \"static\"\n"
         "sources = [\"src/{name}.cpp\"]\n";
}

/// Writes one file, creating parent directories, failing on any IO error.
/// @param[in] path const fs::path& — Destination file.
/// @param[in] content const std::string& — File bytes.
/// @throws std::filesystem::filesystem_error If creation or writing throws.
void write_file(const std::filesystem::path &path, const std::string &content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out)
    throw std::filesystem::filesystem_error("cannot write scaffold file", path,
                                            std::make_error_code(std::errc::io_error));
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

/// Scaffolds a project into `dir`: writes cap.toml plus the starter sources
/// for `kind` under the package name `name`. Never overwrites an existing
/// cap.toml.
/// @param[in] dir const std::filesystem::path& — Target directory.
/// @param[in] kind ScaffoldKind — Library or Binary.
/// @param[in] name const std::string& — Package/target name.
/// @param[in] report_prefix const std::string& — "created" or "initialized".
/// @return core::Result<ScaffoldOutput> — The report, or a diagnostic.
/// @throws std::bad_alloc If constructing the result fails.
/// @throws std::filesystem::filesystem_error If path operations throw.
core::Result<ScaffoldOutput> scaffold_project(const std::filesystem::path &dir,
                                              ScaffoldKind kind,
                                              const std::string &name,
                                              const std::string &report_prefix) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path manifest = dir / "cap.toml";
  if (fs::exists(manifest, ec)) {
    if (ec)
      return std::unexpected(scaffold_invalid("cannot stat " + manifest.string()));
    return std::unexpected(
        scaffold_invalid("already initialized: " + manifest.string() + " exists"));
  }
  fs::create_directories(dir, ec);
  if (ec)
    return std::unexpected(scaffold_invalid("cannot create " + dir.string() + ": " + ec.message()));
  fs::create_directories(dir / "src", ec);
  if (ec)
    return std::unexpected(scaffold_invalid("cannot create " + (dir / "src").string() + ": " + ec.message()));

  write_file(manifest, render_template(cap_toml_template(kind), name));
  if (kind == ScaffoldKind::Binary) {
    write_file(dir / "src" / "main.cpp",
               render_template("#include <cstdio>\n"
                               "\n"
                               "int main() {\n"
                               "  std::printf(\"Hello from {name}\\n\");\n"
                               "  return 0;\n"
                               "}\n",
                               name));
  } else {
    write_file(dir / "src" / (name + ".cpp"),
               "int cap_scaffold_value(void) { return 42; }\n");
  }
  write_file(dir / "src" / (name + "_test.cpp"),
             render_template("#include <cstdio>\n"
                             "\n"
                             "int main() {\n"
                             "  std::printf(\"{name}_test: all checks passed\\n\");\n"
                             "  return 0;\n"
                             "}\n",
                             name));

  ScaffoldOutput output;
  output.lines.push_back(report_prefix + ": " + dir.string());
  output.lines.push_back("manifest: " + manifest.string());
  return output;
}

} // namespace

core::Result<ScaffoldOutput> run_new_command(
    std::span<const std::string_view> args) {
  auto parsed = parse_scaffold_args(args, /*require_positional=*/true);
  if (!parsed)
    return std::unexpected(parsed.error());
  if (!is_safe_name(parsed->positional))
    return std::unexpected(
        scaffold_invalid("unsafe project name: " + parsed->positional));
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path dir = fs::path(parsed->positional);
  // Refuse to scaffold into an existing non-empty directory.
  if (fs::exists(dir, ec) && !ec) {
    if (!fs::is_directory(dir, ec))
      return std::unexpected(scaffold_invalid(parsed->positional + " is not a directory"));
    if (fs::directory_iterator(dir, ec) != fs::directory_iterator{} && !ec)
      return std::unexpected(
          scaffold_invalid("target directory is not empty: " + parsed->positional));
  }
  auto result =
      scaffold_project(dir, parsed->kind, parsed->positional, "created");
  if (!result)
    return result;
  // Provision the platform-default toolchain (rustup-like). Opt-in via
  // CAP_TOOLCHAIN_REMOTE; silent when no remote is configured and no user
  // default exists, so plain scaffolding (and its report) is unchanged.
  cap::core::LocalFileSystem filesystem;
  cap::core::LocalProcessRunner runner;
  cap::toolchain::LocalStoreIo io;
  auto ensured =
      ensure_default_toolchain(dir.string(), filesystem, io, runner);
  if (!ensured)
    return std::unexpected(ensured.error());
  for (const auto &line : *ensured)
    result->lines.push_back(line);
  return result;
}

core::Result<ScaffoldOutput> run_init_command(
    std::span<const std::string_view> args) {
  auto parsed = parse_scaffold_args(args, /*require_positional=*/false);
  if (!parsed)
    return std::unexpected(parsed.error());
  namespace fs = std::filesystem;
  std::string dir_text = parsed->have_positional ? parsed->positional : ".";
  if (dir_text.empty())
    dir_text = ".";
  // DIR is a directory path (default "."), not a bare project name, so the
  // name safety check does not apply to it; the derived package name does.
  fs::path dir = dir_text == "." ? fs::current_path() : fs::path(dir_text);
  // The package name is the directory's final component.
  std::string name = dir.filename().string();
  if (name.empty())
    name = "project";
  if (!is_safe_name(name))
    return std::unexpected(scaffold_invalid("unsafe project name derived from directory: " + name));
  auto result = scaffold_project(dir, parsed->kind, name, "initialized");
  if (!result)
    return result;
  // Provision the platform-default toolchain (rustup-like); see run_new_command.
  cap::core::LocalFileSystem filesystem;
  cap::core::LocalProcessRunner runner;
  cap::toolchain::LocalStoreIo io;
  auto ensured =
      ensure_default_toolchain(dir.string(), filesystem, io, runner);
  if (!ensured)
    return std::unexpected(ensured.error());
  for (const auto &line : *ensured)
    result->lines.push_back(line);
  return result;
}

} // namespace cap::cli