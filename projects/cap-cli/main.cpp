#include <csignal>
#include <iostream>
#include <span>
#include <string_view>
#include <vector>

import cap.core.diagnostic;
import cap.core.stop_token;
import cap.cli.standalone;
import cap.cli.test_command;
import cap.cli.install_command;
import cap.cli.scaffold;
import cap.cli.toolchain_command;

namespace {
/// The process-lifetime cancellation token for the build/install
/// commands (CONTRACTS.md "Frozen G4 slice — parallel build and
/// cancellation").
cap::core::StopToken g_stop;
/// Async-signal-safe handler: only the token's noexcept atomic store.
/// @param[in] int — Signal number, unused.
/// @return void — No value.
void request_stop(int) noexcept { g_stop.request_stop(); }

/// Global usage text printed by `cap --help`, `cap -h` and `cap help`
/// (cargo-UX #1). Lists every command and its supported options; build's
/// own detailed help remains `cap build --help`.
const char *const kCapUsage =
    "cap — CAP package manager and build engine (Linux x86-64)\n"
    "\n"
    "Usage: cap <command> [options]\n"
    "\n"
    "Commands:\n"
    "  build     Resolve, fetch, lock and build targets; emit compile_commands.json\n"
    "  run       Build one binary target, then run it (program args after --)\n"
    "  test      Discover, build and run *_test.cpp targets\n"
    "  install   Build, then publish the binaries to an install root\n"
    "  new       Create a new project directory (cap.toml + starter sources)\n"
    "  init      Scaffold a project into an existing directory\n"
    "  toolchain Manage the verified toolchain store (install/list)\n"
    "\n"
    "cap build options:\n"
    "  [--cc PATH] [--cxx PATH] [--ar PATH] Toolchain executables; else\n"
    "                                        [toolchain] in .cap/config.local.toml\n"
    "  --manifest-path PATH                 cap.toml or the project directory;\n"
    "                                        else discovered from the cwd\n"
    "  --build-root PATH                    Build directory (default .cap/build)\n"
    "  --workspace                          Build every workspace member\n"
    "  --package NAME                       Build one workspace member\n"
    "  --bin NAME                           Build one binary target\n"
    "  --lib                                Build the static-library target\n"
    "  --platform NAME[,NAME...]            Cross-compile for platforms\n"
    "                                       (default linux): windows,\n"
    "                                       freebsd, macos, wasm; a list\n"
    "                                       builds each in turn\n"
    "  --git PATH                           Git executable (git dependencies)\n"
    "  --curl PATH                          curl executable (downloads)\n"
    "  --registry-index PATH                Registry index (registry dependencies)\n"
    "  --help                               Build-command help\n"
    "\n"
    "cap test options:    [--cxx PATH] [--manifest-path PATH]  (cxx else from config)\n"
    "                     [--sanitizer address,undefined,...]  (enable+link sanitizers)\n"
    "cap run options:     <build options> [-- PROGRAM-ARGS...]  (build, then run\n"
    "                                          the single binary with ARGS)\n"
    "cap install options: --standalone [--root DIR], plus the build options above\n"
    "cap new options:     [--binary | --library] NAME   (library is the default)\n"
    "cap init options:    [--binary | --library] [DIR]  (library is the default)\n"
    "cap toolchain options: install <archive-dir> | list  [--store DIR] [--tar PATH] [--zstd PATH]\n";

/// Per-command usage printed by `cap <cmd> --help` / `-h` (cargo-UX #1
/// follow-up). build keeps its richer help inside cap.cli.standalone.
const char *const kTestUsage =
    "cap test — discover, build and run *_test.cpp targets\n"
    "\n"
    "Usage: cap test [--cxx PATH] [--manifest-path PATH]\n"
    "                [--sanitizer NAME[,NAME...]]\n"
    "\n"
    "  --cxx PATH            Absolute C++ compiler; else [toolchain] cxx in\n"
    "                        .cap/config.local.toml. Builds and runs each test\n"
    "  --manifest-path PATH  cap.toml or workspace directory to test; else\n"
    "                        discovered from the working directory\n"
    "  --sanitizer LIST      Comma-separated GCC/LLVM sanitizer list\n"
    "                        (address, undefined, thread, memory, leak):\n"
    "                        enabled AND linked on every test build;\n"
    "                        undefined also gets -fno-sanitize-recover so\n"
    "                        a UB report fails the test. Needs a toolchain\n"
    "                        with the sanitizer runtimes (system GCC/Clang;\n"
    "                        the M0 store bundle ships none).\n"
    "\n"
    "Tests are discovered by convention (*_test.cpp, platform-suffixed).\n"
    "Exits 0 only when every target passes.\n";
const char *const kRunUsage =
    "cap run — build one binary target, then run it\n"
    "\n"
    "Usage: cap run [<build options>] [-- PROGRAM-ARGS...]\n"
    "\n"
    "  <build options>  --cc/--cxx/--ar/--manifest-path/--build-root/... pass\n"
    "                   through to build (see 'cap build --help')\n"
    "  --               end of cap options; everything after is the\n"
    "                   program's argv\n"
    "\n"
    "Builds exactly like cap build, then runs the single resulting binary.\n"
    "The program sees PATH and HOME; its output is captured and printed,\n"
    "and cap run exits with the program's exit code. Several binary targets:\n"
    "select one with --bin NAME.\n";
const char *const kInstallUsage =
    "cap install — build, then publish binaries to an install root\n"
    "\n"
    "Usage: cap install [--standalone] [--root DIR] <build options>\n"
    "\n"
    "  --standalone      Install per ADR-0008 (self-contained placement)\n"
    "  --root DIR        Install prefix (default: CAP_INSTALL_ROOT, else ~/.local)\n"
    "  <build options>   --cc/--cxx/--ar/--manifest-path/... pass through to build\n"
    "\n"
    "Binaries are published to <root>/bin/<name>, each verified byte-identical\n"
    "to the built artifact.\n";
const char *const kNewUsage =
    "cap new — create a new project directory\n"
    "\n"
    "Usage: cap new [--binary | --library] NAME\n"
    "\n"
    "  --binary     Create an executable target ([[bin]] + src/main.cpp)\n"
    "  --library    Create a static-library target ([lib]); the default\n"
    "  NAME         Project directory + package name to create\n"
    "\n"
    "Fails if NAME exists and is non-empty. Writes cap.toml + starter sources\n"
    "(including a *_test.cpp that cap test discovers).\n";
const char *const kInitUsage =
    "cap init — scaffold a project into an existing directory\n"
    "\n"
    "Usage: cap init [--binary | --library] [DIR]\n"
    "\n"
    "  --binary     Create an executable target ([[bin]] + src/main.cpp)\n"
    "  --library    Create a static-library target ([lib]); the default\n"
    "  DIR          Directory to initialize (default: current directory)\n"
    "\n"
    "Fails if DIR already has a cap.toml. The package name derives from DIR's\n"
    "final component. Writes cap.toml + starter sources.\n";

/// True when any argument requests help (--help / -h).
/// @param[in] args std::span<const std::string_view> — Command arguments.
/// @return bool — Whether per-command help was requested.
bool wants_help(std::span<const std::string_view> args) {
  for (const auto &arg : args)
    if (arg == "--help" || arg == "-h")
      return true;
  return false;
}
} // namespace

/// Dispatch the build, test or install command and render help, paths or
/// a diagnostic.
/// @param[in] argc int — Number of process argument pointers.
/// @param[in] argv char** — Process arguments, valid through the call.
/// @return int — Zero on success, one on invalid command or build/test
/// failure.
/// @throws std::bad_alloc If constructing argument views or results fails.
/// @throws std::exception If a dependency throws an untranslated exception.
int main(int argc, char **argv) {
  if (argc >= 2 && (std::string_view(argv[1]) == "--help" ||
                    std::string_view(argv[1]) == "-h" ||
                    std::string_view(argv[1]) == "help")) {
    std::cout << kCapUsage;
    return 0;
  }
  if (argc >= 2 && std::string_view(argv[1]) == "test") {
    std::vector<std::string_view> args;
    for (int i = 2; i < argc; ++i)
      args.emplace_back(argv[i]);
    if (wants_help(args)) {
      std::cout << kTestUsage;
      return 0;
    }
    auto result = cap::cli::run_test_command(args);
    if (!result) {
      std::cerr << result.error().format() << '\n';
      return 1;
    }
    for (const auto &line : result->lines)
      std::cout << line << '\n';
    return result->all_passed ? 0 : 1;
  }
  if (argc >= 2 && std::string_view(argv[1]) == "install") {
    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);
    std::vector<std::string_view> args;
    for (int i = 2; i < argc; ++i)
      args.emplace_back(argv[i]);
    if (wants_help(args)) {
      std::cout << kInstallUsage;
      return 0;
    }
    auto result = cap::cli::run_install_command(args, &g_stop);
    if (!result) {
      std::cerr << result.error().format() << '\n';
      return 1;
    }
    for (const auto &line : result->lines)
      std::cout << line << '\n';
    return 0;
  }
  if (argc >= 2 && std::string_view(argv[1]) == "new") {
    std::vector<std::string_view> args;
    for (int i = 2; i < argc; ++i)
      args.emplace_back(argv[i]);
    if (wants_help(args)) {
      std::cout << kNewUsage;
      return 0;
    }
    auto result = cap::cli::run_new_command(args);
    if (!result) {
      std::cerr << result.error().format() << '\n';
      return 1;
    }
    for (const auto &line : result->lines)
      std::cout << line << '\n';
    return 0;
  }
  if (argc >= 2 && std::string_view(argv[1]) == "init") {
    std::vector<std::string_view> args;
    for (int i = 2; i < argc; ++i)
      args.emplace_back(argv[i]);
    if (wants_help(args)) {
      std::cout << kInitUsage;
      return 0;
    }
    auto result = cap::cli::run_init_command(args);
    if (!result) {
      std::cerr << result.error().format() << '\n';
      return 1;
    }
    for (const auto &line : result->lines)
      std::cout << line << '\n';
    return 0;
  }
  if (argc >= 2 && std::string_view(argv[1]) == "toolchain") {
    std::vector<std::string_view> args;
    for (int i = 2; i < argc; ++i)
      args.emplace_back(argv[i]);
    if (wants_help(args)) {
      std::cout << cap::cli::toolchain_help();
      return 0;
    }
    auto result = cap::cli::run_toolchain_command(args);
    if (!result) {
      std::cerr << result.error().format() << '\n';
      return 1;
    }
    for (const auto &line : result->lines)
      std::cout << line << '\n';
    return 0;
  }
  if (argc >= 2 && std::string_view(argv[1]) == "run") {
    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);
    std::vector<std::string_view> args;
    for (int i = 2; i < argc; ++i)
      args.emplace_back(argv[i]);
    // "--" separates build options from the program's argv: help is only
    // consulted before the separator (everything after it belongs to the
    // program, cargo-style).
    bool help = false;
    for (const auto &arg : args) {
      if (arg == "--")
        break;
      if (arg == "--help" || arg == "-h")
        help = true;
    }
    if (help) {
      std::cout << kRunUsage;
      return 0;
    }
    auto result = cap::cli::run_command(args, &g_stop);
    if (!result) {
      std::cerr << result.error().format() << '\n';
      return 1;
    }
    if (!result->stdout_text.empty())
      std::cout << result->stdout_text;
    if (!result->stderr_text.empty())
      std::cerr << result->stderr_text;
    // The program's exit code passes through (cargo run); a signal
    // termination maps to the shell convention 128+signum.
    return result->exit_code >= 0 ? result->exit_code : 128 - result->exit_code;
  }
  if (argc < 2 || std::string_view(argv[1]) != "build") {
    cap::core::Diagnostic error;
    error.code = cap::core::ErrorCode::invalid_input;
    error.message =
        "expected build, run, test, install, new, init or toolchain command; "
        "try 'cap --help'";
    std::cerr << error.format() << '\n';
    return 1;
  }
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  std::vector<std::string_view> args;
  for (int i = 2; i < argc; ++i)
    args.emplace_back(argv[i]);
  auto result = cap::cli::run_standalone(args, &g_stop);
  if (!result) {
    std::cerr << result.error().format() << '\n';
    return 1;
  }
  if (!result->help.empty())
    std::cout << result->help;
  else {
    for (const auto &artifact : result->artifacts)
      std::cout << "artifact: " << artifact << '\n';
    std::cout << "compdb: " << result->compdb << '\n';
  }
}
