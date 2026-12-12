#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <utility>

#include <signal.h>
#include <sys/types.h>
#include <unistd.h>

import cap.core.diagnostic;
import cap.core.process;
import cap.core.stop_token;

namespace {

/// Drives an operation awaitable to completion without a coroutine frame:
/// polls await_ready (the waiter thread publishes completion) and then takes
/// the result. The coroutine-suspension path delegates to the EventFlag
/// protocol proven cross-thread by sync_test/sync_stress; scheduler
/// integration exercises it with executor-owned frames in G3.
/// @param[in] awaiter Operation awaiter from run_async (moved in).
/// @return Result<ProcessResult> The operation result. Aborts after a 30 s
///         deadline so a stuck waiter fails loudly instead of hanging.
cap::core::Result<cap::core::ProcessResult> drive(auto awaiter) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!awaiter.await_ready()) {
    if (std::chrono::steady_clock::now() > deadline) {
      std::fprintf(stderr, "cap-core async test: operation timed out\n");
      std::abort();
    }
    std::this_thread::yield();
  }
  return awaiter.await_resume();
}

/// Builds a process spec with the given argv.
/// @param[in] args argv vector for the spec.
/// @return ProcessSpec Spec with only argv set.
cap::core::ProcessSpec make_spec(std::vector<std::string> args) {
  cap::core::ProcessSpec spec;
  spec.argv = std::move(args);
  return spec;
}

/// True when the process still exists but is a zombie: it already received
/// the group signal (SIGKILL cannot be caught or ignored) but init has not
/// reaped it yet. A container's pid 1 may not reap promptly; a zombie has
/// died, which is what the descendant-dies check verifies (a still-running
/// descendant — the group-kill bug this test guards — is neither a zombie
/// nor gone and keeps failing).
/// @param[in] pid pid_t — Process to inspect.
/// @return bool — True for a zombie; false when running, gone or unreadable.
bool is_zombie(pid_t pid) {
  std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
  if (!stat)
    return false;
  std::string line;
  std::getline(stat, line);
  // State is the field after the last ')' (comm may contain spaces/parens).
  const auto close = line.rfind(')');
  if (close == std::string::npos || close + 2 >= line.size())
    return false;
  return line[close + 2] == 'Z';
}

} // namespace

int main() {
  cap::core::LocalProcessRunner runner;

  // Basic run: stdout capture, exit code, false flags.
  {
    cap::core::StopToken stop;
    auto result = drive(runner.run_async(make_spec({"/bin/echo", "hello"}), stop));
    assert(result && result->exit_code == 0);
    assert(result->stdout_text == "hello\n");
    assert(!result->timed_out && !result->cancelled);
  }

  // Exit-code propagation.
  {
    cap::core::StopToken stop;
    auto result =
        drive(runner.run_async(make_spec({"/bin/sh", "-c", "exit 3"}), stop));
    assert(result && result->exit_code == 3);
  }

  // stdin passthrough and stderr capture.
  {
    cap::core::StopToken stop;
    auto spec = make_spec({"/bin/cat"});
    for (char c : {'p', 'i', 'p', 'e', 'd', '\n'})
      spec.stdin_bytes.push_back(static_cast<std::byte>(c));
    auto result = drive(runner.run_async(spec, stop));
    assert(result && result->exit_code == 0);
    assert(result->stdout_text == "piped\n");

    auto err_spec =
        make_spec({"/bin/sh", "-c", "echo err >&2; exit 0"});
    auto err_result = drive(runner.run_async(err_spec, stop));
    assert(err_result && err_result->exit_code == 0);
    assert(err_result->stderr_text == "err\n");
  }

  // Timeout: the group is killed and the result is marked timed_out.
  {
    cap::core::StopToken stop;
    auto spec = make_spec({"/bin/sleep", "30"});
    spec.timeout = std::chrono::milliseconds(150);
    auto result = drive(runner.run_async(spec, stop));
    assert(result && result->timed_out);
    assert(result->exit_code == -SIGKILL);
    assert(!result->cancelled);
  }

  // Stop cancels the operation and terminates the whole process group:
  // the child's descendant (backgrounded sleep) must die as well.
  {
    cap::core::StopToken stop;
    auto spec = make_spec({"/bin/sh", "-c", "sleep 30 & echo $!; sleep 30"});
    auto awaiter = runner.run_async(spec, stop);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    stop.request_stop();
    auto result = drive(awaiter);
    assert(result && result->cancelled);
    assert(result->exit_code == -SIGKILL);
    const long descendant = std::stol(result->stdout_text);
    assert(descendant > 1);
    bool gone = false;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
      if (::kill(static_cast<pid_t>(descendant), 0) < 0 && errno == ESRCH) {
        gone = true;
        break;
      }
      // Killed by the group signal but not yet reaped (a container's pid 1
      // may not reap): a zombie has died, which is what this verifies.
      if (is_zombie(static_cast<pid_t>(descendant))) {
        gone = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(gone);
  }

  // Stop requested before the operation: the first waiter tick cancels.
  {
    cap::core::StopToken stop;
    stop.request_stop();
    auto result =
        drive(runner.run_async(make_spec({"/bin/sleep", "30"}), stop));
    assert(result && result->cancelled);
    assert(result->exit_code == -SIGKILL);
  }

  // exec failure surfaces as a missing_resource diagnostic.
  {
    cap::core::StopToken stop;
    auto result = drive(
        runner.run_async(make_spec({"/cap-async-test-nonexistent"}), stop));
    assert(!result);
    assert(result.error().code == cap::core::ErrorCode::missing_resource);
  }

  // Invalid input surfaces immediately as invalid_input.
  {
    cap::core::StopToken stop;
    auto result = drive(runner.run_async(make_spec({}), stop));
    assert(!result);
    assert(result.error().code == cap::core::ErrorCode::invalid_input);
  }

  // cwd selection.
  {
    namespace fs = std::filesystem;
    const fs::path root =
        fs::temp_directory_path() / ("cap-async-cwd-" +
                                     std::to_string(::getpid()) + "-tmp");
    fs::create_directories(root);
    cap::core::StopToken stop;
    auto spec = make_spec({"/bin/pwd"});
    spec.cwd = fs::canonical(root).string();
    auto result = drive(runner.run_async(spec, stop));
    assert(result && result->exit_code == 0);
    assert(result->stdout_text == spec.cwd + "\n");
    fs::remove(root);
  }

  // Environment allowlist filtering.
  {
    ::setenv("CAP_ASYNC_MARKER", "1", 1);
    cap::core::StopToken stop;
    auto spec = make_spec({"/usr/bin/env"});
    spec.env_allowlist = {"PATH"};
    auto filtered = drive(runner.run_async(spec, stop));
    assert(filtered && filtered->stdout_text.find("CAP_ASYNC_MARKER") ==
                                 std::string::npos);
    auto spec2 = make_spec({"/usr/bin/env"});
    spec2.env_allowlist = {"PATH", "CAP_ASYNC_MARKER"};
    auto allowed = drive(runner.run_async(spec2, stop));
    assert(allowed && allowed->stdout_text.find("CAP_ASYNC_MARKER=1") !=
                              std::string::npos);
  }

  // Concurrent operations: three children in flight before any await.
  {
    cap::core::StopToken stop;
    auto a = runner.run_async(make_spec({"/bin/echo", "a"}), stop);
    auto b = runner.run_async(make_spec({"/bin/echo", "b"}), stop);
    auto c = runner.run_async(make_spec({"/bin/echo", "c"}), stop);
    auto ra = drive(std::move(a));
    auto rb = drive(std::move(b));
    auto rc = drive(std::move(c));
    assert(ra && ra->stdout_text == "a\n");
    assert(rb && rb->stdout_text == "b\n");
    assert(rc && rc->stdout_text == "c\n");
  }

  // Early completion: the child finished before the awaiter is driven
  // (await_ready fast path).
  {
    cap::core::StopToken stop;
    auto awaiter = runner.run_async(make_spec({"/bin/true"}), stop);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    auto result = drive(std::move(awaiter));
    assert(result && result->exit_code == 0);
  }

  std::printf("cap-core process async: all checks passed\n");
  return 0;
}
