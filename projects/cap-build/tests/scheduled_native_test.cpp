// cap-build scheduled native execution test (CONTRACTS.md "Frozen G3
// slice — scheduled native execution"): a gated process runner proves
// the parallel admission observable (two independent compiles enter
// concurrently; a module import edge serializes producer before
// consumer) and the real toolchain builds correct artifacts under the
// schedule; a failing compile propagates its diagnostic.
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <expected>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

import cap.build.actions;
import cap.build.modules;
import cap.build.native_binary;
import cap.build.scheduler;
import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;

namespace {

/// Gated runner: every call blocks until the test releases it; entered
/// calls are then delegated to the local runner.
class GatedRunner final : public cap::core::IProcessRunner {
public:
  /// Wait until at least the requested number of calls have entered.
  /// @param[in] count std::size_t — Required number of entered calls.
  /// @return bool — False when the deadline expires.
  /// @throws std::system_error If synchronization fails.
  bool wait_for(std::size_t count) const {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(10),
                             [&] { return entered_ >= count; });
  }
  /// Release every entered and future call.
  /// @return void — Wakes waiting executor calls.
  /// @throws std::system_error If synchronization fails.
  void release() {
    std::lock_guard lock(mutex_);
    released_ = true;
    changed_.notify_all();
  }
  /// Number of calls entered so far.
  /// @return std::size_t — Count under the gate mutex.
  /// @throws std::system_error If synchronization fails.
  std::size_t count() const {
    std::lock_guard lock(mutex_);
    return entered_;
  }

  /// Block until released, then execute locally.
  /// @param[in] spec const cap::core::ProcessSpec& — Planned invocation.
  /// @return cap::core::Result<cap::core::ProcessResult> — Child result.
  /// @throws std::runtime_error On the gate deadline.
  cap::core::Result<cap::core::ProcessResult>
  run(const cap::core::ProcessSpec &spec) const override {
    std::unique_lock lock(mutex_);
    ++entered_;
    changed_.notify_all();
    if (!changed_.wait_for(lock, std::chrono::seconds(10),
                           [&] { return released_; }))
      throw std::runtime_error("gate deadline");
    lock.unlock();
    return local_.run(spec);
  }

private:
  /// std::mutex — Protects the gate state (test-only synchronization).
  mutable std::mutex mutex_;
  /// std::condition_variable — Coordinates entry and release.
  mutable std::condition_variable changed_;
  /// std::size_t — Number of entered calls.
  mutable std::size_t entered_ = 0;
  /// bool — Whether calls may complete.
  bool released_ = false;
  /// cap::core::LocalProcessRunner — Direct local executor.
  cap::core::LocalProcessRunner local_;
};

/// Verifies a path is a regular non-symlink file without reading it.
/// @param[in] path const std::string& — Artifact path to inspect.
/// @return cap::core::Status — Success or a missing-resource diagnostic.
/// @throws std::bad_alloc If diagnostic construction cannot allocate.
cap::core::Status check_regular(const std::string &path) {
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path, ec);
  if (ec || !std::filesystem::is_regular_file(status) ||
      std::filesystem::is_symlink(status)) {
    cap::core::Diagnostic diagnostic;
    diagnostic.code = cap::core::ErrorCode::missing_resource;
    diagnostic.message = path + ": expected regular non-symlink output";
    return std::unexpected(std::move(diagnostic));
  }
  return {};
}

/// Writes one fixture file with exact bytes.
/// @param[in] path Destination path.
/// @param[in] content Exact file content.
/// @return bool — True on success.
bool write_file(const std::filesystem::path &path,
                std::string_view content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  return static_cast<bool>(out);
}

} // namespace

int main(int argc, char **argv) {
  assert(argc == 4);
  const std::string cxx = argv[1], ar = argv[2], scratch = argv[3];
  cap::core::LocalFileSystem filesystem;
  const cap::build::ScheduleLimits wide{4, 8ULL << 30, 4, 2, 2};

  // 1. Parallel admission + correctness: three independent compiles +
  //    link; two compiles must enter concurrently before release.
  {
    const std::filesystem::path dir =
        std::filesystem::path(scratch) / "parallel";
    assert(std::filesystem::create_directory(dir));
    assert(write_file(dir / "value_a.c", "int value_a(void) { return 1; }\n"));
    assert(write_file(dir / "value_b.c", "int value_b(void) { return 2; }\n"));
    assert(write_file(dir / "main.c",
                      "#include <stdio.h>\n"
                      "int value_a(void);\nint value_b(void);\n"
                      "int main(void) { printf(\"scheduled: %d\\n\", "
                      "value_a() + value_b()); return 0; }\n"));

    cap::build::NativeBinaryRequest request;
    request.directory = dir.string();
    request.link_driver = cxx;
    request.executable = dir.string() + "/scheduled-app";
    request.compiles.push_back({cxx, dir.string(),
                                dir.string() + "/value_a.c",
                                dir.string() + "/value_a.o", "c17", {}, false});
    request.compiles.push_back({cxx, dir.string(),
                                dir.string() + "/value_b.c",
                                dir.string() + "/value_b.o", "c17", {}, false});
    request.compiles.push_back({cxx, dir.string(), dir.string() + "/main.c",
                                dir.string() + "/main.o", "c17", {}, false});

    GatedRunner gated;
    cap::build::NativeSchedule schedule{wide};
    std::optional<cap::core::Result<cap::build::NativeBinaryResult>> result;
    std::exception_ptr failure;
    std::jthread execution([&] {
      try {
        result = cap::build::run_native_binary(
            request, gated, filesystem, check_regular, &schedule);
      } catch (...) {
        failure = std::current_exception();
      }
    });
    if (!gated.wait_for(2)) {
      std::fprintf(stderr,
                   "parallel admission timed out; execution finished: %d\n",
                   static_cast<int>(result.has_value()));
      if (result && *result)
        std::fprintf(stderr, "unexpected success\n");
      else if (result)
        std::fprintf(stderr, "early error: %s | fix: %s\n",
                     (*result).error().message.c_str(),
                     (*result).error().remediation.c_str());
      gated.release();
      execution.join();
      return 9;
    }
    // A serial execution would show exactly one entered call; give a
    // broken schedule a bounded window to expose itself (all three
    // compiles may enter concurrently under the wide limits).
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    assert(gated.count() >= 2);
    gated.release();
    execution.join();
    assert(!failure);
    assert(result);
    if (!result || !*result) {
      std::fprintf(stderr, "scheduled binary failed: %s\n",
                   (*result).error().message.c_str());
      return 2;
    }
    assert(check_regular((*result)->executable).has_value());
    cap::core::LocalProcessRunner runner;
    cap::core::ProcessSpec spec;
    spec.argv = {(*result)->executable};
    spec.cwd = dir.string();
    spec.env_allowlist = {"PATH"};
    spec.timeout = std::chrono::seconds(30);
    auto ran = runner.run(spec);
    assert(ran && ran->exit_code == 0 &&
           ran->stdout_text == "scheduled: 3\n");
    if (!ran || ran->exit_code != 0 || ran->stdout_text != "scheduled: 3\n")
      return 3;
  }

  // 2. Module import edge: the consumer must not enter until the
  //    producer completed (the edge serializes them despite the wide
  //    schedule).
  {
    const std::filesystem::path dir =
        std::filesystem::path(scratch) / "modules";
    assert(std::filesystem::create_directory(dir));
    assert(write_file(dir / "producer.cppm",
                      "export module scheduled_fixture;\n"
                      "export int scheduled_value() { return 42; }\n"));
    assert(write_file(dir / "consumer.cppm",
                      "export module scheduled_consumer;\n"
                      "import scheduled_fixture;\n"
                      "export int consumer_value() { "
                      "return scheduled_value() + 1; }\n"));

    cap::build::NativeArchiveRequest request;
    request.directory = dir.string();
    request.archiver = ar;
    request.archive = dir.string() + "/libscheduled.a";
    request.compiles.push_back({cxx, dir.string(),
                                dir.string() + "/producer.cppm",
                                dir.string() + "/producer.o", "c++26", {},
                                true});
    request.compiles.push_back({cxx, dir.string(),
                                dir.string() + "/consumer.cppm",
                                dir.string() + "/consumer.o", "c++26", {},
                                true});
    request.workspace_modules = cap::build::ModuleMap{};

    cap::build::ScheduleLimits limits{4, 8ULL << 30, 4, 2, 2};
    cap::build::NativeSchedule schedule{limits};
    GatedRunner gated;
    std::optional<cap::core::Result<cap::build::NativeArchiveResult>> result;
    std::exception_ptr failure;
    std::jthread execution([&] {
      try {
        result = cap::build::run_native_archive(
            request, gated, filesystem, check_regular, &schedule);
      } catch (...) {
        failure = std::current_exception();
      }
    });
    // Only the producer may enter while the edge is unsatisfied.
    assert(gated.wait_for(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    assert(gated.count() == 1);
    gated.release();
    // After the producer completes, the consumer is admitted.
    assert(gated.wait_for(2));
    execution.join();
    assert(!failure);
    assert(result);
    if (!result || !*result) {
      std::fprintf(stderr, "scheduled modules failed: %s\n",
                   (*result).error().message.c_str());
      return 4;
    }
    assert(check_regular((*result)->archive).has_value());
    assert((*result)->compile_actions.size() == 2);
  }

  // 3. Failure propagation: a failing compile returns its diagnostic
  //    under the schedule (no success is ever reported).
  {
    const std::filesystem::path dir =
        std::filesystem::path(scratch) / "failure";
    assert(std::filesystem::create_directory(dir));
    assert(write_file(dir / "bad.c", "this is not valid c;\n"));

    cap::build::NativeBinaryRequest request;
    request.directory = dir.string();
    request.link_driver = cxx;
    request.executable = dir.string() + "/scheduled-bad";
    request.compiles.push_back({cxx, dir.string(), dir.string() + "/bad.c",
                                dir.string() + "/bad.o", "c17", {}, false});

    cap::build::ScheduleLimits limits{2, 8ULL << 30, 2, 1, 1};
    cap::build::NativeSchedule schedule{limits};
    GatedRunner gated;
    std::optional<cap::core::Result<cap::build::NativeBinaryResult>> result;
    std::jthread execution([&] {
      result = cap::build::run_native_binary(
          request, gated, filesystem, check_regular, &schedule);
    });
    assert(gated.wait_for(1));
    gated.release(); // the compile runs and fails; the report follows.
    execution.join();
    assert(result);
    assert(!*result);
    if (!*result)
      assert(!(*result).error().message.empty());
  }

  std::printf("cap-build scheduled: all checks passed\n");
  return 0;
}
