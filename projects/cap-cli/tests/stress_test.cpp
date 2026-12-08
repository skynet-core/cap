// cap-cli stress fixture test (G4 Fixture 7): a generated ≥50-member
// workspace built with parallel workers, clean mid-operation
// cancellation, and incremental recovery — the Fixture 7 observable
// (CONTRACTS.md "Frozen G4 slice — stress fixture"). The TSan variant
// (test-stress-tsan) runs the same binary under -fsanitize=thread.
// NOTE: includes must precede module imports (TSan probe finding).
#include <atomic>
#include <cctype>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <unistd.h>

import cap.core.diagnostic;
import cap.core.process;
import cap.core.stop_token;
import cap.cli.standalone;

namespace {
namespace fs = std::filesystem;

/// The member count (49 chained libraries + the app member).
constexpr int k_members = 50;
/// The compile units per member (5 sources each).
constexpr int k_units = 5;
/// The completed-object threshold that opens the cancellation window.
constexpr std::size_t k_cancel_threshold = 32;

/// Writes one fixture file with exact bytes.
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

/// Generates the stress workspace: 49 chained static libraries plus an
/// app binary over the chain head; every member declares k_units
/// sources.
/// @param[in] root Workspace root (must not exist).
/// @return int — The member count generated.
/// @throws std::exception If filesystem or stream operations fail.
int generate_workspace(const fs::path &root) {
  std::string members;
  for (int i = 0; i < k_members; ++i) {
    if (i > 0)
      members += ", ";
    members += i == k_members - 1 ? "\"app\"" : "\"m" + std::to_string(i) + "\"";
  }
  write_file(root / "cap.toml",
             "manifest-version = 1\n\n[workspace]\nmembers = [" + members +
                 "]\nresolver = \"1\"\n");
  for (int i = 0; i < k_members; ++i) {
    const bool app = i == k_members - 1;
    const std::string dir = app ? "app" : "m" + std::to_string(i);
    std::string deps;
    if (i > 0)
      deps = "[dependencies]\npkg-m" + std::to_string(i - 1) +
             " = { path = \"../m" + std::to_string(i - 1) + "\" }\n\n";
    if (app) {
      write_file(root / dir / "cap.toml",
                 "manifest-version = 1\n\n[package]\nname = \"pkg-app\"\n"
                 "version = \"0.1.0\"\n\n" +
                     deps +
                     "[[bin]]\nname = \"stress\"\nentry = \"src/main.cpp\"\n"
                     "sources = [\"src/main.cpp\", \"src/f1.cpp\", "
                     "\"src/f2.cpp\", \"src/f3.cpp\", \"src/f4.cpp\"]\n"
                     "depends-on = [\"pkg-m" + std::to_string(i - 1) +
                     "\"]\n");
      write_file(root / dir / "src" / "main.cpp",
                 "#include <cstdio>\n"
                 "int main() { std::printf(\"stress ok\\n\"); return 0; }\n");
      for (int j = 1; j < k_units; ++j)
        write_file(root / dir / "src" / ("f" + std::to_string(j) + ".cpp"),
                   "int app_f" + std::to_string(j) + "(int x) { return x; }\n");
    } else {
      std::string sources;
      for (int j = 0; j < k_units; ++j) {
        if (j > 0)
          sources += ", ";
        sources += "\"src/t" + std::to_string(j) + ".cpp\"";
      }
      write_file(root / dir / "cap.toml",
                 "manifest-version = 1\n\n[package]\nname = \"pkg-" + dir +
                     "\"\nversion = \"0.1.0\"\n\n" +
                     deps + "[lib]\nname = \"lib_" + dir +
                     "\"\ntype = \"static\"\nsources = [" + sources + "]\n");
      for (int j = 0; j < k_units; ++j)
        write_file(root / dir / "src" / ("t" + std::to_string(j) + ".cpp"),
                   "int stress_" + dir + "_t" + std::to_string(j) +
                       "(int x) { return x + " + std::to_string(j) + "; }\n");
    }
  }
  return k_members;
}

/// Counts the object files under a build root (recursive, race-tolerant).
/// @param[in] root Build root to scan.
/// @return std::size_t — Number of object-*.o entries seen.
/// @throws std::bad_alloc If the counter grows unexpectedly.
std::size_t count_objects(const fs::path &root) {
  std::size_t count = 0;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec),
       end;
       it != end && !ec; it.increment(ec)) {
    if (ec)
      break;
    if (it->path().filename().string().starts_with("object-") &&
        it->path().filename().string().ends_with(".o"))
      ++count;
  }
  return count;
}

/// Scans /proc for live processes whose command line mentions \p needle.
/// @param[in] needle std::string_view — Substring to find (the scratch path).
/// @return std::vector<std::string> — Matching /proc/<pid> paths.
/// @throws std::exception If stream construction fails.
std::vector<std::string> scan_orphans(std::string_view needle) {
  std::vector<std::string> found;
  for (const auto &entry : fs::directory_iterator("/proc")) {
    const std::string name = entry.path().filename().string();
    if (name.empty() || !isdigit(static_cast<unsigned char>(name.front())))
      continue;
    std::ifstream cmdline(entry.path() / "cmdline", std::ios::binary);
    if (!cmdline)
      continue;
    const std::string text{(std::istreambuf_iterator<char>(cmdline)), {}};
    if (text.find(needle) != std::string::npos)
      found.push_back(entry.path().string());
  }
  return found;
}
} // namespace

/// Runs the Fixture 7 phases.
/// @param[in] argc int — Argument count; must equal four.
/// @param[in] argv char** — Program name, C compiler, C++ compiler, ar.
/// @return int — Zero when all assertions pass; assertion failure aborts.
/// @throws std::exception If filesystem, IO or allocation operations fail.
int main(int argc, char **argv) {
  assert(argc == 4);
  const std::string cc = argv[1], cxx = argv[2], ar = argv[3];

  std::string scratch =
      (fs::temp_directory_path() / "cap-stress-XXXXXX").string();
  assert(::mkdtemp(scratch.data()) != nullptr);
  const fs::path root = scratch;
  const fs::path ws = root / "workspace";
  assert(generate_workspace(ws) == k_members);

  // Phase 1: the full build succeeds; record the throughput evidence.
  const fs::path build_a = root / "build-a";
  fs::create_directories(build_a);
  std::vector<std::string> build_args{
      "--manifest-path", (ws / "cap.toml").string(), "--build-root",
      build_a.string(),  "--cc",                cc,
      "--cxx",           cxx,                   "--ar",
      ar};
  std::vector<std::string_view> build_views;
  build_views.reserve(build_args.size());
  for (const auto &arg : build_args)
    build_views.emplace_back(arg);
  const auto start = std::chrono::steady_clock::now();
  auto first = cap::cli::run_standalone(build_views);
  const auto wall = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - start)
                        .count();
  if (!first) {
    std::fprintf(stderr, "stress build failed: %s\n",
                 first.error().message.c_str());
    return 1;
  }
  assert(first);
  const std::size_t units =
      static_cast<std::size_t>(k_members) * k_units;
  std::printf(
      "stress: members=%d compile_units=%zu artifacts=%zu wall_ms=%.0f "
      "throughput_units_per_s=%.0f\n",
      k_members, units, first->artifacts.size(), wall,
      units / (wall / 1000.0));
  assert(first->artifacts.size() == static_cast<std::size_t>(k_members));
  // The binary artifact runs.
  for (const auto &artifact : first->artifacts) {
    if (artifact.ends_with(".a"))
      continue;
    cap::core::LocalProcessRunner runner;
    cap::core::ProcessSpec spec;
    spec.argv = {artifact};
    auto ran = runner.run(spec);
    assert(ran && ran->exit_code == 0 &&
           ran->stdout_text.find("stress ok") != std::string::npos);
  }

  // Phase 2: mid-operation cancellation on a cold build root.
  const fs::path build_b = root / "build-b";
  fs::create_directories(build_b);
  std::vector<std::string> cancel_args = build_args;
  cancel_args[3] = build_b.string();
  std::vector<std::string_view> cancel_views;
  cancel_views.reserve(cancel_args.size());
  for (const auto &arg : cancel_args)
    cancel_views.emplace_back(arg);
  cap::core::StopToken token;
  std::atomic<bool> fired{false};
  std::atomic<bool> missed{false};
  std::atomic<bool> done{false};
  std::jthread watcher([&] {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::minutes(2);
    while (!done && std::chrono::steady_clock::now() < deadline) {
      if (count_objects(build_b) >= k_cancel_threshold) {
        token.request_stop();
        fired = true;
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    if (!done)
      missed = true;
  });
  auto cancelled = cap::cli::run_standalone(cancel_views, &token);
  done = true;
  watcher.join();
  assert(!missed);
  if (missed) {
    std::fprintf(stderr, "cancellation window missed (build finished "
                         "before %zu objects)\n",
                 k_cancel_threshold);
    return 2;
  }
  assert(fired);
  assert(!cancelled);
  if (cancelled) {
    std::fprintf(stderr, "cancelled build reported success\n");
    return 3;
  }
  const std::string code_name(cap::core::error_code_name(cancelled.error().code));
  std::printf("stress: cancellation fired at >=%zu objects; diagnostic "
              "code=%s\n",
              k_cancel_threshold, code_name.c_str());
  assert(cancelled.error().code == cap::core::ErrorCode::cancellation);
  // No process referencing the scratch may survive (one grace rescan).
  auto orphans = scan_orphans(scratch);
  if (!orphans.empty()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    orphans = scan_orphans(scratch);
  }
  assert(orphans.empty());
  for (const auto &orphan : orphans)
    std::fprintf(stderr, "orphan process survived: %s\n", orphan.c_str());

  // Phase 3: the cancelled build root recovers incrementally.
  auto rebuilt = cap::cli::run_standalone(cancel_views);
  assert(rebuilt);
  if (!rebuilt) {
    std::fprintf(stderr, "incremental rebuild failed: %s\n",
                 rebuilt.error().message.c_str());
    return 4;
  }
  std::printf("stress: incremental rebuild after cancellation ok\n");

  fs::remove_all(root);
  std::printf("cap-cli: stress fixture passed\n");
  return 0;
}
