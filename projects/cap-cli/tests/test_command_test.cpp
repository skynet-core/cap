// cap-cli test command test (G4 Fixture 4 CLI entry): run_test_command's
// wrapper logic — argument parsing/validation, manifest-path root
// resolution, PASS/FAIL rendering and the all_passed exit-code source —
// over real fixture workspaces. The underlying cap::test::run_tests is
// covered by projects/cap-test/tests/runner_test.cpp; this test closes
// the CLI wrapper's coverage gap (it was 0%).
// NOTE: includes precede module imports (TSan requirement).
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

import cap.core.diagnostic;
import cap.cli.test_command;

namespace {
namespace fs = std::filesystem;

/// Writes one fixture file, creating parent directories.
/// @param[in] path Destination path.
/// @param[in] content Exact file content.
/// @return void — No value.
/// @throws std::exception If stream construction or allocation fails.
void write_file(const fs::path &path, std::string_view content) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  assert(out);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  assert(out);
}

/// A workspace root manifest listing one member.
/// @return std::string — Owned manifest text.
/// @throws std::bad_alloc If constructing the text fails.
std::string workspace_manifest() {
  return "manifest-version = 1\n\n[workspace]\nmembers = [\"app\"]\n";
}

/// The app member package manifest.
/// @return std::string — Owned manifest text.
/// @throws std::bad_alloc If constructing the text fails.
std::string app_manifest() {
  return "manifest-version = 1\n\n[package]\nname = \"fixture-app\"\n"
         "version = \"0.1.0\"\n";
}

/// A passing test source (exit zero).
constexpr std::string_view k_pass = "int main() { return 0; }\n";
/// A failing test source (non-zero exit).
constexpr std::string_view k_fail = "int main() { return 1; }\n";

/// Invokes run_test_command with owned arguments.
/// @param[in] args std::vector<std::string> — Tokens after "test".
/// @return cap::core::Result<cap::cli::TestCommandOutput> — Report or
///         diagnostic.
/// @throws std::exception If argument views cannot be built.
cap::core::Result<cap::cli::TestCommandOutput> call(
    std::vector<std::string> args) {
  std::vector<std::string_view> views(args.begin(), args.end());
  return cap::cli::run_test_command(views);
}
} // namespace

/// Exercises the test command wrapper.
/// @param[in] argc int — Argument count; must equal two.
/// @param[in] argv char** — Program name and an absolute C++ compiler.
/// @return int — Zero when all assertions pass; assertion failure aborts.
/// @throws std::exception If filesystem, IO or allocation operations fail.
int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string cxx = argv[1];

  // Work from an empty directory so the no-flags case deterministically
  // discovers no project (cargo-UX #3: discovery walks up from the cwd).
  char tmpl[] = "/tmp/cap-test-cmd-cwd-XXXXXX";
  char *cwd = mkdtemp(tmpl);
  assert(cwd != nullptr);
  assert(chdir(cwd) == 0);

  // --- Argument validation (all fail before any workspace load). ---
  // No flags at all: parses, then fails discovering a project from the
  // working directory (--cxx is no longer required at parse time).
  auto r = call({});
  assert(!r && r.error().code == cap::core::ErrorCode::invalid_input);
  if (r)
    return 1;
  assert(r.error().message.find("no manifest found") != std::string::npos);

  r = call({"--cxx", "g++"}); // relative tool path
  assert(!r && r.error().message.find("absolute") != std::string::npos);

  r = call({"--cxx", cxx, "--wat"}); // unknown flag
  assert(!r && r.error().message.find("unknown flag") != std::string::npos);

  r = call({"--cxx", cxx, "--cxx", cxx}); // repeated flag
  assert(!r && r.error().message.find("repeated flag") != std::string::npos);

  r = call({"--cxx"}); // flag with no value
  assert(!r &&
         r.error().message.find("missing or invalid value") !=
             std::string::npos);

  // --- Fixture workspaces. ---
  std::string scratch =
      (fs::temp_directory_path() / "cap-test-cmd-XXXXXX").string();
  assert(::mkdtemp(scratch.data()) != nullptr);
  const fs::path root = scratch;

  // A passing workspace.
  const fs::path pass_ws = root / "pass";
  write_file(pass_ws / "cap.toml", workspace_manifest());
  write_file(pass_ws / "app" / "cap.toml", app_manifest());
  write_file(pass_ws / "app" / "ok_test.cpp", k_pass);

  // A failing workspace.
  const fs::path fail_ws = root / "fail";
  write_file(fail_ws / "cap.toml", workspace_manifest());
  write_file(fail_ws / "app" / "cap.toml", app_manifest());
  write_file(fail_ws / "app" / "bad_test.cpp", k_fail);

  // A workspace with no test targets.
  const fs::path empty_ws = root / "empty";
  write_file(empty_ws / "cap.toml", workspace_manifest());
  write_file(empty_ws / "app" / "cap.toml", app_manifest());
  write_file(empty_ws / "app" / "normal.cpp", "int normal() { return 0; }\n");

  // --- Passing run: all_passed true, a PASS line. ---
  r = call({"--cxx", cxx, "--manifest-path", (pass_ws / "cap.toml").string()});
  if (!r) {
    std::fprintf(stderr, "pass workspace failed: %s\n",
                 r.error().message.c_str());
    return 2;
  }
  assert(r->all_passed);
  assert(!r->lines.empty());
  bool saw_pass = false;
  for (const auto &line : r->lines)
    if (line.starts_with("PASS fixture-app/ok_test"))
      saw_pass = true;
  assert(saw_pass);

  // manifest-path may be the workspace directory instead of the file.
  r = call({"--cxx", cxx, "--manifest-path", pass_ws.string()});
  assert(r && r->all_passed);

  // --- Failing run: all_passed false, a FAIL line. ---
  r =
      call({"--cxx", cxx, "--manifest-path", (fail_ws / "cap.toml").string()});
  if (!r) {
    std::fprintf(stderr, "fail workspace errored: %s\n",
                 r.error().message.c_str());
    return 3;
  }
  assert(!r->all_passed);
  bool saw_fail = false;
  for (const auto &line : r->lines)
    if (line.starts_with("FAIL fixture-app/bad_test"))
      saw_fail = true;
  assert(saw_fail);

  // --- No-test-targets run: the note, all_passed true. ---
  r = call({"--cxx", cxx, "--manifest-path", (empty_ws / "cap.toml").string()});
  assert(r && r->all_passed && r->lines.size() == 1 &&
         r->lines[0] == "(no test targets)");

  // --- No --cxx flag, no config and no resolvable default: the
  //     not-configured diagnostic. Hermetic environment (empty store,
  //     no remote, no user default): with the M2+ platform-default
  //     fallback, "not configured" only surfaces when the default
  //     cannot be resolved, so the host's real store must not leak in. ---
  {
    const char *saved_home = getenv("HOME");
    const char *saved_store = getenv("CAP_TOOLCHAIN_STORE");
    const fs::path bare_home = root / "bare-home";
    fs::create_directories(bare_home);
    setenv("HOME", bare_home.string().c_str(), 1);
    setenv("CAP_TOOLCHAIN_STORE", (root / "empty-store").string().c_str(), 1);
    unsetenv("CAP_TOOLCHAIN_REMOTE");
    const fs::path noconf_ws = root / "noconf";
    write_file(noconf_ws / "cap.toml", workspace_manifest());
    write_file(noconf_ws / "app" / "cap.toml", app_manifest());
    write_file(noconf_ws / "app" / "ok_test.cpp", k_pass);
    r = call({"--manifest-path", noconf_ws.string()});
    assert(!r &&
           r.error().message.find("not configured") != std::string::npos);
    if (saved_home != nullptr)
      setenv("HOME", saved_home, 1);
    else
      unsetenv("HOME");
    if (saved_store != nullptr)
      setenv("CAP_TOOLCHAIN_STORE", saved_store, 1);
    else
      unsetenv("CAP_TOOLCHAIN_STORE");
  }

  // === --sanitizer: list parsing, enable+link, detection ===
  {
    // --- parse validation (before any workspace load) ---
    r = call({"--sanitizer", "bogus"});
    assert(!r && r.error().message.find("unknown --sanitizer") !=
                      std::string::npos);
    r = call({"--sanitizer", "address,"});
    assert(!r &&
           r.error().message.find("empty --sanitizer name") !=
               std::string::npos);
    r = call({"--sanitizer", "address", "--sanitizer", "undefined"});
    assert(!r && r.error().message.find("repeated flag") != std::string::npos);
    r = call({"--sanitizer"});
    assert(!r &&
           r.error().message.find("missing or invalid value") !=
               std::string::npos);

    // --- sanitizers enabled + linked: a clean suite passes with the
    //     annotation on every report line ---
    r = call({"--cxx", cxx, "--sanitizer", "address", "--manifest-path",
              pass_ws.string()});
    assert(r && r->all_passed);
    assert(!r->lines.empty() &&
           r->lines[0].find("[sanitizers: address]") != std::string::npos);

    // --- asan detects a heap overflow an unsanitized run would miss ---
    const fs::path san_ws = root / "sanitizer";
    write_file(san_ws / "cap.toml", workspace_manifest());
    write_file(san_ws / "app" / "cap.toml", app_manifest());
    write_file(san_ws / "app" / "overflow_test.cpp",
               "int main() {\n"
               "  int *p = new int[4];\n"
               "  p[4] = 1;\n"
               "  delete[] p;\n"
               "  return 0;\n"
               "}\n");
    r = call({"--cxx", cxx, "--sanitizer", "address", "--manifest-path",
              san_ws.string()});
    assert(r && !r->all_passed);
    bool saw_asan = false;
    for (const auto &line : r->lines)
      if (line.find("AddressSanitizer") != std::string::npos)
        saw_asan = true;
    assert(saw_asan);

    // --- undefined: -fno-sanitize-recover makes a signed-overflow UB
    //     report fail the test (46341*46341 > INT_MAX) ---
    write_file(san_ws / "app" / "overflow_test.cpp",
               "int main() {\n"
               "  volatile int n = 46341;\n"
               "  int r = n * n;\n"
               "  (void)r;\n"
               "  return 0;\n"
               "}\n");
    r = call({"--cxx", cxx, "--sanitizer", "undefined", "--manifest-path",
              san_ws.string()});
    assert(r && !r->all_passed);
  }

  fs::remove_all(root);
  std::printf("cap-cli: test command checks passed\n");
  return 0;
}
