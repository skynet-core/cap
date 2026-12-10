// cap-cli toolchain source test: cargo-UX #3 resolution — flags win over
// .cap/config.local.toml [toolchain]; each tool resolves independently
// (absent from both = nullopt, not an error); the committed cap-toolchain.toml
// pin is parsed and validated when present; relative or malformed configs
// are rejected. Pure local file resolution; no compiler is run.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <unistd.h>

import cap.core.diagnostic;
import cap.core.filesystem;
import cap.core.process;
import cap.toolchain.host;
import cap.toolchain.store;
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

  // === M1 selection: resolve_project_toolchain (pin → managed store) ===
  // Hermetic user home: no ~/.cap/config.toml default interferes with the
  // pin/flags cases (the default cases below set HOME explicitly).
  setenv("HOME", (fs::path(root) / "empty-home").string().c_str(), 1);
  cap::toolchain::LocalStoreIo store_io;
  cap::core::LocalProcessRunner runner;
  const std::string store_root = (fs::path(root) / "m1-store").string();
  setenv("CAP_TOOLCHAIN_STORE", store_root.c_str(), 1);

  /// Hand-craft one installed store entry (digest dir + manifest + tools).
  auto make_store_entry = [&](const std::string &digest,
                              const std::string &family,
                              const std::string &version) {
    const fs::path entry = fs::path(store_root) / digest;
    fs::create_directories(entry / "bin");
    const std::string hex64(64, 'a');
    write(entry / "manifest.toml",
               "manifest-version = 1\n\n[toolchain]\nfamily = \"" + family +
                   "\"\nversion = \"" + version +
                   "\"\ntarget = \"x86_64-linux-gnu\"\n\n[source]\n"
                   "upstream-url = \"https://example.com/x.tar.xz\"\n"
                   "upstream-commit = \"" + hex64.substr(0, 40) +
                   "\"\n\n[components]\ncc = \"" + hex64 +
                   "\"\ncxx = \"" + hex64 + "\"\nar = \"" + hex64 + "\"\n");
    write(entry / "bin/cc", "#!/bin/sh\n");
    write(entry / "bin/cxx", "#!/bin/sh\n");
    write(entry / "bin/ar", "#!/bin/sh\n");
  };

  // Pinned project (identity gcc 16.2.0) + config that must NOT win.
  const fs::path pinned = fs::path(root) / "pinned";
  write(pinned / "cap-toolchain.toml",
             "[toolchain]\nfamily = \"gcc\"\nversion = \"16.2.0\"\n"
             "target = \"x86_64-linux-gnu\"\n");
  write(pinned / ".cap/config.local.toml",
             "[toolchain]\ncc = \"/cfg-cc\"\ncxx = \"/cfg-cxx\"\n"
             "ar = \"/cfg-ar\"\n");

  // --- pin + empty store -> missing_resource (no silent fallthrough) ---
  {
    auto r = cap::cli::resolve_project_toolchain(pinned.string(), "", "", "",
                                                 filesystem, store_io, runner);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::missing_resource);
    assert(r.error().message.find("cap toolchain install") !=
           std::string::npos);
  }

  // --- pin + matching store entry -> store tools beat config ---
  make_store_entry(std::string(64, 'd'), "gcc", "16.2.0");
  {
    auto r = cap::cli::resolve_project_toolchain(pinned.string(), "", "", "",
                                                 filesystem, store_io, runner);
    assert(r.has_value());
    assert(r->cc && *r->cc == store_root + "/" + std::string(64, 'd') + "/bin/cc");
    assert(r->cxx && *r->cxx == store_root + "/" + std::string(64, 'd') + "/bin/cxx");
    assert(r->ar && *r->ar == store_root + "/" + std::string(64, 'd') + "/bin/ar");
    assert(!r->config_path.has_value()); // tools came from the store
    assert(r->pin_family && *r->pin_family == "gcc");
  }

  // --- explicit flags win over the pin ---
  {
    auto r = cap::cli::resolve_project_toolchain(pinned.string(), "/flag-cc",
                                                 "/flag-cxx", "/flag-ar",
                                                 filesystem, store_io, runner);
    assert(r.has_value());
    assert(r->cc && *r->cc == "/flag-cc");
    assert(r->cxx && *r->cxx == "/flag-cxx");
    assert(r->ar && *r->ar == "/flag-ar");
  }

  // --- incomplete store entry (missing bin/ar) -> integrity_failure ---
  // (single-match state: checked BEFORE the ambiguous case, since selection
  // reports ambiguity before completeness)
  {
    fs::remove(fs::path(store_root) / std::string(64, 'd') / "bin/ar");
    auto r = cap::cli::resolve_project_toolchain(pinned.string(), "", "", "",
                                                 filesystem, store_io, runner);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::integrity_failure);
    write(fs::path(store_root) / std::string(64, 'd') / "bin/ar",
          "#!/bin/sh\n");
  }

  // --- pin identity not in the store -> missing_resource ---
  {
    auto other = fs::path(root) / "pinned-other";
    write(other / "cap-toolchain.toml",
               "[toolchain]\nfamily = \"gcc\"\nversion = \"99.0.0\"\n"
               "target = \"x86_64-linux-gnu\"\n");
    auto r = cap::cli::resolve_project_toolchain(other.string(), "", "", "",
                                                 filesystem, store_io, runner);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::missing_resource);
  }

  // --- ambiguous store (two matching entries) -> invalid_input ---
  make_store_entry(std::string(64, 'e'), "gcc", "16.2.0");
  {
    auto r = cap::cli::resolve_project_toolchain(pinned.string(), "", "", "",
                                                 filesystem, store_io, runner);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input);
    assert(r.error().message.find("ambiguous") != std::string::npos);
  }

  // --- no pin -> flags/config behavior unchanged (store untouched) ---
  {
    const fs::path plain = fs::path(root) / "plain";
    write(plain / ".cap/config.local.toml",
               "[toolchain]\ncc = \"/cfg-cc\"\ncxx = \"/cfg-cxx\"\n"
               "ar = \"/cfg-ar\"\n");
    auto r = cap::cli::resolve_project_toolchain(plain.string(), "", "", "",
                                                 filesystem, store_io, runner);
    assert(r.has_value());
    assert(r->cc && *r->cc == "/cfg-cc");
    assert(r->cxx && *r->cxx == "/cfg-cxx");
    assert(r->ar && *r->ar == "/cfg-ar");
    auto r2 = cap::cli::resolve_project_toolchain(plain.string(), "/f-cc", "",
                                                  "", filesystem, store_io, runner);
    assert(r2.has_value());
    assert(r2->cc && *r2->cc == "/f-cc");
  }

  // --- HOME fallback when CAP_TOOLCHAIN_STORE is unset ---
  {
    unsetenv("CAP_TOOLCHAIN_STORE");
    const char *old_home = getenv("HOME");
    std::string saved_home = old_home ? old_home : "";
    setenv("HOME", (fs::path(root) / "fake-home").string().c_str(), 1);
    auto r = cap::cli::resolve_project_toolchain(pinned.string(), "", "", "",
                                                 filesystem, store_io, runner);
    // The fake-home store does not exist -> missing_resource naming it.
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::missing_resource);
    assert(r.error().message.find(".cap/toolchains") != std::string::npos);
    if (!saved_home.empty())
      setenv("HOME", saved_home.c_str(), 1);
    else
      unsetenv("HOME");
    setenv("CAP_TOOLCHAIN_STORE", store_root.c_str(), 1);
  }

  // --- M2 guard: an ambiguous store is NOT auto-provisioned over ---
  {
    setenv("CAP_TOOLCHAIN_ARCHIVE", "/nonexistent-archive-dir", 1);
    auto r = cap::cli::resolve_project_toolchain(pinned.string(), "", "", "",
                                                 filesystem, store_io,
                                                 runner);
    // The store holds two matching entries: invalid_input surfaces instead
    // of a provisioning attempt (only missing_resource auto-provisions).
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input);
  }

  // --- M2: missing pin + archive source configured -> provisioning
  // attempts and its fetch failure surfaces as missing_resource ---
  {
    auto r = cap::cli::resolve_project_toolchain(
        (fs::path(root) / "pinned-other").string(), "", "", "", filesystem,
        store_io, runner);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::missing_resource);
    unsetenv("CAP_TOOLCHAIN_ARCHIVE");
  }

  // === M1 default: ~/.cap/config.toml [toolchain] ===
  const fs::path default_home = fs::path(root) / "default-home";
  write(default_home / ".cap/config.toml",
        "[toolchain]\nfamily = \"gcc\"\nversion = \"15.0.0\"\n"
        "target = \"x86_64-linux-gnu\"\n");
  make_store_entry(std::string(64, 'f'), "gcc", "15.0.0");
  setenv("HOME", default_home.string().c_str(), 1);

  // --- project without a pin resolves the user default from the store ---
  {
    const fs::path no_pin = fs::path(root) / "no-pin-default";
    fs::create_directories(no_pin);
    auto r = cap::cli::resolve_project_toolchain(no_pin.string(), "", "", "",
                                                 filesystem, store_io,
                                                 runner);
    assert(r.has_value());
    assert(r->cxx && *r->cxx ==
                      store_root + "/" + std::string(64, 'f') + "/bin/cxx");
    assert(r->cc && *r->cc ==
                      store_root + "/" + std::string(64, 'f') + "/bin/cc");
    assert(!r->config_path.has_value());
  }

  // --- a project pin beats the user default (the pin's identity 16.2.0 is
  // the ambiguous d+e pair; the default's 15.0.0 would resolve cleanly) ---
  {
    auto r = cap::cli::resolve_project_toolchain(pinned.string(), "", "", "",
                                                 filesystem, store_io,
                                                 runner);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input);
    assert(r.error().message.find("ambiguous") != std::string::npos);
  }

  // --- default triggers auto-provisioning like a pin does ---
  {
    setenv("CAP_TOOLCHAIN_STORE",
           (fs::path(root) / "empty-store").string().c_str(), 1);
    setenv("CAP_TOOLCHAIN_ARCHIVE", "/nonexistent-archive-dir", 1);
    const fs::path no_pin = fs::path(root) / "no-pin-default";
    auto r = cap::cli::resolve_project_toolchain(no_pin.string(), "", "", "",
                                                 filesystem, store_io,
                                                 runner);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::missing_resource);
    setenv("CAP_TOOLCHAIN_STORE", store_root.c_str(), 1);
    unsetenv("CAP_TOOLCHAIN_ARCHIVE");
  }

  // --- malformed user default -> invalid_input ---
  {
    const fs::path bad_home = fs::path(root) / "bad-default-home";
    write(bad_home / ".cap/config.toml", "[toolchain\nfamily = \"gcc\"\n");
    setenv("HOME", bad_home.string().c_str(), 1);
    const fs::path no_pin = fs::path(root) / "no-pin-default";
    auto r = cap::cli::resolve_project_toolchain(no_pin.string(), "", "", "",
                                                 filesystem, store_io,
                                                 runner);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input);
    setenv("HOME", default_home.string().c_str(), 1);
  }

  // --- incomplete user default section -> invalid_input ---
  {
    const fs::path partial_home = fs::path(root) / "partial-default-home";
    write(partial_home / ".cap/config.toml",
          "[toolchain]\nfamily = \"gcc\"\n");
    setenv("HOME", partial_home.string().c_str(), 1);
    const fs::path no_pin = fs::path(root) / "no-pin-default";
    auto r = cap::cli::resolve_project_toolchain(no_pin.string(), "", "", "",
                                                 filesystem, store_io,
                                                 runner);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input);
    setenv("HOME", default_home.string().c_str(), 1);
  }

  // === M2+: platform-default fallback (no pin, no user default, no
  // config tools, no flags -> resolve the host's default toolchain) ===
  {
    // A home with no ~/.cap/config.toml: no identity is configured.
    const fs::path bare_home = fs::path(root) / "bare-home";
    setenv("HOME", bare_home.string().c_str(), 1);
    unsetenv("CAP_TOOLCHAIN_REMOTE");
    unsetenv("CAP_TOOLCHAIN_ARCHIVE");
    const std::string fb_store = (fs::path(root) / "fallback-store").string();
    setenv("CAP_TOOLCHAIN_STORE", fb_store.c_str(), 1);

    // The host's default preference (gcc on linux/x86_64, clang on
    // freebsd/macos, ...); the test hosts are all supported platforms.
    const auto platform = cap::toolchain::host_platform();
    const auto pref = cap::toolchain::default_toolchain_preference(
        platform.os, platform.arch);
    assert(pref.has_value());

    /// Hand-craft one installed store entry for the host's target.
    auto make_entry = [&](const std::string &digest,
                          const std::string &family,
                          const std::string &version) {
      const fs::path entry = fs::path(fb_store) / digest;
      fs::create_directories(entry / "bin");
      const std::string hex64(64, 'a');
      write(entry / "manifest.toml",
            "manifest-version = 1\n\n[toolchain]\nfamily = \"" + family +
                "\"\nversion = \"" + version +
                "\"\ntarget = \"" + pref->target + "\"\n\n[source]\n"
                "upstream-url = \"https://example.com/x.tar.xz\"\n"
                "upstream-commit = \"" + hex64.substr(0, 40) +
                "\"\n\n[components]\ncc = \"" + hex64 +
                "\"\ncxx = \"" + hex64 + "\"\nar = \"" + hex64 + "\"\n");
      write(entry / "bin/cc", "#!/bin/sh\n");
      write(entry / "bin/cxx", "#!/bin/sh\n");
      write(entry / "bin/ar", "#!/bin/sh\n");
    };

    const fs::path bare_project = fs::path(root) / "bare-project";
    fs::create_directories(bare_project);

    // --- nothing installed, no remote -> tools stay nullopt (the
    //     caller's not-configured diagnostic still applies) ---
    {
      auto r = cap::cli::resolve_project_toolchain(
          bare_project.string(), "", "", "", filesystem, store_io, runner);
      assert(r.has_value());
      assert(!r->cc.has_value() && !r->cxx.has_value() &&
             !r->ar.has_value());
    }

    // --- installed defaults -> the highest version for the host's
    //     (family, target) wins; a wrong-family entry never matches ---
    make_entry(std::string(64, 'a'), pref->family, "1.0.0");
    make_entry(std::string(64, 'b'), "clang", "99.0.0");
    make_entry(std::string(64, 'c'), pref->family, "2.0.0");
    {
      auto r = cap::cli::resolve_project_toolchain(
          bare_project.string(), "", "", "", filesystem, store_io, runner);
      assert(r.has_value());
      const std::string chosen = fb_store + "/" + std::string(64, 'c');
      assert(r->cc && *r->cc == chosen + "/bin/cc");
      assert(r->cxx && *r->cxx == chosen + "/bin/cxx");
      assert(r->ar && *r->ar == chosen + "/bin/ar");
      assert(!r->config_path.has_value()); // tools came from the default
    }

    // --- explicit flags still win over the resolved default ---
    {
      auto r = cap::cli::resolve_project_toolchain(
          bare_project.string(), "/flag-cc", "", "", filesystem, store_io,
          runner);
      assert(r.has_value());
      assert(r->cc && *r->cc == "/flag-cc");
    }

    // --- ambiguous default (two entries at the highest version) is
    //     surfaced, not silently resolved ---
    make_entry(std::string(64, 'd'), pref->family, "2.0.0");
    {
      auto r = cap::cli::resolve_project_toolchain(
          bare_project.string(), "", "", "", filesystem, store_io, runner);
      assert(!r.has_value());
      assert(r.error().code == cap::core::ErrorCode::invalid_input);
      assert(r.error().message.find("ambiguous") != std::string::npos);
    }
  }

  std::printf("cap-cli toolchain source: all checks passed\n");
  return 0;
}
