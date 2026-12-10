// cap-cli scaffold command test: `cap new` / `cap init` create a project
// skeleton (cap.toml + starter sources) — binary or static library, library
// being the default — refuse to overwrite anything, and validate arguments.
// Pure local file generation; no compiler or network is required.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

#include <sys/stat.h>

import cap.core.diagnostic;
import cap.cli.scaffold;

namespace {
namespace fs = std::filesystem;

/// Read a file's bytes, asserting that it opens.
/// @param[in] path const fs::path& — File to read.
/// @return std::string — Owned contents.
/// @throws std::exception If stream construction fails.
std::string read(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);
  assert(in);
  return {std::istreambuf_iterator<char>(in), {}};
}

/// Invoke `cap new` with owned tokens.
/// @param[in] toks std::vector<std::string> — Arguments after "new".
/// @return cap::core::Result<cap::cli::ScaffoldOutput> — The command result.
cap::core::Result<cap::cli::ScaffoldOutput> run_new(std::vector<std::string> toks) {
  std::vector<std::string_view> views;
  views.reserve(toks.size());
  for (const auto &t : toks)
    views.emplace_back(t);
  return cap::cli::run_new_command(views);
}

/// Invoke `cap init` with owned tokens.
/// @param[in] toks std::vector<std::string> — Arguments after "init".
/// @return cap::core::Result<cap::cli::ScaffoldOutput> — The command result.
cap::core::Result<cap::cli::ScaffoldOutput> run_init(std::vector<std::string> toks) {
  std::vector<std::string_view> views;
  views.reserve(toks.size());
  for (const auto &t : toks)
    views.emplace_back(t);
  return cap::cli::run_init_command(views);
}
} // namespace

/// Exercise new/init scaffolding, defaults, safety and argument validation.
/// @return int — Zero when all assertions pass; assertion failure aborts.
/// @throws std::exception If filesystem, IO or allocation operations fail.
int main() {
  char tmpl[] = "/tmp/cap-scaffold-test-XXXXXX";
  char *root = mkdtemp(tmpl);
  assert(root != nullptr);
  assert(chdir(root) == 0);
  // Isolate HOME and clear CAP_TOOLCHAIN_REMOTE so the default-toolchain
  // orchestration (ensure_default_toolchain) is hermetic: it depends on
  // neither the host's ~/.cap/config.toml nor a configured remote. With no
  // remote and no user default, provisioning stays silent and the scaffold
  // report is exactly its two lines (created/initialized + manifest).
  char home_tmpl[] = "/tmp/cap-scaffold-home-XXXXXX";
  char *home_dir = mkdtemp(home_tmpl);
  assert(home_dir != nullptr);
  assert(setenv("HOME", home_dir, 1) == 0);
  unsetenv("CAP_TOOLCHAIN_REMOTE");

  // --- cap new --binary: binary skeleton ---
  auto r = run_new({"--binary", "proj"});
  assert(r.has_value());
  assert(r->lines.size() == 2);
  assert(fs::is_regular_file("proj/cap.toml"));
  assert(fs::is_regular_file("proj/src/main.cpp"));
  assert(fs::is_regular_file("proj/src/proj_test.cpp"));
  assert(read("proj/cap.toml").find("[[bin]]") != std::string::npos);
  assert(read("proj/cap.toml").find("name = \"proj\"") != std::string::npos);
  assert(read("proj/src/main.cpp").find("Hello from proj") != std::string::npos);

  // --- cap new with no kind: library is the default ---
  auto r2 = run_new({"libproj"});
  assert(r2.has_value());
  assert(fs::is_regular_file("libproj/src/libproj.cpp"));
  assert(fs::is_regular_file("libproj/src/libproj_test.cpp"));
  assert(read("libproj/cap.toml").find("[lib]") != std::string::npos);
  assert(read("libproj/cap.toml").find("type = \"static\"") != std::string::npos);

  // --- cap new --library: explicit library ---
  assert(run_new({"--library", "lib2"}).has_value());
  assert(read("lib2/cap.toml").find("[lib]") != std::string::npos);

  // --- cap new into an existing EMPTY directory is allowed ---
  assert(fs::create_directories("emptydir"));
  assert(run_new({"emptydir"}).has_value());
  assert(fs::is_regular_file("emptydir/cap.toml"));

  // --- cap new onto a NON-EMPTY target is refused ---
  auto e1 = run_new({"--binary", "proj"});
  assert(!e1.has_value());
  assert(e1.error().code == cap::core::ErrorCode::invalid_input);

  // --- cap new argument validation ---
  assert(!run_new({}).has_value());                            // missing NAME
  assert(!run_new({"--wat", "x"}).has_value());                // unknown flag
  assert(!run_new({"--binary", "--binary", "x"}).has_value()); // repeated flag
  assert(!run_new({"--binary", "--library", "x"}).has_value()); // conflict
  assert(!run_new({"a", "b"}).has_value());                    // extra positional
  assert(!run_new({"../escape"}).has_value());                 // unsafe name (path)

  // --- cap init DIR: name derives from the directory ---
  assert(run_init({"initdir"}).has_value());
  assert(fs::is_regular_file("initdir/cap.toml"));
  assert(read("initdir/cap.toml").find("name = \"initdir\"") != std::string::npos);
  assert(fs::is_regular_file("initdir/src/initdir_test.cpp"));
  // already-initialized is refused
  auto e2 = run_init({"initdir"});
  assert(!e2.has_value());
  assert(e2.error().code == cap::core::ErrorCode::invalid_input);

  // --- cap init with no DIR uses the cwd (default ".") ---
  assert(fs::create_directories("initdir2"));
  assert(chdir("initdir2") == 0);
  assert(run_init({"--binary"}).has_value());
  assert(fs::is_regular_file("cap.toml"));
  assert(fs::is_regular_file("src/main.cpp"));
  assert(read("cap.toml").find("[[bin]]") != std::string::npos);

  // --- cap init argument validation ---
  assert(!run_init({"a", "b"}).has_value());                  // extra positional
  assert(!run_init({"--binary", "--library"}).has_value());   // conflict
  assert(!run_init({"--wat"}).has_value());                   // unknown flag

  // --- error paths: repeated flags, unsafe names, IO refusals ---
  assert(!run_new({"--library", "--library", "x"}).has_value()); // repeated --library
  assert(!run_new({"."}).has_value());                           // "." is not a safe name
  assert(!run_new({".."}).has_value());                          // ".." is not a safe name
  assert(!run_new({""}).has_value());                            // empty name
  assert(!run_new({"a\\b"}).has_value());                        // backslash is not a safe name
  {
    std::ofstream out("afile", std::ios::binary); // a regular file, not a directory
    out << "x";
  }
  assert(!run_new({"afile"}).has_value());         // target exists but is not a directory
  assert(!run_new({"afile/sub"}).has_value());     // unsafe name: contains a path separator
  assert(fs::create_directories("rodir"));
  assert(chmod("rodir", 0555) == 0);
  assert(!run_new({"rodir"}).has_value());         // cannot create rodir/src (EACCES)
  assert(chmod("rodir", 0755) == 0);

  // --- target-directory creation failure (read-only working directory) ---
  assert(fs::create_directories("rocwd"));
  assert(chmod("rocwd", 0555) == 0);
  assert(chdir("rocwd") == 0);
  assert(!run_new({"newdir"}).has_value());        // cannot create newdir (EACCES)
  assert(chmod(".", 0755) == 0);                   // restore before leaving
  assert(chdir("..") == 0);

  // --- cap init: an empty DIR argument defaults to "." (the cwd) ---
  assert(fs::create_directories("initempty"));
  assert(chdir("initempty") == 0);
  assert(run_init({""}).has_value());
  assert(fs::is_regular_file("cap.toml"));
  // a package name derived from the directory must be safe
  assert(!run_init({"./-x"}).has_value());

  std::printf("cap-cli scaffold: all checks passed\n");
  return 0;
}