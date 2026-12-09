// cap-cli toolchain source test: cargo-UX #3 resolution — flags win over
// .cap/config.local.toml [toolchain]; each tool resolves independently
// (absent from both = nullopt, not an error); the committed cap-toolchain.toml
// pin is parsed and validated when present; relative or malformed configs
// are rejected. Pure local file resolution; no compiler is run.
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <unistd.h>

import cap.core.diagnostic;
import cap.core.filesystem;
import cap.cli.toolchain_source;

namespace {
namespace fs = std::filesystem;

/// Write text to a file, creating parent directories.
/// @param[in] path const fs::path& — File to write.
/// @param[in] text std::string_view — Contents.
/// @throws std::exception If directory creation or stream IO fails.
void write(const fs::path &path, std::string_view text) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  assert(out);
  out << text;
}
} // namespace

/// Exercise flag/config precedence, per-tool resolution, pin validation and
/// malformed-input rejection.
/// @return int — Zero when all assertions pass; assertion failure aborts.
/// @throws std::exception If filesystem, IO or allocation operations fail.
int main() {
  char tmpl[] = "/tmp/cap-toolchain-test-XXXXXX";
  char *root = mkdtemp(tmpl);
  assert(root != nullptr);
  cap::core::LocalFileSystem filesystem;

  // --- no config, no pin, no flags: every tool nullopt, no error ---
  {
    auto dir = fs::path(root) / "bare";
    fs::create_directories(dir);
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(r.has_value());
    assert(!r->cc && !r->cxx && !r->ar);
    assert(!r->config_path);
    assert(!r->pin_family && !r->pin_version && !r->pin_target);
  }

  // --- config supplies all three tools ---
  {
    auto dir = fs::path(root) / "cfg";
    write(dir / ".cap/config.local.toml",
          "# local overrides\n\n[toolchain]\ncc = \"/usr/bin/gcc\"\n"
          "cxx = \"/usr/bin/g++\"\nar = \"/usr/bin/ar\"\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(r.has_value());
    assert(r->cc && *r->cc == "/usr/bin/gcc");
    assert(r->cxx && *r->cxx == "/usr/bin/g++");
    assert(r->ar && *r->ar == "/usr/bin/ar");
    assert(r->config_path &&
           *r->config_path == (dir / ".cap/config.local.toml").string());
  }

  // --- flags win over config; config fills the gaps ---
  {
    auto dir = fs::path(root) / "flags";
    write(dir / ".cap/config.local.toml", "[toolchain]\ncxx = \"/cfg-cxx\"\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "/flag-cc", "",
                                                "/flag-ar", filesystem);
    assert(r.has_value());
    assert(r->cc && *r->cc == "/flag-cc");
    assert(r->cxx && *r->cxx == "/cfg-cxx");
    assert(r->ar && *r->ar == "/flag-ar");
  }

  // --- an empty config value is unset; a tool in neither is nullopt ---
  {
    auto dir = fs::path(root) / "partial";
    write(dir / ".cap/config.local.toml",
          "[toolchain]\ncxx = \"/cfg-cxx\"\ncc = \"\"\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(r.has_value());
    assert(!r->cc);
    assert(r->cxx && *r->cxx == "/cfg-cxx");
    assert(!r->ar);
  }

  // --- top-level (unsectioned) keys are not toolchain keys ---
  {
    auto dir = fs::path(root) / "nosection";
    write(dir / ".cap/config.local.toml", "cc = \"/top-cc\"\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(r.has_value());
    assert(!r->cc);
  }

  // --- a relative config path is rejected ---
  {
    auto dir = fs::path(root) / "relative";
    write(dir / ".cap/config.local.toml",
          "[toolchain]\ncxx = \"relative/g++\"\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input);
  }

  // --- a malformed config line reports its 1-based line number ---
  {
    auto dir = fs::path(root) / "malformed";
    write(dir / ".cap/config.local.toml", "[toolchain]\ncc = /usr/bin/gcc\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input);
    assert(r.error().message.find(":2:") != std::string::npos);
  }

  // --- a malformed section header is rejected ---
  {
    auto dir = fs::path(root) / "badsection";
    write(dir / ".cap/config.local.toml", "[toolchain\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input);
  }

  // --- a valid pin resolves to identity fields ---
  {
    auto dir = fs::path(root) / "pin";
    write(dir / "cap-toolchain.toml",
          "[toolchain]\nfamily = \"gcc\"\nversion = \"16.2.1\"\n"
          "target = \"x86_64-linux-gnu\"\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(r.has_value());
    assert(r->pin_family && *r->pin_family == "gcc");
    assert(r->pin_version && *r->pin_version == "16.2.1");
    assert(r->pin_target && *r->pin_target == "x86_64-linux-gnu");
  }

  // --- a pin missing a required key is rejected ---
  {
    auto dir = fs::path(root) / "pin-incomplete";
    write(dir / "cap-toolchain.toml",
          "[toolchain]\nfamily = \"gcc\"\ntarget = \"x86_64-linux-gnu\"\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(!r.has_value());
    assert(r.error().message.find("version") != std::string::npos);
  }

  // --- the not-configured diagnostic names the flag and the config file ---
  {
    auto d = cap::cli::toolchain_not_configured("cxx");
    assert(d.code == cap::core::ErrorCode::invalid_input);
    assert(d.message.find("--cxx") != std::string::npos);
    assert(d.message.find("config.local.toml") != std::string::npos);
  }

  // --- a config line with no '=' is rejected ---
  {
    auto dir = fs::path(root) / "noeq";
    write(dir / ".cap/config.local.toml", "[toolchain]\ngarbage\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(!r.has_value());
    assert(r.error().message.find("key = ") != std::string::npos);
  }

  // --- a config path that is a directory fails the read ---
  {
    auto dir = fs::path(root) / "dirconfig";
    fs::create_directories(dir / ".cap/config.local.toml");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(!r.has_value());
  }

  // --- a pin path that is a directory fails the read ---
  {
    auto dir = fs::path(root) / "dirpin";
    fs::create_directories(dir / "cap-toolchain.toml");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(!r.has_value());
  }

  // --- a pin missing family or target is rejected ---
  {
    auto dir = fs::path(root) / "pin-nofamily";
    write(dir / "cap-toolchain.toml",
          "[toolchain]\nversion = \"16.2.1\"\ntarget = \"x86_64-linux-gnu\"\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(!r.has_value());
    assert(r.error().message.find("family") != std::string::npos);
  }
  {
    auto dir = fs::path(root) / "pin-notarget";
    write(dir / "cap-toolchain.toml",
          "[toolchain]\nfamily = \"gcc\"\nversion = \"16.2.1\"\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(!r.has_value());
    assert(r.error().message.find("target") != std::string::npos);
  }

  // --- tabs, CR (CRLF) and trailing comments are trimmed ---
  {
    auto dir = fs::path(root) / "whitespace";
    write(dir / ".cap/config.local.toml",
          "[toolchain]\r\n\tcc = \"/t-cc\"\t# trailing comment\r\n"
          "  cxx = \"/t-cxx\"  \n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(r.has_value());
    assert(r->cc && *r->cc == "/t-cc");
    assert(r->cxx && *r->cxx == "/t-cxx");
    assert(!r->ar);
  }

  // --- a final line without a trailing newline still parses ---
  {
    auto dir = fs::path(root) / "no-final-newline";
    write(dir / ".cap/config.local.toml", "[toolchain]\ncc = \"/nn-cc\"");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(r.has_value());
    assert(r->cc && *r->cc == "/nn-cc");
  }

  // --- a bare "[" section header is malformed ---
  {
    auto dir = fs::path(root) / "bare-bracket";
    write(dir / ".cap/config.local.toml", "[\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(!r.has_value());
  }

  // --- malformed values: unquoted single char, unterminated quote,
  //     and an empty key ---
  {
    auto dir = fs::path(root) / "bad-values";
    write(dir / ".cap/config.local.toml", "[toolchain]\ncc = a\n");
    auto r1 = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                 filesystem);
    assert(!r1.has_value());
    write(dir / ".cap/config.local.toml", "[toolchain]\ncc = \"/x\n");
    auto r2 = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                 filesystem);
    assert(!r2.has_value());
    write(dir / ".cap/config.local.toml", "[toolchain]\n= \"/x\"\n");
    auto r3 = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                 filesystem);
    assert(!r3.has_value());
  }

  // --- an empty pin value counts as missing ---
  {
    auto dir = fs::path(root) / "pin-empty";
    write(dir / "cap-toolchain.toml",
          "[toolchain]\nfamily = \"\"\nversion = \"16.2.1\"\n"
          "target = \"x86_64-linux-gnu\"\n");
    auto r = cap::cli::resolve_toolchain_source(dir.string(), "", "", "",
                                                filesystem);
    assert(!r.has_value());
    assert(r.error().message.find("family") != std::string::npos);
  }

  std::printf("cap-cli toolchain source: all checks passed\n");
  return 0;
}
