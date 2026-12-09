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

namespace {
/// The process-lifetime cancellation token for the build/install
/// commands (CONTRACTS.md "Frozen G4 slice — parallel build and
/// cancellation").
cap::core::StopToken g_stop;
/// Async-signal-safe handler: only the token's noexcept atomic store.
/// @param[in] int — Signal number, unused.
/// @return void — No value.
void request_stop(int) noexcept { g_stop.request_stop(); }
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
  if (argc >= 2 && std::string_view(argv[1]) == "test") {
    std::vector<std::string_view> args;
    for (int i = 2; i < argc; ++i)
      args.emplace_back(argv[i]);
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
    auto result = cap::cli::run_init_command(args);
    if (!result) {
      std::cerr << result.error().format() << '\n';
      return 1;
    }
    for (const auto &line : result->lines)
      std::cout << line << '\n';
    return 0;
  }
  if (argc < 2 || std::string_view(argv[1]) != "build") {
    cap::core::Diagnostic error;
    error.code = cap::core::ErrorCode::invalid_input;
    error.message = "expected build, test or install command";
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
