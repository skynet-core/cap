// cap-cli toolchain command test: `cap toolchain install|list` against a
// signed synthetic archive. The test generates its own ed25519 keypair and
// signs the catalog with openssl THROUGH the injected process runner (the
// house DI pattern — same as store_test's tar/zstd usage), so the happy
// path exercises the real signature verification with a test-local anchor;
// the embedded-anchor CLI path is covered by its fail-closed diagnostic.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include <unistd.h>

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.core.process;
import cap.toolchain.ed25519;
import cap.toolchain.provision;
import cap.toolchain.store;
import cap.cli.toolchain_command;

namespace {
namespace fs = std::filesystem;

/// Write a file, creating parents.
/// @param[in] path const fs::path& — File.
/// @param[in] text std::string_view — Contents.
/// @throws std::exception If IO fails.
void write_file(const fs::path &path, std::string_view text) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  assert(out);
  out << text;
}

/// Read a whole file.
/// @param[in] path const fs::path& — File.
/// @return std::string — Owned contents.
/// @throws std::exception If IO fails.
std::string read_file(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);
  assert(in);
  return {(std::istreambuf_iterator<char>(in)), {}};
}

/// Run a tool through the runner; assert success.
/// @param[in] runner const cap::core::IProcessRunner& — Process seam.
/// @param[in] argv const std::vector<std::string>& — Direct argv.
/// @return cap::core::ProcessResult — The result.
cap::core::ProcessResult run_ok(const cap::core::IProcessRunner &runner,
                                const std::vector<std::string> &argv) {
  cap::core::ProcessSpec spec;
  spec.argv = argv;
  auto result = runner.run(spec);
  assert(result.has_value());
  assert(result->exit_code == 0);
  return *result;
}

/// Standard-alphabet base64 encode.
/// @param[in] bytes std::span<const std::byte> — Input.
/// @return std::string — Encoded (no padding needed for our lengths).
std::string base64(std::span<const std::byte> bytes) {
  static const char k_alphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  std::size_t i = 0;
  for (; i + 3 <= bytes.size(); i += 3) {
    const std::uint32_t v = (static_cast<std::uint32_t>(bytes[i]) << 16) |
                            (static_cast<std::uint32_t>(bytes[i + 1]) << 8) |
                            static_cast<std::uint32_t>(bytes[i + 2]);
    out.push_back(k_alphabet[(v >> 18) & 63]);
    out.push_back(k_alphabet[(v >> 12) & 63]);
    out.push_back(k_alphabet[(v >> 6) & 63]);
    out.push_back(k_alphabet[v & 63]);
  }
  if (i < bytes.size()) {
    std::uint32_t v = static_cast<std::uint32_t>(bytes[i]) << 16;
    const std::size_t remaining = bytes.size() - i;
    if (remaining == 2)
      v |= static_cast<std::uint32_t>(bytes[i + 1]) << 8;
    out.push_back(k_alphabet[(v >> 18) & 63]);
    out.push_back(k_alphabet[(v >> 12) & 63]);
    out.push_back(remaining == 2 ? k_alphabet[(v >> 6) & 63] : '=');
    out.push_back('=');
  }
  return out;
}

/// Lowercase hex of bytes (any integer byte type).
/// @param[in] bytes std::span<const T> — Input.
/// @return std::string — 2 chars per byte.
template <typename T>
std::string to_hex(std::span<const T> bytes) {
  static const char k_hex[] = "0123456789abcdef";
  std::string out;
  for (const auto b : bytes) {
    const auto v = static_cast<unsigned>(b);
    out.push_back(k_hex[v >> 4]);
    out.push_back(k_hex[v & 0x0F]);
  }
  return out;
}

} // namespace

/// @param[in] argc int — Must equal four.
/// @param[in] argv char** — Program name, absolute openssl, tar, zstd paths.
/// @return int — Zero when all checks pass.
/// @throws std::exception If filesystem/IO/process operations fail.
int main(int argc, char **argv) {
  assert(argc == 4);
  const std::string openssl = argv[1], tar_tool = argv[2],
                    zstd_tool = argv[3];

  char tmpl[] = "/tmp/cap-toolchain-cmd-test-XXXXXX";
  char *root = mkdtemp(tmpl);
  assert(root != nullptr);
  const fs::path work(root);

  cap::core::LocalFileSystem filesystem;
  cap::core::LocalProcessRunner runner;
  cap::toolchain::LocalStoreIo io;

  // --- 1. test-local ed25519 keypair (openssl via the runner) ---
  run_ok(runner, {openssl, "genpkey", "-algorithm", "ED25519",
                  "-out", (work / "keys.pem").string()});
  run_ok(runner, {openssl, "pkey", "-in", (work / "keys.pem").string(),
                  "-pubout", "-outform", "DER", "-out",
                  (work / "pub.der").string()});
  const std::string der = read_file(work / "pub.der");
  assert(der.size() == 44);
  assert(static_cast<unsigned char>(der[0]) == 0x30 &&
         static_cast<unsigned char>(der[1]) == 0x2a);
  const std::string anchor_text = der.substr(12); // raw 32-byte public key
  std::vector<std::byte> anchor(anchor_text.size());
  for (std::size_t i = 0; i < anchor.size(); ++i)
    anchor[i] = static_cast<std::byte>(static_cast<unsigned char>(anchor_text[i]));

  // --- 2. synthetic bundle tree (stub tools, real component digests) ---
  const fs::path tree = work / "tree";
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
  std::vector<std::byte> stub_bytes(stub.size());
  for (std::size_t i = 0; i < stub.size(); ++i)
    stub_bytes[i] = static_cast<std::byte>(stub[i]);
  const std::string stub_hex = to_hex(std::span<const std::uint8_t>(
      cap::core::Digest::from_bytes(stub_bytes).bytes));
  write_file(tree / "manifest.toml",
             "manifest-version = 1\n\n[toolchain]\nfamily = \"gcc\"\n"
             "version = \"16.2.0\"\ntarget = \"x86_64-linux-gnu\"\n\n"
             "[source]\nupstream-url = \"https://example.com/gcc.tar.xz\"\n"
             "upstream-commit = \""
             "0123456789abcdef0123456789abcdef01234567\"\n\n"
             "[components]\ncc = \"" + stub_hex + "\"\ncxx = \"" + stub_hex +
             "\"\nar = \"" + stub_hex + "\"\n");

  // --- 3. pack the archive folder (bundle + catalog + signature) ---
  const fs::path archive = work / "archive";
  fs::create_directories(archive);
  const std::string bundle_name = "gcc-16.2.0-x86_64-linux-gnu.tar.zst";
  run_ok(runner, {tar_tool, "-cf", (work / "bundle.tar").string(), "-C",
                  tree.string(), "manifest.toml", "bin", "lib", "include"});
  run_ok(runner, {zstd_tool, "-f", "-o", (archive / bundle_name).string(),
                  (work / "bundle.tar").string()});
  const std::string bundle_bytes = read_file(archive / bundle_name);
  std::vector<std::byte> bundle_raw(bundle_bytes.size());
  for (std::size_t i = 0; i < bundle_raw.size(); ++i)
    bundle_raw[i] = static_cast<std::byte>(
        static_cast<unsigned char>(bundle_bytes[i]));
  const std::string bundle_sha =
      to_hex(std::span<const std::uint8_t>(
          cap::core::Digest::from_bytes(bundle_raw).bytes));
  const std::string bundle_size = std::to_string(bundle_raw.size());
  const std::string catalog =
      "catalog-version = 1\n\n[[toolchain]]\n"
      "id      = \"gcc-16.2.0-x86_64-linux-gnu\"\n"
      "family  = \"gcc\"\nversion = \"16.2.0\"\n"
      "target  = \"x86_64-linux-gnu\"\nsha256  = \"" + bundle_sha +
      "\"\nsize    = " + bundle_size + "\npath    = \"" + bundle_name +
      "\"\n";
  write_file(archive / "catalog.toml", catalog);

  // --- 4. sign the catalog; build the minisig file ---
  run_ok(runner, {openssl, "pkeyutl", "-sign", "-inkey",
                  (work / "keys.pem").string(), "-rawin",
                  "-in", (archive / "catalog.toml").string(), "-out",
                  (work / "sig.bin").string()});
  const std::string sig = read_file(work / "sig.bin");
  assert(sig.size() == 64);
  std::vector<std::byte> sig_bytes(sig.size());
  for (std::size_t i = 0; i < sig.size(); ++i)
    sig_bytes[i] = static_cast<std::byte>(static_cast<unsigned char>(sig[i]));
  const auto anchor_digest = cap::toolchain::sha512(
      std::span<const std::byte>(anchor));
  std::vector<std::byte> payload;
  payload.insert(payload.end(), sig_bytes.begin(), sig_bytes.end());
  payload.insert(payload.end(), anchor_digest.begin(),
                 anchor_digest.begin() + 8);
  write_file(archive / "catalog.toml.minisig",
             "untrusted comment: cap toolchain command test signature\n" +
                 base64(payload) + "\n");

  // --- 5. install happy path ---
  const std::string store = (work / "store").string();
  auto installed = cap::cli::toolchain_install(
      archive.string(), store, std::span<const std::byte>(anchor), tar_tool,
      zstd_tool, filesystem, runner, io);
  if (!installed.has_value())
    std::fprintf(stderr, "install failed: %s\n",
                 installed.error().message.c_str());
  assert(installed.has_value());
  assert(installed->lines.size() == 1);
  assert(installed->lines[0].starts_with("installed: gcc-16.2.0-x86_64-linux-gnu "));
  assert(installed->lines[0].find(bundle_sha) != std::string::npos);
  assert(io.exists(store + "/" + bundle_sha + "/bin/cc"));

  // --- 5b. M2 auto-provisioning: provision_pinned from the signed archive ---
  {
    const std::string prov_store = (work / "store-prov").string();
    auto sel = cap::toolchain::provision_pinned(
        archive.string(), prov_store, "gcc", "16.2.0", "x86_64-linux-gnu",
        std::span<const std::byte>(anchor), tar_tool, zstd_tool, filesystem,
        runner, io);
    assert(sel.has_value());
    if (!sel.has_value())
      std::fprintf(stderr, "provision failed: %s\n",
                   sel.error().message.c_str());
    assert(sel->root == prov_store + "/" + bundle_sha);
    assert(sel->cxx == sel->root + "/bin/cxx");
    assert(io.exists(sel->cxx));
  }
  {
    // wrong identity -> missing_resource (catalog lists what it has)
    auto sel = cap::toolchain::provision_pinned(
        archive.string(), (work / "store-prov2").string(), "gcc", "99.0.0",
        "x86_64-linux-gnu", std::span<const std::byte>(anchor), tar_tool,
        zstd_tool, filesystem, runner, io);
    assert(!sel.has_value());
    assert(sel.error().code == cap::core::ErrorCode::missing_resource);
    assert(sel.error().message.find("no entry for pinned toolchain") !=
           std::string::npos);
  }
  {
    // wrong anchor -> integrity_failure; empty anchor -> invalid_input
    const std::vector<std::byte> wrong(32, std::byte{0});
    auto sel = cap::toolchain::provision_pinned(
        archive.string(), (work / "store-prov3").string(), "gcc", "16.2.0",
        "x86_64-linux-gnu", std::span<const std::byte>(wrong), tar_tool,
        zstd_tool, filesystem, runner, io);
    assert(!sel.has_value());
    assert(sel.error().code == cap::core::ErrorCode::integrity_failure);
    auto none = cap::toolchain::provision_pinned(
        archive.string(), (work / "store-prov4").string(), "gcc", "16.2.0",
        "x86_64-linux-gnu", std::span<const std::byte>{}, tar_tool, zstd_tool,
        filesystem, runner, io);
    assert(!none.has_value());
    assert(none.error().code == cap::core::ErrorCode::invalid_input);
  }

  // --- 6. wrong anchor -> integrity_failure; empty anchor -> invalid_input ---
  {
    const std::vector<std::byte> wrong(32, std::byte{0});
    auto r = cap::cli::toolchain_install(
        archive.string(), (work / "store2").string(),
        std::span<const std::byte>(wrong), tar_tool, zstd_tool, filesystem,
        runner, io);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::integrity_failure);
  }
  {
    auto r = cap::cli::toolchain_install(
        archive.string(), (work / "store3").string(), std::span<const std::byte>{},
        tar_tool, zstd_tool, filesystem, runner, io);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input);
  }

  // --- 7. tampered catalog -> integrity_failure ---
  {
    const fs::path tampered = work / "tampered";
    fs::create_directories(tampered);
    fs::copy_file(archive / bundle_name, tampered / bundle_name);
    std::string bad_catalog = catalog;
    bad_catalog.replace(bad_catalog.find("16.2.0"), 6, "16.2.9");
    write_file(tampered / "catalog.toml", bad_catalog);
    fs::copy_file(archive / "catalog.toml.minisig",
                  tampered / "catalog.toml.minisig");
    auto r = cap::cli::toolchain_install(
        tampered.string(), (work / "store4").string(),
        std::span<const std::byte>(anchor), tar_tool, zstd_tool, filesystem,
        runner, io);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::integrity_failure);
  }

  // --- 8. list ---
  {
    auto listed = cap::cli::toolchain_list(store, filesystem, io);
    assert(listed.has_value());
    bool saw_entry = false;
    for (const auto &line : listed->lines)
      if (line.find(bundle_sha) != std::string::npos &&
          line.find("gcc 16.2.0 x86_64-linux-gnu") != std::string::npos)
        saw_entry = true;
    assert(saw_entry);
  }
  {
    auto empty = cap::cli::toolchain_list((work / "empty-store").string(),
                                          filesystem, io);
    assert(empty.has_value());
    bool saw_note = false;
    for (const auto &line : empty->lines)
      if (line == "(no toolchains installed)")
        saw_note = true;
    assert(saw_note);
  }

  // --- 9. CLI parse errors ---
  {
    const std::vector<std::string_view> a1{"bogus"};
    auto r1 = cap::cli::run_toolchain_command(a1);
    assert(!r1.has_value());
    assert(r1.error().code == cap::core::ErrorCode::invalid_input);
    const std::vector<std::string_view> a2{"install"};
    auto r2 = cap::cli::run_toolchain_command(a2);
    assert(!r2.has_value());
    const std::vector<std::string_view> a3{"list", "extra"};
    auto r3 = cap::cli::run_toolchain_command(a3);
    assert(!r3.has_value());
    const std::vector<std::string_view> a4{"list", "--wat"};
    auto r4 = cap::cli::run_toolchain_command(a4);
    assert(!r4.has_value());
  }

  // --- 10. CLI entry paths (run_toolchain_command) ---
  {
    // list via the --store flag.
    const std::vector<std::string_view> a{"list", "--store", store};
    auto r = cap::cli::run_toolchain_command(a);
    assert(r.has_value());
    bool saw = false;
    for (const auto &line : r->lines)
      if (line.find(bundle_sha) != std::string::npos)
        saw = true;
    assert(saw);
  }
  {
    // list via the CAP_TOOLCHAIN_STORE environment.
    setenv("CAP_TOOLCHAIN_STORE", store.c_str(), 1);
    const std::vector<std::string_view> a{"list"};
    auto r = cap::cli::run_toolchain_command(a);
    assert(r.has_value());
    unsetenv("CAP_TOOLCHAIN_STORE");
  }
  {
    // list via the HOME fallback (~/.cap/toolchains, absent here).
    const std::string fake_home = (work / "cli-home").string();
    setenv("HOME", fake_home.c_str(), 1);
    const std::vector<std::string_view> a{"list"};
    auto r = cap::cli::run_toolchain_command(a);
    assert(r.has_value());
    bool note = false;
    for (const auto &line : r->lines)
      if (line == "(no toolchains installed)")
        note = true;
    assert(note);
  }
  {
    // .staging-* entries are skipped; an invalid manifest reports inline.
    fs::create_directories(store + "/.staging-fake");
    write_file(store + "/" + std::string(64, 'a') + "/manifest.toml",
               "garbage");
    setenv("CAP_TOOLCHAIN_STORE", store.c_str(), 1);
    const std::vector<std::string_view> a{"list"};
    auto r = cap::cli::run_toolchain_command(a);
    assert(r.has_value());
    bool saw_invalid = false;
    for (const auto &line : r->lines) {
      assert(line.find(".staging-") == std::string::npos);
      if (line.find("(invalid manifest)") != std::string::npos)
        saw_invalid = true;
    }
    assert(saw_invalid);
    unsetenv("CAP_TOOLCHAIN_STORE");
  }
  {
    // install via the CLI entry: the test archive is signed with the TEST
    // key while the binary's embedded anchor is the dev key (or absent in
    // a keyless build) — the flow must fail closed with a structured
    // diagnostic; which code depends on the build's anchor state, so both
    // are accepted (the CLI parse/flow path is what this covers).
    const std::vector<std::string_view> a{
        "install", archive.string(), "--store",
        (work / "cli-store").string()};
    auto r = cap::cli::run_toolchain_command(a);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::integrity_failure ||
           r.error().code == cap::core::ErrorCode::invalid_input);
  }

  std::printf("cap-cli toolchain command: all checks passed\n");
  return 0;
}
