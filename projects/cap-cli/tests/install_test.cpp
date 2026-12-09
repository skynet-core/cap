// cap-cli install command test (G4 Fixture 5): `cap install` publishes
// the built binary into <root>/bin/<name>; the installed file is
// byte-identical to the built artifact and runs. Root precedence
// (--root → CAP_INSTALL_ROOT → $HOME/.local), the no-binaries note and
// the non-regular-destination rejection are covered too.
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
import cap.core.process;
import cap.cli.install_command;
import cap.cli.standalone;

namespace {
namespace fs = std::filesystem;

/// Write fixture text to path, asserting that the operation succeeds.
/// @param[in] path const fs::path& — Destination fixture file.
/// @param[in] text const std::string& — Bytes to write.
/// @return void — No value.
/// @throws std::exception If stream construction or allocation fails.
void write(const fs::path &path, const std::string &text) {
  std::ofstream out(path);
  assert(out);
  out << text;
  assert(out);
}

/// Read fixture bytes from path, asserting that the file opens.
/// @param[in] path const fs::path& — Fixture file to read.
/// @return std::string — Owned contents.
/// @throws std::exception If stream construction or allocation fails.
std::string read(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);
  assert(in);
  return {std::istreambuf_iterator<char>(in), {}};
}

/// The fixture package manifest (one binary target).
/// @return std::string — Owned manifest text.
/// @throws std::bad_alloc If constructing the text fails.
std::string manifest() {
  return "manifest-version = 1\n[package]\nname = \"example\"\n"
         "version = \"1\"\n"
         "\n[[bin]]\nname = \"hello\"\nentry = \"main.cpp\"\n";
}

/// The fixture library-only package manifest.
/// @return std::string — Owned manifest text.
/// @throws std::bad_alloc If constructing the text fails.
std::string lib_manifest() {
  return "manifest-version = 1\n[package]\nname = \"example\"\n"
         "version = \"1\"\n"
         "\n[lib]\nname = \"core\"\ntype = \"static\"\n"
         "sources = [\"main.cpp\"]\n";
}
} // namespace

/// Exercise install publication, precedence and failure rules.
/// @param[in] argc int — Argument count; must equal four.
/// @param[in] argv char** — Program name, C compiler, C++ compiler, ar.
/// @return int — Zero when all assertions pass; assertion failure aborts.
/// @throws std::exception If filesystem, IO or allocation operations fail.
int main(int argc, char **argv) {
  assert(argc == 4);
  const std::string cc = argv[1], cxx = argv[2], ar = argv[3];

  std::string scratch =
      (fs::temp_directory_path() / "cap-install-test-XXXXXX").string();
  assert(::mkdtemp(scratch.data()));
  const fs::path root = scratch;
  const fs::path pkg = root / "package", build = root / "build";
  fs::create_directories(pkg);
  fs::create_directories(build);
  write(pkg / "main.cpp",
        "#include <cstdio>\n"
        "int main() { std::printf(\"hello install\\n\"); return 0; }\n");
  write(pkg / "cap.toml", manifest());

  // Run one install request; args kept alive through the call.
  /// @param[in] extra std::vector<std::string> — Leading tokens.
  /// @return cap::core::Result<cap::cli::InstallCommandOutput> — Report.
  auto call = [&](std::vector<std::string> extra) {
    std::vector<std::string> args = std::move(extra);
    args.insert(args.end(), {"--cc", cc, "--cxx", cxx, "--ar", ar,
                             "--manifest-path", (pkg / "cap.toml").string(),
                             "--build-root", build.string()});
    std::vector<std::string_view> views(args.begin(), args.end());
    return cap::cli::run_install_command(views);
  };

  // 1. Fixture 5 happy path: --root wins; installed file is
  //    byte-identical, executable and runs.
  const fs::path install_root = root / "install-root";
  // Build once through the same pipeline to learn the artifact identity.
  std::vector<std::string> build_args{"--cc",
                                      cc,
                                      "--cxx",
                                      cxx,
                                      "--ar",
                                      ar,
                                      "--manifest-path",
                                      (pkg / "cap.toml").string(),
                                      "--build-root",
                                      build.string()};
  std::vector<std::string_view> build_views(build_args.begin(),
                                            build_args.end());
  auto baseline = cap::cli::run_standalone(build_views);
  assert(baseline && baseline->built.size() == 1);
  if (!baseline || baseline->built.size() != 1)
    return 3;
  assert(baseline->built[0].name == "hello" && !baseline->built[0].library);
  auto result = call({"--standalone", "--root", install_root.string()});
  assert(result);
  if (!result) {
    std::fprintf(stderr, "install failed: %s\n",
                 result.error().message.c_str());
    return 1;
  }
  assert(result->lines.size() == 1);
  const fs::path installed = install_root / "bin" / "hello";
  assert(result->lines[0] == "installed: " + installed.string());
  assert(fs::is_regular_file(installed));
  assert((fs::status(installed).permissions() &
          fs::perms::owner_exec) == fs::perms::owner_exec);
  // Byte-identical to the same build's artifact (Fixture 5 observable;
  // the amendment's sources field — robust under instrumented builds).
  assert(result->sources.size() == 1);
  assert(read(installed) == read(result->sources[0]));
  // The installed executable runs.
  cap::core::LocalProcessRunner runner;
  cap::core::ProcessSpec spec;
  spec.argv = {installed.string()};
  auto ran = runner.run(spec);
  assert(ran && ran->exit_code == 0 &&
         ran->stdout_text.find("hello install") != std::string::npos);
  // No staging leftovers.
  for (const auto &entry : fs::directory_iterator(install_root))
    assert(entry.path().filename().string() == "bin");

  // 2. Rebuild-then-install is idempotent (cache hit) and replaces the
  //    regular destination.
  auto again = call({"--root", install_root.string()});
  assert(again && again->lines.size() == 1);
  assert(fs::is_regular_file(installed));

  // 3. Root precedence: CAP_INSTALL_ROOT, then $HOME/.local.
  const fs::path env_root = root / "env-root";
  assert(setenv("CAP_INSTALL_ROOT", env_root.string().c_str(), 1) == 0);
  auto env_result = call({"--standalone"});
  assert(env_result &&
         env_result->lines[0] == "installed: " +
                                     (env_root / "bin" / "hello").string());
  assert(fs::is_regular_file(env_root / "bin" / "hello"));
  unsetenv("CAP_INSTALL_ROOT");
  const fs::path home = root / "home";
  fs::create_directories(home);
  assert(setenv("HOME", home.string().c_str(), 1) == 0);
  auto home_result = call({"--standalone"});
  assert(home_result &&
         home_result->lines[0] == "installed: " +
                                      (home / ".local" / "bin" / "hello")
                                          .string());
  assert(fs::is_regular_file(home / ".local" / "bin" / "hello"));
  unsetenv("HOME");

  // 4. No binaries: the lib-only package reports the note, exits zero.
  write(pkg / "cap.toml", lib_manifest());
  const fs::path lib_root = root / "lib-root";
  auto lib_result = call({"--root", lib_root.string()});
  assert(lib_result && lib_result->lines.size() == 1 &&
         lib_result->lines[0] == "(no installable binaries)");
  write(pkg / "cap.toml", manifest());

  // 5. A non-regular destination fails closed, before any publication.
  const fs::path blocked_root = root / "blocked-root";
  fs::create_directories(blocked_root / "bin" / "hello");
  auto blocked = call({"--root", blocked_root.string()});
  assert(!blocked);
  if (blocked) {
    std::fprintf(stderr, "blocked destination was accepted\n");
    return 2;
  }
  assert(blocked.error().code == cap::core::ErrorCode::invalid_input);
  assert(fs::is_directory(blocked_root / "bin" / "hello"));

  // 6. Unknown flags fail closed.
  auto unknown = call({"--wat"});
  assert(!unknown &&
         unknown.error().code == cap::core::ErrorCode::invalid_input);

  // 7. G5 coverage lift: the install-specific flag-validation edges, the
  //    --help pass-through, the no-root resolution failure, duplicate
  //    install names across members, and a failing bin-directory creation.
  {
    auto repeated_standalone = call({"--standalone", "--standalone"});
    assert(!repeated_standalone &&
           repeated_standalone.error().message.find(
               "repeated flag: --standalone") != std::string::npos);

    auto repeated_root =
        call({"--root", root.string(), "--root", root.string()});
    assert(!repeated_root &&
           repeated_root.error().message.find("repeated flag: --root") !=
               std::string::npos);

    auto empty_root = call({"--root", ""});
    assert(!empty_root &&
           empty_root.error().message.find("missing or invalid value: --root") !=
               std::string::npos);

    // --root with no value at all (direct call; the `call` helper always
    // appends tool arguments, which would be consumed as the value).
    const std::vector<std::string_view> bare_root{"--root"};
    auto bare = cap::cli::run_install_command(bare_root);
    assert(!bare &&
           bare.error().message.find("missing or invalid value: --root") !=
               std::string::npos);

    // --help passes through to the build's help text; nothing installs.
    const std::vector<std::string_view> help_only{"--help"};
    auto help = cap::cli::run_install_command(help_only);
    assert(help && help->lines.size() == 1 &&
           help->lines[0].find("--cc") != std::string::npos);

    // No install root: no --root, no CAP_INSTALL_ROOT, no HOME.
    unsetenv("CAP_INSTALL_ROOT");
    unsetenv("HOME");
    auto no_root = call({"--standalone"});
    assert(!no_root &&
           no_root.error().message.find("no install root") !=
               std::string::npos);

    // Duplicate install names across members fail closed before staging.
    const fs::path dup_ws = root / "dup-ws";
    for (const char *member : {"a", "b"}) {
      fs::create_directories(dup_ws / member);
      write(dup_ws / member / "cap.toml",
            std::string("manifest-version = 1\n\n[package]\nname = \"pkg-") +
                member + "\"\nversion = \"0.1.0\"\n\n"
                "[[bin]]\nname = \"dup\"\nentry = \"main.cpp\"\n"
                "sources = [\"main.cpp\"]\n");
      write(dup_ws / member / "main.cpp", "int main() { return 0; }\n");
    }
    write(dup_ws / "cap.toml",
          "manifest-version = 1\n\n[workspace]\nmembers = [\"a\", \"b\"]\n"
          "resolver = \"1\"\n");
    const std::vector<std::string> dup_args{
        "--standalone", "--workspace", "--root", (root / "dup-install").string(),
        "--cc",         cc,                    "--cxx",
        cxx,             "--ar",                ar,
        "--manifest-path", (dup_ws / "cap.toml").string(),
        "--build-root",    (root / "dup-build").string()};
    std::vector<std::string_view> dup_views(dup_args.begin(), dup_args.end());
    fs::create_directories(root / "dup-build");  // build roots must pre-exist
    auto dup = cap::cli::run_install_command(dup_views);
    assert(!dup &&
           dup.error().message.find("duplicate install name") !=
               std::string::npos);

    // A failing bin-directory creation fails closed (root under a file).
    const fs::path blocker = root / "blocker";
    write(blocker, "not a directory\n");
    auto bad_bin_dir = call({"--root", (blocker / "sub").string()});
    assert(!bad_bin_dir &&
           bad_bin_dir.error().message.find(
               "cannot create install bin directory") != std::string::npos);
  }

  fs::remove_all(root);
  std::printf("cap-cli: install command checks passed\n");
  return 0;
}
