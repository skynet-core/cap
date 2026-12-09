// cap-build GCC depfile decoding test. Ported 2026-12-08 from the M2
// reference depfile_test.cpp (inline escape/negative suite verbatim);
// the M2 retained host-local report fixture was not checked in and is
// replaced by a runtime real-GCC report (explicit tool path argument,
// the house pattern) — see cap-build CONTRACTS.md "Frozen G3 slice —
// GCC depfile decoding".
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

import cap.build.depfile;
import cap.core.diagnostic;
import cap.core.process;

namespace fs = std::filesystem;

/// Writes one fixture file with exact bytes.
/// @param[in] path Destination path.
/// @param[in] content Exact file content.
void write_file(const fs::path &path, std::string_view content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

/// Exercises valid, invalid and real GCC report inputs.
/// @param[in] argc int — Argument count; must include the C++ tool path.
/// @param[in] argv char** — Program name, C++ compiler (depfile source).
/// @return int — Zero after all assertions succeed.
/// @throws std::bad_alloc if allocation fails.
/// @throws std::length_error if a string or vector exceeds its maximum size.
int main(int argc, char **argv) {
  using cap::build::parse_gcc_depfile;
  const auto valid = parse_gcc_depfile(
      "/obj:dir/a\\ b.o: src.c a\\ b.h one\\\\\\ two.h hash\\\\#x.h "
      "cash$$.h header\\name.h path:part src.c \\\n next.h\n",
      "/obj:dir/a b.o");
  assert(valid);
  assert((*valid == std::vector<std::string>{"src.c", "a b.h", "one\\ two.h",
                                             "hash\\#x.h", "cash$.h",
                                             "header\\name.h", "path:part",
                                             "src.c", "next.h"}));
  for (const std::string_view bad : {"",
                                     "/x:",
                                     "/x: ",
                                     "/x:\n",
                                     "/x: a",
                                     "/x: a\nother: b\n",
                                     "/x: a#b\n",
                                     "/x: $a\n",
                                     "/x: a\\\n b\n",
                                     "/x: a\\\\ b\n",
                                     "/x: a\\",
                                     "/x: \\\n",
                                     "/x: a \\\n",
                                     "/x: a \\\n\n",
                                     "/x: a \\\n  \t\n",
                                     "/x: a \\\n \\\n\n",
                                     "/x: a\r\n",
                                     "/x: a\n\n",
                                     "/x a\n",
                                     "/x: \x01\n",
                                     // G5 lift corners: a lone '$' before
                                     // the newline, an escaped-backslash run
                                     // ending at the newline, and a bare
                                     // newline report (empty target).
                                     "/x: a$\n",
                                     "/x: a\\\\\n",
                                     "\n"}) {
    const auto result = parse_gcc_depfile(bad, "/x");
    assert(!result);
    assert(result.error().code == cap::core::ErrorCode::invalid_input);
  }
  assert(!parse_gcc_depfile("/x: a\n", ""));
  assert(!parse_gcc_depfile("x: a\n", "x"));
  assert(!parse_gcc_depfile("/y: a\n", "/x"));
  assert(!parse_gcc_depfile(std::string_view("/x: a\0b\n", 8), "/x"));
  assert(parse_gcc_depfile("/x:\ta\\\tb a$$b\n", "/x"));
  assert(parse_gcc_depfile("/x: a \\\n \\\n b\n", "/x"));
  const auto ambiguous = parse_gcc_depfile("/x: trailing\\ next.h\n", "/x");
  assert(ambiguous &&
         *ambiguous == std::vector<std::string>{"trailing next.h"});

  // G5 lift valid corners: the '$' escape, tab separation, and doubled
  // spaces after the colon.
  {
    const auto dollars = parse_gcc_depfile("/x: a$$b\n", "/x");
    assert(dollars && *dollars == std::vector<std::string>{"a$b"});
    const auto tabs = parse_gcc_depfile("/x: a\tb\n", "/x");
    assert(tabs && *tabs == std::vector<std::string>{"a", "b"});
    const auto spaces = parse_gcc_depfile("/x:  a\n", "/x");
    assert(spaces && *spaces == std::vector<std::string>{"a"});
  }

  // Real-GCC report: tricky local header names (space, backslash,
  // hash, dollar) round-trip through 'g++ -MD' and decode back to the
  // original spellings (the host system header varies; the local
  // round-trip is the fidelity check).
  assert(argc == 2);
  const std::string cxx = argv[1];
  std::string scratch =
      (fs::temp_directory_path() / "cap-depfile-test-XXXXXX").string();
  assert(::mkdtemp(scratch.data()) != nullptr);
  const fs::path root = scratch;
  write_file(root / "one two.h", "");
  write_file(root / "back\\slash.h", "");
  write_file(root / "hash#mark.h", "");
  write_file(root / "dollar$cash.h", "");
  write_file(root / "source.c",
             "#include \"one two.h\"\n"
             "#include \"back\\slash.h\"\n"
             "#include \"hash#mark.h\"\n"
             "#include \"dollar$cash.h\"\n"
             "int main(void) { return 0; }\n");

  cap::core::LocalProcessRunner runner;
  cap::core::ProcessSpec spec;
  spec.argv = {cxx, "-MD", "-MF", (root / "probe.d").string(), "-c",
               (root / "source.c").string(), "-o",
               (root / "source.o").string()};
  spec.env_allowlist = {"PATH", "HOME"};
  spec.timeout = std::chrono::minutes(1);
  auto compiled = runner.run(spec);
  assert(compiled);
  if (!compiled) {
    std::fprintf(stderr, "depfile compile failed: %s\n",
                 compiled.error().message.c_str());
    std::abort();
  }
  assert(compiled->exit_code == 0);

  std::ifstream report(root / "probe.d", std::ios::binary);
  assert(report);
  const std::string text{std::istreambuf_iterator<char>(report), {}};
  const auto actual = parse_gcc_depfile(text, (root / "source.o").string());
  assert(actual);
  if (!actual) {
    std::fprintf(stderr, "depfile parse failed: %s\n",
                 actual.error().message.c_str());
    std::abort();
  }
  const std::vector<std::string> &deps = *actual;
  // Absolute source paths -> absolute prerequisite spellings.
  assert(!deps.empty() && deps.front() == (root / "source.c").string());
  const auto contains = [&deps](std::string_view name) {
    return std::find(deps.begin(), deps.end(), name) != deps.end();
  };
  assert(contains((root / "one two.h").string()));
  assert(contains((root / "back\\slash.h").string()));
  assert(contains((root / "hash#mark.h").string()));
  assert(contains((root / "dollar$cash.h").string()));

  std::filesystem::remove_all(root);
  return 0;
}
