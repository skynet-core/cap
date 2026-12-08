// cap-test runner test (G4 Fixture 4): discovery (plain + platform-
// suffixed + nested + skips + alias rejection) and build/run reporting
// (pass, fail, build failure does not stop the others), over a local
// fixture workspace with the real toolchain.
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
import cap.core.filesystem;
import cap.core.process;
import cap.test;
import cap.workspace;

namespace fs = std::filesystem;

namespace {

/// Writes one fixture file with exact bytes.
/// @param[in] path Destination path.
/// @param[in] content Exact file content.
void write_file(const fs::path &path, std::string_view content) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

/// A passing test binary.
constexpr std::string_view k_pass_source =
    "#include <cstdio>\n"
    "int main() { std::printf(\"ok\\n\"); return 0; }\n";

/// A failing test binary.
constexpr std::string_view k_fail_source =
    "int main() { return 1; }\n";

/// A source that cannot compile.
constexpr std::string_view k_broken_source = "this is not c++;\n";

} // namespace

int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string cxx = argv[1];
  cap::core::LocalFileSystem filesystem;

  std::string scratch =
      (fs::temp_directory_path() / "cap-test-runner-XXXXXX").string();
  assert(::mkdtemp(scratch.data()) != nullptr);
  const fs::path root = scratch;

  // Fixture workspace: lib member + app member with the full grammar.
  write_file(root / "cap.toml",
             "manifest-version = 1\n\n[workspace]\nmembers = [\"lib\", "
             "\"app\"]\n");
  write_file(root / "lib" / "cap.toml",
             "manifest-version = 1\n\n[package]\nname = \"fixture-lib\"\n"
             "version = \"0.1.0\"\n");
  write_file(root / "lib" / "core_test.cpp", k_pass_source);
  write_file(root / "app" / "cap.toml",
             "manifest-version = 1\n\n[package]\nname = \"fixture-app\"\n"
             "version = \"0.1.0\"\n");
  write_file(root / "app" / "first_test.cpp", k_pass_source);
  write_file(root / "app" / "second_fail_test.cpp", k_fail_source);
  write_file(root / "app" / "third_test_linux.cpp", k_pass_source);
  write_file(root / "app" / "fourth_test_amd64.cpp", k_pass_source);
  write_file(root / "app" / "skipme_test_windows.cpp", k_pass_source);
  write_file(root / "app" / "skipme_test_arm64.cpp", k_pass_source);
  write_file(root / "app" / "normal.cpp", "int normal() { return 0; }\n");
  write_file(root / "app" / "sub" / "nested_test.cpp", k_pass_source);
  write_file(root / "app" / "broken_test.cpp", k_broken_source);

  auto loaded = cap::workspace::load_workspace(root.string(), filesystem);
  if (!loaded) {
    std::fprintf(stderr, "workspace load failed: %s\n",
                 loaded.error().message.c_str());
    return 2;
  }

  // Discovery: member order, then bytewise path order; platform skips
  // and non-test sources excluded.
  auto discovered = cap::test::discover_tests(*loaded, filesystem);
  if (!discovered) {
    std::fprintf(stderr, "discovery failed: %s\n",
                 discovered.error().message.c_str());
    return 3;
  }
  assert(discovered->size() == 7);
  const std::vector<std::string> expected_order{
      "fixture-lib/core_test",
      "fixture-app/broken_test",
      "fixture-app/first_test",
      "fixture-app/fourth_test_amd64",
      "fixture-app/second_fail_test",
      "fixture-app/nested_test",
      "fixture-app/third_test_linux"};
  for (std::size_t i = 0; i < discovered->size(); ++i) {
    const std::string qualified =
        (*discovered)[i].member + "/" + (*discovered)[i].name;
    if (qualified != expected_order[i]) {
      std::fprintf(stderr, "discovery order [%zu]: got %s, want %s\n", i,
                   qualified.c_str(), expected_order[i].c_str());
      return 4;
    }
  }

  // Run: pass/fail reporting; the broken test fails without stopping
  // the others.
  const fs::path build_dir = root / ".cap";
  cap::core::LocalProcessRunner runner;
  auto results = cap::test::run_tests(*loaded, cxx, build_dir.string(),
                                      filesystem, runner);
  if (!results) {
    std::fprintf(stderr, "run_tests failed: %s\n",
                 results.error().message.c_str());
    return 5;
  }
  assert(results->size() == 7);
  const auto find = [&](std::string_view name) {
    for (const auto &result : *results)
      if (result.name == name)
        return &result;
    return static_cast<const cap::test::TestResult *>(nullptr);
  };
  const auto *core = find("core_test");
  const auto *first = find("first_test");
  const auto *second = find("second_fail_test");
  const auto *third = find("third_test_linux");
  const auto *fourth = find("fourth_test_amd64");
  const auto *nested = find("nested_test");
  const auto *broken = find("broken_test");
  assert(core && first && second && third && fourth && nested && broken);
  if (!core || !first || !second || !third || !fourth || !nested ||
      !broken)
    return 6;
  assert(core->passed && core->output.find("ok") != std::string::npos);
  assert(first->passed && first->output.find("ok") != std::string::npos);
  assert(third->passed);
  assert(fourth->passed);
  assert(nested->passed);
  assert(!second->passed);
  assert(!broken->passed); // build failure: a result, not a stop
  assert(!broken->output.empty());
  for (const auto &result : *results)
    if (result.passed)
      assert(fs::is_regular_file(result.binary));

  // Alias rejection: a symlinked test file fails discovery closed. The
  // fixture lives in its own scratch: the workspace loader walks up for
  // manifests, so a second workspace cannot nest inside the first.
  {
    std::string alias_scratch =
        (fs::temp_directory_path() / "cap-test-alias-XXXXXX").string();
    assert(::mkdtemp(alias_scratch.data()) != nullptr);
    const fs::path alias_root = alias_scratch;
    write_file(alias_root / "cap.toml",
               "manifest-version = 1\n\n[workspace]\nmembers = [\"app\"]\n");
    write_file(alias_root / "app" / "cap.toml",
               "manifest-version = 1\n\n[package]\nname = \"alias-app\"\n"
               "version = \"0.1.0\"\n");
    write_file(alias_root / "real_test.cpp", k_pass_source);
    ::symlink((alias_root / "real_test.cpp").c_str(),
              (alias_root / "app" / "alias_test.cpp").c_str());
    auto alias_ws =
        cap::workspace::load_workspace(alias_root.string(), filesystem);
    if (!alias_ws) {
      std::fprintf(stderr, "alias workspace load failed: %s\n",
                   alias_ws.error().message.c_str());
      return 7;
    }
    auto alias_discovered =
        cap::test::discover_tests(*alias_ws, filesystem);
    assert(!alias_discovered);
    if (alias_discovered) {
      std::fprintf(stderr, "aliased test was accepted\n");
      return 8;
    }
    assert(alias_discovered.error().code ==
           cap::core::ErrorCode::invalid_input);
  }

  fs::remove_all(root);
  std::printf("cap-test runner: all checks passed\n");
  return 0;
}
