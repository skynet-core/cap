#include <cassert>
#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <utility>
#include <vector>

import cap.toolchain.host;
import cap.core.process;
import cap.core.diagnostic;

namespace {
/// Scripted process adapter recording calls and returning queued replies.
struct Runner final : cap::core::IProcessRunner {
  /// Mutable call history required by the const interface method.
  mutable std::vector<cap::core::ProcessSpec> calls;
  /// Replies returned in call order.
  mutable std::vector<cap::core::Result<cap::core::ProcessResult>> replies;
  /// Index of the next queued reply.
  mutable std::size_t next = 0;

  /// Record a process specification and return its queued result.
  /// @param[in] spec const cap::core::ProcessSpec& — Process request to
  /// capture.
  /// @return cap::core::Result<cap::core::ProcessResult> — Next scripted reply.
  /// @throws std::out_of_range — If no reply remains; allocation exceptions
  ///         may escape while recording the call.
  cap::core::Result<cap::core::ProcessResult>
  run(const cap::core::ProcessSpec &spec) const override {
    calls.push_back(spec);
    return replies.at(next++);
  }
};

/// Explicit absolute tool paths used by deterministic probe tests.
cap::toolchain::HostTools tools{"/usr/bin/gcc", "/usr/bin/g++", "/usr/bin/ar"};
/// Create a successful scripted process result.
/// @param[in] out std::string — Standard output to own in the result.
/// @return cap::core::Result<cap::core::ProcessResult> — Exit-zero result.
/// @throws std::exception — If result storage allocation fails.
cap::core::Result<cap::core::ProcessResult> success(std::string out) {
  return cap::core::ProcessResult{0, std::move(out), {}, false};
}
/// Create a nonzero-exit scripted process result.
/// @param[in] code int — Exit status to report.
/// @param[in] err std::string — Optional standard error text.
/// @return cap::core::Result<cap::core::ProcessResult> — Result with status.
/// @throws std::exception — If result storage allocation fails.
cap::core::Result<cap::core::ProcessResult> exited(int code,
                                                   std::string err = {}) {
  return cap::core::ProcessResult{code, {}, std::move(err), false};
}
} // namespace

/// Exercise host probing contracts and run the explicit local GCC smoke.
/// @param[in] argc int — Argument count; either one (the pinned development
/// host toolchain is probed) or four.
/// @param[in] argv char** — When argc == 4, elements 1, 2 and 3 name the cc,
/// cxx and ar paths of the real toolchain to probe; other hosts (for
/// example the local verification runner) pass them explicitly.
/// @return int — Zero when all assertions pass; assertion failure terminates.
/// @throws std::exception — Test setup and local process operations may throw.
int main(int argc, char **argv) {
  // --- Platform detection + default toolchain mapping (pure logic) ---
  {
    const auto host = cap::toolchain::host_platform();
    assert(host.os == "linux" || host.os == "freebsd" ||
           host.os == "macos" || host.os == "windows" || host.os == "unknown");
    assert(host.arch == "x86_64" || host.arch == "aarch64" ||
           host.arch == "unknown");
    // Pure mapping: the platform-default rule (linux→gcc, freebsd/macos→
    // clang, windows→msvc).
    auto lin = cap::toolchain::default_toolchain_preference("linux", "x86_64");
    assert(lin.has_value());
    assert(lin->family == "gcc" && lin->target == "x86_64-linux-gnu");
    auto lin_arm =
        cap::toolchain::default_toolchain_preference("linux", "aarch64");
    assert(lin_arm.has_value());
    assert(lin_arm->family == "gcc" &&
           lin_arm->target == "aarch64-linux-gnu");
    auto fbd =
        cap::toolchain::default_toolchain_preference("freebsd", "x86_64");
    assert(fbd.has_value());
    assert(fbd->family == "clang" &&
           fbd->target == "x86_64-unknown-freebsd");
    auto mac =
        cap::toolchain::default_toolchain_preference("macos", "aarch64");
    assert(mac.has_value());
    assert(mac->family == "clang" && mac->target == "aarch64-apple-darwin");
    auto win =
        cap::toolchain::default_toolchain_preference("windows", "x86_64");
    assert(win.has_value());
    assert(win->family == "msvc" && win->target == "x86_64-pc-windows-msvc");
    // Unsupported architecture / unknown OS -> nullopt.
    assert(!cap::toolchain::default_toolchain_preference("linux", "riscv64")
               .has_value());
    assert(!cap::toolchain::default_toolchain_preference("plan9", "x86_64")
               .has_value());
    // A known host maps to a valid preference (sanity).
    if (host.os != "unknown" && host.arch != "unknown")
      assert(cap::toolchain::default_toolchain_preference(host.os, host.arch)
                 .has_value());
    // Cross-compilation platform vocabulary (cap build --platform):
    // linux is the host (no cross target); unknown names map to nullopt.
    assert(!cap::toolchain::platform_cross_target("linux").has_value());
    assert(!cap::toolchain::platform_cross_target("plan9").has_value());
    auto win_ct = cap::toolchain::platform_cross_target("windows");
    assert(win_ct.has_value());
    assert(win_ct->name == "windows" &&
           win_ct->triple == "x86_64-w64-windows-gnu");
    auto fbd_ct = cap::toolchain::platform_cross_target("freebsd");
    assert(fbd_ct.has_value() && fbd_ct->name == "freebsd" &&
           fbd_ct->triple == "x86_64-unknown-freebsd");
    auto mac_ct = cap::toolchain::platform_cross_target("macos");
    assert(mac_ct.has_value() && mac_ct->name == "macos" &&
           mac_ct->triple == "x86_64-apple-darwin");
    auto wasm_ct = cap::toolchain::platform_cross_target("wasm");
    assert(wasm_ct.has_value() && wasm_ct->name == "wasm" &&
           wasm_ct->triple == "wasm32-wasip1");
  }

  Runner runner;
  runner.replies = {success("x86_64-pc-linux-gnu\n"),
                    success("x86_64-pc-linux-gnu\n"), success("GNU ar\n")};
  auto probed = cap::toolchain::probe_host_toolchain(tools, runner);
  assert(probed && probed->host_triple == "x86_64-pc-linux-gnu");
  assert(runner.calls.size() == 3);
  assert((runner.calls[0].argv ==
          std::vector<std::string>{"/usr/bin/gcc", "-dumpmachine"}));
  assert((runner.calls[1].argv ==
          std::vector<std::string>{"/usr/bin/g++", "-dumpmachine"}));
  assert((runner.calls[2].argv ==
          std::vector<std::string>{"/usr/bin/ar", "--version"}));
  for (const auto &call : runner.calls) {
    assert(call.env_allowlist.empty());
    assert(call.timeout.count() == 10000);
  }

  Runner mismatched;
  mismatched.replies = {success("x86_64-linux-gnu\n"),
                        success("x86_64-pc-linux-gnu\n")};
  auto mismatch_result =
      cap::toolchain::probe_host_toolchain(tools, mismatched);
  assert(!mismatch_result);
  assert(mismatch_result.error().message.find("targets differ") !=
         std::string::npos);

  Runner malformed;
  malformed.replies = {success("x86_64-linux-gnu\nextra\n")};
  assert(!cap::toolchain::probe_host_toolchain(tools, malformed));

  Runner failed;
  cap::core::Diagnostic runner_error;
  runner_error.code = cap::core::ErrorCode::missing_resource;
  runner_error.message = "executable missing";
  failed.replies = {std::unexpected(runner_error)};
  auto failed_result = cap::toolchain::probe_host_toolchain(tools, failed);
  assert(!failed_result);
  assert(failed_result.error().code == cap::core::ErrorCode::missing_resource);
  assert(failed_result.error().message ==
         "C compiler target probe /usr/bin/gcc: executable missing");

  Runner timed_out;
  timed_out.replies = {cap::core::ProcessResult{-1, {}, {}, true}};
  auto timeout_result = cap::toolchain::probe_host_toolchain(tools, timed_out);
  assert(!timeout_result);
  assert(timeout_result.error().code == cap::core::ErrorCode::transient_io);
  assert(timeout_result.error().message.find("timed out") != std::string::npos);

  Runner archive_failed;
  archive_failed.replies = {success("x86_64-linux-gnu\n"),
                            success("x86_64-linux-gnu\n"),
                            exited(1, "missing ar")};
  assert(!cap::toolchain::probe_host_toolchain(tools, archive_failed));

  Runner archive_no_version;
  archive_no_version.replies = {success("x86_64-linux-gnu\n"),
                                success("x86_64-linux-gnu\n"), success("")};
  assert(!cap::toolchain::probe_host_toolchain(tools, archive_no_version));

  Runner invalid;
  assert(!cap::toolchain::probe_host_toolchain(
      {"gcc", "/usr/bin/g++", "/usr/bin/ar"}, invalid));
  assert(invalid.calls.empty());
  assert(!cap::toolchain::probe_host_toolchain(
      {"/usr/bin/gcc", "", "/usr/bin/ar"}, invalid));
  assert(!cap::toolchain::probe_host_toolchain(
      {"/usr/bin/gcc", "/usr/bin/g++", "relative/ar"}, invalid));
  assert(!cap::toolchain::probe_host_toolchain(
      {std::string("/usr/bin/gcc\0bad", 17), "/usr/bin/g++", "/usr/bin/ar"},
      invalid));
  assert(invalid.calls.empty());

  // --- probe_cross_toolchain: clang driver -> cap injects --target ---
  {
    Runner clang_runner;
    // The clang path probes --version + the archiver only (no
    // -dumpmachine: the requested triple becomes the build target).
    clang_runner.replies = {success("clang version 23.1.7\n"),
                            success("GNU ar\n")};
    auto probed = cap::toolchain::probe_cross_toolchain(
        tools, clang_runner, "x86_64-unknown-freebsd");
    assert(probed);
    assert(probed->host.host_triple == "x86_64-unknown-freebsd");
    assert(probed->inject_target == "x86_64-unknown-freebsd");
    assert(clang_runner.calls.size() == 2);
  }

  // --- dedicated cross toolchain (GCC family): reported triple matches ---
  {
    Runner mingw_runner;
    mingw_runner.replies = {success("x86_64-w64-mingw32-g++ (rev)\n"),
                            success("x86_64-w64-mingw32\n"),
                            success("x86_64-w64-mingw32\n"),
                            success("GNU ar\n")};
    auto probed = cap::toolchain::probe_cross_toolchain(
        tools, mingw_runner, "x86_64-w64-windows-gnu");
    assert(probed);
    assert(probed->host.host_triple == "x86_64-w64-mingw32");
    assert(probed->inject_target.empty()); // the driver's own target IS it
    assert(mingw_runner.calls.size() == 4);
  }

  // --- GCC family whose reported triple does not match -> rejected ---
  {
    Runner host_runner;
    host_runner.replies = {success("g++ (Debian 16.2.0)\n"),
                           success("x86_64-pc-linux-gnu\n"),
                           success("x86_64-pc-linux-gnu\n"),
                           success("GNU ar\n")};
    auto probed = cap::toolchain::probe_cross_toolchain(
        tools, host_runner, "x86_64-unknown-freebsd");
    assert(!probed);
    assert(probed.error().code ==
           cap::core::ErrorCode::unsupported_capability);
    assert(probed.error().message.find("does not target") !=
           std::string::npos);
  }

  // --- mismatched cc/cxx cross targets -> rejected ---
  {
    Runner split_runner;
    split_runner.replies = {success("gcc version\n"),
                            success("x86_64-w64-mingw32\n"),
                            success("i686-w64-mingw32\n"),
                            success("GNU ar\n")};
    assert(!cap::toolchain::probe_cross_toolchain(
        tools, split_runner, "x86_64-w64-windows-gnu"));
  }

  // --- empty triple -> invalid_input, no process invoked ---
  {
    Runner empty_runner;
    auto probed = cap::toolchain::probe_cross_toolchain(tools, empty_runner,
                                                        "");
    assert(!probed);
    assert(probed.error().code == cap::core::ErrorCode::invalid_input);
    assert(empty_runner.calls.empty());
  }

  // --- bad tool paths -> invalid_input before any probe ---
  {
    Runner bad_runner;
    auto probed = cap::toolchain::probe_cross_toolchain(
        {"gcc", "/usr/bin/g++", "/usr/bin/ar"}, bad_runner,
        "wasm32-wasip1");
    assert(!probed);
    assert(probed.error().code == cap::core::ErrorCode::invalid_input);
    assert(bad_runner.calls.empty());
  }

  cap::core::LocalProcessRunner local;
  const cap::toolchain::HostTools local_tools{
      argc == 4 ? std::string(argv[1])
                : "/home/linuxbrew/.linuxbrew/bin/gcc-16",
      argc == 4 ? std::string(argv[2])
                : "/home/linuxbrew/.linuxbrew/bin/g++-16",
      argc == 4 ? std::string(argv[3]) : "/usr/bin/ar"};
  auto real = cap::toolchain::probe_host_toolchain(local_tools, local);
  assert(real && real->host_triple == "x86_64-pc-linux-gnu");
}
