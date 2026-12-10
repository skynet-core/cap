// cap-toolchain benchmark: T08 hot-path baseline (ADR-0028 milestone exit
// gate: "benchmark/profiling evidence for performance-sensitive code").
//
// Measures the three performance-sensitive cap-toolchain paths:
//   1. ed25519_verify — the crypto hot path, run for EVERY catalog and
//      bundle signature verification. Pure cap code (the only signature
//      operation cap performs: cap verifies, it never signs), so this is a
//      true throughput measurement of cap's own arithmetic.
//   2. capability probe (probe_build_capabilities) — per-build latency:
//      cap spawns the resolved C++ compiler twice (-fmodules and the
//      P1689R5 deps probe) before any build work. Subprocess-dominated;
//      reported as a latency baseline, not cap-code throughput.
//   3. store install (install_verified_bundle) — per-install latency:
//      digest + stage + extract (zstd/tar) + validate + commit. The
//      tar/zstd extraction and disk IO dominate; the cap-code portion
//      (listing/validation) is a small fraction. A fresh store root per
//      sample forces the full extraction path (no de-duplication).
//
// House pattern (cf. cap-core/benchmarks/core_bench.cpp): warmups + N
// samples, median/MAD, known-answer self-checks BEFORE measuring.
// argv: <cxx> <tar> <zstd> — absolute tool paths (empty-env runners).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <unistd.h>

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.core.process;
import cap.toolchain.bundle;
import cap.toolchain.capabilities;
import cap.toolchain.ed25519;
import cap.toolchain.store;

namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr int warmups = 2;
constexpr int samples = 9;

/// Time `op` over warmups + samples; return the sample times in ms.
/// @tparam F lambda type.
/// @param[in] op F&& — The operation to time.
/// @return std::vector<double> — Per-sample milliseconds.
template <class F> std::vector<double> measure(F &&op) {
  for (int i = 0; i < warmups; ++i)
    op();
  std::vector<double> times;
  times.reserve(samples);
  for (int i = 0; i < samples; ++i) {
    const auto start = Clock::now();
    op();
    times.push_back(
        std::chrono::duration<double, std::milli>(Clock::now() - start)
            .count());
  }
  return times;
}

/// Median and median-absolute-deviation of a sample vector.
/// @param[in] values std::vector<double> — Samples (consumed).
/// @return std::pair<double, double> — {median, MAD}.
std::pair<double, double> median_mad(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  const double median = values[values.size() / 2];
  for (double &value : values)
    value = std::abs(value - median);
  std::sort(values.begin(), values.end());
  return {median, values[values.size() / 2]};
}

/// Lowercase-hex decode.
/// @param[in] hex_str std::string_view — Even-length hex.
/// @return std::vector<std::byte> — Decoded bytes.
std::vector<std::byte> from_hex(std::string_view hex_str) {
  const auto nib = [](char c) -> int {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
      return c - 'A' + 10;
    std::abort();
  };
  std::vector<std::byte> out;
  out.reserve(hex_str.size() / 2);
  for (std::size_t i = 0; i + 1 < hex_str.size(); i += 2)
    out.push_back(static_cast<std::byte>(
        static_cast<unsigned>(nib(hex_str[i]) * 16 + nib(hex_str[i + 1]))));
  return out;
}

/// Lowercase hex of a digest.
/// @param[in] digest const cap::core::Digest& — Digest.
/// @return std::string — 64-char hex.
std::string hex(const cap::core::Digest &digest) {
  static const char k_hex[] = "0123456789abcdef";
  std::string out;
  out.reserve(digest.bytes.size() * 2);
  for (std::uint8_t b : digest.bytes) {
    out.push_back(k_hex[b >> 4]);
    out.push_back(k_hex[b & 0x0F]);
  }
  return out;
}

/// Write a file, creating parents.
/// @param[in] path const fs::path& — File.
/// @param[in] text std::string_view — Contents.
void write_file(const fs::path &path, std::string_view text) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  out << text;
}

/// A minimal synthetic bundle tree: stub cc/cxx/ar + manifest + lib/include.
/// @param[in] tree const fs::path& — Tree root.
/// @param[in] component_hex const std::string& — 64-hex digest of the stub.
void build_bundle_tree(const fs::path &tree, const std::string &component_hex) {
  const std::string stub = "#!/bin/sh\nexit 0\n";
  write_file(tree / "bin/cc", stub);
  write_file(tree / "bin/cxx", stub);
  write_file(tree / "bin/ar", stub);
  const auto exec = fs::perms::owner_read | fs::perms::owner_write |
                    fs::perms::owner_exec | fs::perms::group_read |
                    fs::perms::group_exec | fs::perms::others_read |
                    fs::perms::others_exec;
  fs::permissions(tree / "bin/cc", exec);
  fs::permissions(tree / "bin/cxx", exec);
  fs::permissions(tree / "bin/ar", exec);
  fs::create_directories(tree / "lib");
  fs::create_directories(tree / "include");
  const std::string manifest =
      "manifest-version = 1\n"
      "\n[toolchain]\nfamily = \"gcc\"\nversion = \"16.2.1\"\n"
      "target = \"x86_64-linux-gnu\"\n"
      "\n[source]\n"
      "upstream-url = \"https://ftp.gnu.org/gnu/gcc/gcc-16.2.1/"
      "gcc-16.2.1.tar.xz\"\n"
      "upstream-commit = \"0123456789abcdef0123456789abcdef01234567\"\n"
      "\n[components]\ncc = \"" +
      component_hex + "\"\ncxx = \"" + component_hex + "\"\nar = \"" +
      component_hex + "\"\n";
  write_file(tree / "manifest.toml", manifest);
}

/// Pack a tree into a .tar.zst via tar+zstd through the runner.
/// @param[in] tree const fs::path& — Tree root.
/// @param[in] work const fs::path& — Scratch for intermediates.
/// @param[in,out] runner cap::core::IProcessRunner& — Process seam.
/// @param[in] tar_tool const std::string& — Absolute tar path.
/// @param[in] zstd_tool const std::string& — Absolute zstd path.
/// @return std::vector<std::byte> — The archive bytes.
std::vector<std::byte> pack_tree(const fs::path &tree, const fs::path &work,
                                 cap::core::IProcessRunner &runner,
                                 const std::string &tar_tool,
                                 const std::string &zstd_tool) {
  cap::core::LocalFileSystem filesystem;
  const fs::path tar_path = work / "bundle.tar";
  const fs::path zst_path = work / "bundle.tar.zst";
  cap::core::ProcessSpec tar_spec;
  tar_spec.argv = {tar_tool, "-cf", tar_path.string(), "-C", tree.string(),
                   "manifest.toml", "bin", "lib", "include"};
  auto tar_result = runner.run(tar_spec);
  if (!tar_result || tar_result->exit_code != 0)
    std::abort();
  cap::core::ProcessSpec zstd_spec;
  zstd_spec.argv = {zstd_tool, "-f", "-o", zst_path.string(),
                    tar_path.string()};
  auto zstd_result = runner.run(zstd_spec);
  if (!zstd_result || zstd_result->exit_code != 0)
    std::abort();
  auto bytes = filesystem.read(zst_path.string());
  if (!bytes)
    std::abort();
  return std::move(*bytes);
}
} // namespace

/// @param[in] argc int — Must equal four.
/// @param[in] argv char** — Program name, absolute C++ compiler, absolute
///        tar, absolute zstd.
/// @return int — Zero on success; non-zero on a known-answer failure.
/// @throws std::exception If allocation fails.
int main(int argc, char **argv) {
  if (argc != 4) {
    std::cerr << "usage: toolchain_bench <cxx> <tar> <zstd>\n";
    return 2;
  }
  const std::string cxx = argv[1], tar_tool = argv[2], zstd_tool = argv[3];
  std::cout.setf(std::ios::unitbuf); // visible even if a later section aborts

  // --- 1. ed25519 verify: the crypto hot path (cap verifies, never
  // signs). Known-valid vector from the ed25519 test suite; a tampered
  // message must reject. Throughput in verifies/second. ---
  {
    const auto pk = from_hex(
        "111b35dfd17f65ff268bf4751bf441661cc0297548bfc59793f2d731878755b6");
    const auto msg = from_hex("636170204d3020766563746f72206d657373616765");
    const auto sig = from_hex(
        "fa81ce14dca999e512ad6ed3bca126f2595e93ec04ba0ed7fd6affa61ab3ce488"
        "bc2c91578967bbe200ae52bcef1e8ba64a58ab931b6e68ffa60f8c3e94b180e");
    const std::span<const std::byte> pk_span(pk), msg_span(msg),
        sig_span(sig);
    // Known-answer checks before measuring.
    if (!cap::toolchain::ed25519_verify(pk_span, msg_span, sig_span)) {
      std::cerr << "ed25519 known-answer FAILED (valid signature rejected)\n";
      return 1;
    }
    std::vector<std::byte> tampered(msg);
    tampered.push_back(static_cast<std::byte>(0x00));
    if (cap::toolchain::ed25519_verify(pk_span, std::span<const std::byte>(
                                                    tampered),
                                       sig_span)) {
      std::cerr << "ed25519 negative FAILED (tampered message accepted)\n";
      return 1;
    }
    const auto verify_times = measure([&] {
      if (!cap::toolchain::ed25519_verify(pk_span, msg_span, sig_span))
        std::abort();
    });
    std::vector<double> rates;
    rates.reserve(verify_times.size());
    for (const double ms : verify_times)
      rates.push_back(1000.0 / ms);
    const auto [rate_med, rate_mad] = median_mad(std::move(rates));
    const auto [ms_med, ms_mad] = median_mad(verify_times);
    std::cout << "ed25519_verify: msg_bytes=" << msg.size()
              << " warmups=" << warmups << " samples=" << samples
              << " median_ms=" << ms_med << " MAD_ms=" << ms_mad
              << " median_verifies_s=" << rate_med
              << " MAD_verifies_s=" << rate_mad << '\n';
  }

  // --- 2. capability probe: per-build latency. probe_build_capabilities
  // spawns the resolved compiler twice. Subprocess-dominated; a latency
  // baseline for the pre-flight gate, not cap-code throughput. ---
  {
    cap::core::LocalProcessRunner runner;
    const auto probe_times = measure([&] {
      auto caps = cap::toolchain::probe_build_capabilities(cxx, runner);
      if (!caps)
        std::abort();
    });
    const auto [med, mad] = median_mad(std::move(probe_times));
    std::cout << "capability_probe: compiler=" << cxx << " spawns_per_call=2"
              << " warmups=" << warmups << " samples=" << samples
              << " median_ms=" << med << " MAD_ms=" << mad
              << " (subprocess-dominated)\n";
  }

  // --- 3. store install: per-install latency. A fresh store root per
  // sample forces the full digest+stage+extract+validate+commit path (no
  // de-duplication). tar/zstd extraction and disk IO dominate. ---
  {
    cap::core::LocalFileSystem filesystem;
    cap::core::LocalProcessRunner runner;
    cap::toolchain::LocalStoreIo io;
    char tmpl[] = "/tmp/cap-toolchain-bench-XXXXXX";
    char *root = mkdtemp(tmpl);
    if (root == nullptr) {
      std::cerr << "mkdtemp failed\n";
      return 1;
    }
    const fs::path work(root);
    // Build + pack one synthetic bundle (outside the measured region).
    const fs::path tree = work / "tree";
    const std::string stub = "#!/bin/sh\nexit 0\n";
    std::vector<std::byte> stub_bytes(stub.size());
    for (std::size_t i = 0; i < stub.size(); ++i)
      stub_bytes[i] = static_cast<std::byte>(stub[i]);
    // Component digests (in the manifest) = the stub tool contents' digest.
    const std::string component_hex =
        hex(cap::core::Digest::from_bytes(stub_bytes));
    build_bundle_tree(tree, component_hex);
    const auto archive =
        pack_tree(tree, work, runner, tar_tool, zstd_tool);
    const std::span<const std::byte> archive_span(archive);
    // The expected digest install verifies = the .tar.zst archive's digest
    // (NOT the component digests); the store entry is named by it.
    const std::string digest_hex =
        hex(cap::core::Digest::from_bytes(archive));

    int counter = 0;
    const auto install_fresh = [&] {
      const std::string store =
          (work / ("store-" + std::to_string(counter++))).string();
      auto result = cap::toolchain::install_verified_bundle(
          store, archive_span, digest_hex, tar_tool, zstd_tool, filesystem,
          runner, io);
      if (!result)
        std::abort();
    };
    const auto install_times = measure(install_fresh);
    const auto [med, mad] = median_mad(std::move(install_times));
    std::cout << "store_install: archive_bytes=" << archive.size()
              << " warmups=" << warmups << " samples=" << samples
              << " median_ms=" << med << " MAD_ms=" << mad
              << " (extraction+IO-dominated, fresh root per sample)\n";
    fs::remove_all(work);
  }
  return 0;
}