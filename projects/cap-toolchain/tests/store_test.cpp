// cap-toolchain store test: T01 store fixtures — install, de-duplicated
// reuse, digest/component/symlink/unexpected-entry tamper rejection with
// staging cleanup, extraction-failure handling, uninstall and grammar
// validation. Bundles are synthetic (stub executables) packed on the fly
// with the host tar+zstd THROUGH the injected runner, so the extraction
// path exercised here is the production path.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <expected>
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
import cap.toolchain.bundle;
import cap.toolchain.store;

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

/// Lowercase hex of a digest.
/// @param[in] digest const cap::core::Digest& — Digest.
/// @return std::string — 64-char hex.
std::string hex(const cap::core::Digest &digest) {
  static const char k_hex[] = "0123456789abcdef";
  std::string out;
  for (std::uint8_t b : digest.bytes) {
    out.push_back(k_hex[b >> 4]);
    out.push_back(k_hex[b & 0x0F]);
  }
  return out;
}

/// A runner that always fails the child with exit 1 (extraction-failure
/// injection).
class FailingRunner final : public cap::core::IProcessRunner {
public:
  cap::core::Result<cap::core::ProcessResult>
  run(const cap::core::ProcessSpec &) const override {
    cap::core::ProcessResult result;
    result.exit_code = 1;
    result.stderr_text = "injected failure";
    return result;
  }
};

/// Bundle manifest text with the given component digests.
/// @param[in] cc_hex, cxx_hex, ar_hex const std::string& — 64-hex digests.
/// @return std::string — Manifest text.
std::string manifest_text(const std::string &cc_hex,
                          const std::string &cxx_hex,
                          const std::string &ar_hex) {
  return "manifest-version = 1\n"
         "\n[toolchain]\nfamily = \"gcc\"\nversion = \"16.2.1\"\n"
         "target = \"x86_64-linux-gnu\"\n"
         "\n[source]\n"
         "upstream-url = \"https://ftp.gnu.org/gnu/gcc/gcc-16.2.1/"
         "gcc-16.2.1.tar.xz\"\n"
         "upstream-commit = \"0123456789abcdef0123456789abcdef01234567\"\n"
         "\n[components]\ncc = \"" + cc_hex + "\"\ncxx = \"" + cxx_hex +
         "\"\nar = \"" + ar_hex + "\"\n";
}

/// Build a synthetic bundle tree (stub executables + real component
/// digests); `cc_override` corrupts the manifest cc digest for tamper
/// fixtures; `extra` adds an unexpected entry or symlink.
/// @param[in] tree const fs::path& — Tree root.
/// @param[in] cc_override std::string — Empty = correct digest.
/// @param[in] extra int — 0 none, 1 unexpected file, 2 symlink.
/// @return std::vector<std::byte> — The stub bytes.
std::vector<std::byte> build_tree(const fs::path &tree,
                                  const std::string &cc_override, int extra) {
  const std::string stub = "#!/bin/sh\nexit 0\n";
  std::vector<std::byte> stub_bytes(stub.size());
  for (std::size_t i = 0; i < stub.size(); ++i)
    stub_bytes[i] = static_cast<std::byte>(stub[i]);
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
  // All three stubs are identical; the cc digest can be overridden for
  // component-tamper fixtures.
  const std::string real_hex = hex(cap::core::Digest::from_bytes(stub_bytes));
  const std::string cc_hex = cc_override.empty() ? real_hex : cc_override;
  write_file(tree / "manifest.toml", manifest_text(cc_hex, real_hex, real_hex));
  if (extra == 1)
    write_file(tree / "bin/extra", "not allowed\n");
  if (extra == 2)
    fs::create_symlink("/etc", tree / "lib/link");
  return stub_bytes;
}

/// Pack a tree into a .tar.zst via tar+zstd through the runner (the
/// production extraction path in mirror image). The runner uses an empty
/// environment, so the tools must be absolute paths (argv-supplied).
/// @param[in] tree const fs::path& — Tree root.
/// @param[in] work const fs::path& — Scratch directory for intermediates.
/// @param[in] runner cap::core::IProcessRunner& — Process seam.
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
  fs::remove(tar_path);
  fs::remove(zst_path);
  cap::core::ProcessSpec tar_spec;
  tar_spec.argv = {tar_tool, "-cf", tar_path.string(), "-C", tree.string(),
                   "manifest.toml", "bin", "lib", "include"};
  auto tar_result = runner.run(tar_spec);
  assert(tar_result.has_value());
  assert(tar_result->exit_code == 0);
  cap::core::ProcessSpec zstd_spec;
  zstd_spec.argv = {zstd_tool, "-f", "-o", zst_path.string(), tar_path.string()};
  auto zstd_result = runner.run(zstd_spec);
  assert(zstd_result.has_value());
  assert(zstd_result->exit_code == 0);
  auto bytes = filesystem.read(zst_path.string());
  assert(bytes.has_value());
  return std::move(*bytes);
}

/// A store IO seam delegating to the real local implementation except for
/// injected failures (T01 interrupted-install fixtures without ENOSPC).
struct FaultyIo final : cap::toolchain::IStoreIo {
  cap::toolchain::LocalStoreIo real;
  bool fail_rename = false;
  bool fail_temp = false;
  bool fail_list = false;
  bool fail_remove = false;

  cap::core::Status
  create_directories(const std::string &path) const override {
    return real.create_directories(path);
  }
  cap::core::Status rename(const std::string &from,
                           const std::string &to) const override {
    if (fail_rename)
      return std::unexpected(cap::core::Diagnostic{
          cap::core::ErrorCode::transient_io, cap::core::Severity::error,
          "injected rename failure", {}, {}, {}});
    return real.rename(from, to);
  }
  cap::core::Status remove_tree(const std::string &path) const override {
    if (fail_remove)
      return std::unexpected(cap::core::Diagnostic{
          cap::core::ErrorCode::transient_io, cap::core::Severity::error,
          "injected remove failure", {}, {}, {}});
    return real.remove_tree(path);
  }
  cap::core::Status
  create_temp_dir(const std::string &parent, const std::string &prefix,
                  std::string &out) const override {
    if (fail_temp)
      return std::unexpected(cap::core::Diagnostic{
          cap::core::ErrorCode::transient_io, cap::core::Severity::error,
          "injected temp-dir failure", {}, {}, {}});
    return real.create_temp_dir(parent, prefix, out);
  }
  bool exists(const std::string &path) const override {
    return real.exists(path);
  }
  cap::core::Result<std::vector<cap::toolchain::StoreEntry>>
  list_tree(const std::string &root) const override {
    if (fail_list)
      return std::unexpected(cap::core::Diagnostic{
          cap::core::ErrorCode::transient_io, cap::core::Severity::error,
          "injected list failure", {}, {}, {}});
    return real.list_tree(root);
  }
};

} // namespace

/// @param[in] argc int — Argument count; must equal three.
/// @param[in] argv char** — Program name, absolute tar path, absolute zstd
///        path.
/// @return int — Zero when all checks pass.
/// @throws std::exception If filesystem/IO/process operations fail.
int main(int argc, char **argv) {
  assert(argc == 3);
  const std::string tar_tool = argv[1];
  const std::string zstd_tool = argv[2];
  char tmpl[] = "/tmp/cap-store-test-XXXXXX";
  char *root = mkdtemp(tmpl);
  assert(root != nullptr);
  const fs::path work(root);

  cap::core::LocalFileSystem filesystem;
  cap::core::LocalProcessRunner runner;
  cap::toolchain::LocalStoreIo io;

  // --- 1. valid bundle installs ---
  const fs::path tree1 = work / "tree1";
  build_tree(tree1, "", 0);
  const auto archive1 = pack_tree(tree1, work, runner, tar_tool, zstd_tool);
  const std::string digest1 = hex(cap::core::Digest::from_bytes(archive1));

  const std::string store_root = (work / "store").string();
  auto installed = cap::toolchain::install_verified_bundle(
      store_root, archive1, digest1, tar_tool, zstd_tool, filesystem, runner, io);
  if (!installed.has_value())
    std::fprintf(stderr, "install failed: %s\n",
                 installed.error().message.c_str());
  assert(installed.has_value());
  assert(installed->digest == digest1);
  assert(installed->root == store_root + "/" + digest1);
  assert(io.exists(installed->root));
  // layout + manifest inside the store
  auto listing = io.list_tree(installed->root);
  assert(listing.has_value());
  bool saw_manifest = false, saw_cc = false;
  for (const auto &entry : listing.value()) {
    if (entry.path == installed->root + "/manifest.toml") {
      assert(entry.is_regular && !entry.is_symlink);
      saw_manifest = true;
    }
    if (entry.path == installed->root + "/bin/cc") {
      assert(entry.is_regular && entry.executable && !entry.is_symlink);
      saw_cc = true;
    }
    assert(!entry.is_symlink); // no symlinks anywhere in a valid install
  }
  assert(saw_manifest && saw_cc);
  auto stored_manifest = filesystem.read(installed->root + "/manifest.toml");
  assert(stored_manifest.has_value());
  auto parsed_manifest = cap::toolchain::parse_bundle_manifest(
      std::string(reinterpret_cast<const char *>(stored_manifest->data()),
                  stored_manifest->size()),
      installed->root + "/manifest.toml");
  assert(parsed_manifest.has_value());

  // --- 2. de-duplicated reuse (marker survives: no re-extraction) ---
  write_file(installed->root + "/marker", "x");
  auto again = cap::toolchain::install_verified_bundle(
      store_root, archive1, digest1, tar_tool, zstd_tool, filesystem, runner, io);
  assert(again.has_value());
  assert(again->root == installed->root);
  assert(fs::exists(installed->root + "/marker"));
  fs::remove(installed->root + "/marker");

  // --- 3. wrong expected digest -> integrity_failure, nothing installed ---
  {
    auto bad = cap::toolchain::install_verified_bundle(
        store_root, archive1, std::string(64, '0'), tar_tool, zstd_tool, filesystem, runner, io);
    assert(!bad.has_value());
    assert(bad.error().code == cap::core::ErrorCode::integrity_failure);
  }

  // --- 4. component-digest tamper -> integrity_failure + staging cleanup ---
  const fs::path tree2 = work / "tree2";
  build_tree(tree2, std::string(64, 'd'), 0); // manifest cc digest wrong
  const auto archive2 = pack_tree(tree2, work, runner, tar_tool, zstd_tool);
  const std::string digest2 = hex(cap::core::Digest::from_bytes(archive2));
  {
    auto bad = cap::toolchain::install_verified_bundle(
        store_root, archive2, digest2, tar_tool, zstd_tool, filesystem, runner, io);
    assert(!bad.has_value());
    assert(bad.error().code == cap::core::ErrorCode::integrity_failure);
    assert(bad.error().message.find("component digest mismatch") !=
           std::string::npos);
    assert(!io.exists(store_root + "/" + digest2));
  }

  // --- 5. symlink entry -> integrity_failure + cleanup ---
  const fs::path tree3 = work / "tree3";
  build_tree(tree3, "", 2); // lib/link symlink
  const auto archive3 = pack_tree(tree3, work, runner, tar_tool, zstd_tool);
  const std::string digest3 = hex(cap::core::Digest::from_bytes(archive3));
  {
    auto bad = cap::toolchain::install_verified_bundle(
        store_root, archive3, digest3, tar_tool, zstd_tool, filesystem, runner, io);
    assert(!bad.has_value());
    assert(bad.error().code == cap::core::ErrorCode::integrity_failure);
    assert(bad.error().message.find("symlink") != std::string::npos);
    assert(!io.exists(store_root + "/" + digest3));
  }

  // --- 6. unexpected entry -> integrity_failure + cleanup ---
  const fs::path tree4 = work / "tree4";
  build_tree(tree4, "", 1); // bin/extra
  const auto archive4 = pack_tree(tree4, work, runner, tar_tool, zstd_tool);
  const std::string digest4 = hex(cap::core::Digest::from_bytes(archive4));
  {
    auto bad = cap::toolchain::install_verified_bundle(
        store_root, archive4, digest4, tar_tool, zstd_tool, filesystem, runner, io);
    assert(!bad.has_value());
    assert(bad.error().code == cap::core::ErrorCode::integrity_failure);
    assert(bad.error().message.find("unexpected bundle entry") !=
           std::string::npos);
    assert(!io.exists(store_root + "/" + digest4));
  }

  // --- 7. extraction failure -> transient_io + staging cleanup ---
  {
    FailingRunner failing;
    auto bad = cap::toolchain::install_verified_bundle(
        store_root, archive2, digest2, tar_tool, zstd_tool, filesystem, failing, io);
    assert(!bad.has_value());
    assert(bad.error().code == cap::core::ErrorCode::transient_io);
    assert(!io.exists(store_root + "/" + digest2));
  }

  // --- no .staging-* leftovers anywhere in the store root ---
  {
    auto store_listing = io.list_tree(store_root);
    assert(store_listing.has_value());
    for (const auto &entry : store_listing.value())
      assert(entry.path.find(".staging-") == std::string::npos);
  }

  // --- 8. grammar validation ---
  {
    auto bad = cap::toolchain::install_verified_bundle(
        store_root, archive1, "not-a-digest", tar_tool, zstd_tool, filesystem, runner, io);
    assert(!bad.has_value());
    assert(bad.error().code == cap::core::ErrorCode::invalid_input);
    auto bad_root = cap::toolchain::install_verified_bundle(
        "relative/store", archive1, digest1, tar_tool, zstd_tool, filesystem, runner, io);
    assert(!bad_root.has_value());
    assert(bad_root.error().code == cap::core::ErrorCode::invalid_input);
    auto bad_uninstall =
        cap::toolchain::uninstall_toolchain(store_root, "nope", io);
    assert(!bad_uninstall.has_value());
    assert(bad_uninstall.error().code == cap::core::ErrorCode::invalid_input);
  }

  // --- 9. uninstall ---
  {
    auto removed = cap::toolchain::uninstall_toolchain(store_root, digest1, io);
    assert(removed.has_value());
    assert(!io.exists(store_root + "/" + digest1));
    auto missing = cap::toolchain::uninstall_toolchain(store_root, digest1, io);
    assert(!missing.has_value());
    assert(missing.error().code == cap::core::ErrorCode::missing_resource);
  }

  // --- 10. fault injection through the IStoreIo seam (T01
  // interrupted-install fixtures: staging cleanup with nothing installed)
  // ---
  {
    FaultyIo fio;
    // Baseline install through the seam succeeds.
    auto base = cap::toolchain::install_verified_bundle(
        store_root, archive1, digest1, tar_tool, zstd_tool, filesystem,
        runner, fio);
    assert(base.has_value());
    assert(fio.exists(store_root + "/" + digest1));
    auto uninstalled =
        cap::toolchain::uninstall_toolchain(store_root, digest1, fio);
    assert(uninstalled.has_value());

    // Staging creation failure: nothing to clean up, nothing installed.
    fio.fail_temp = true;
    auto no_temp = cap::toolchain::install_verified_bundle(
        store_root, archive1, digest1, tar_tool, zstd_tool, filesystem,
        runner, fio);
    assert(!no_temp.has_value());
    assert(no_temp.error().code == cap::core::ErrorCode::transient_io);
    fio.fail_temp = false;

    // Listing failure after extraction: staging removed, nothing installed.
    fio.fail_list = true;
    auto no_list = cap::toolchain::install_verified_bundle(
        store_root, archive1, digest1, tar_tool, zstd_tool, filesystem,
        runner, fio);
    assert(!no_list.has_value());
    assert(no_list.error().code == cap::core::ErrorCode::transient_io);
    fio.fail_list = false;
    assert(!fio.exists(store_root + "/" + digest1));

    // Commit-rename failure: staging removed, nothing installed.
    fio.fail_rename = true;
    auto no_rename = cap::toolchain::install_verified_bundle(
        store_root, archive1, digest1, tar_tool, zstd_tool, filesystem,
        runner, fio);
    assert(!no_rename.has_value());
    assert(no_rename.error().code == cap::core::ErrorCode::transient_io);
    fio.fail_rename = false;
    assert(!fio.exists(store_root + "/" + digest1));

    // No .staging-* leftovers in any failed install.
    for (const auto &entry : fs::directory_iterator(store_root)) {
      assert(entry.path().filename().string().rfind(".staging-", 0) != 0);
    }

    // Uninstall remove failure surfaces; the toolchain stays installed
    // until removal actually succeeds.
    auto reinstall = cap::toolchain::install_verified_bundle(
        store_root, archive1, digest1, tar_tool, zstd_tool, filesystem,
        runner, fio);
    assert(reinstall.has_value());
    fio.fail_remove = true;
    auto bad_remove =
        cap::toolchain::uninstall_toolchain(store_root, digest1, fio);
    assert(!bad_remove.has_value());
    assert(bad_remove.error().code == cap::core::ErrorCode::transient_io);
    assert(fio.exists(store_root + "/" + digest1));
    fio.fail_remove = false;
    auto final_remove =
        cap::toolchain::uninstall_toolchain(store_root, digest1, fio);
    assert(final_remove.has_value());
    assert(!fio.exists(store_root + "/" + digest1));
  }

  // --- select_installed_default: highest version per (family, target) ---
  {
    const std::string dstore = (work / "default-store").string();

    /// Hand-craft one store entry (digest dir + manifest + tools).
    auto make_entry = [&](const std::string &digest,
                          const std::string &family,
                          const std::string &version) {
      const fs::path entry = fs::path(dstore) / digest;
      fs::create_directories(entry / "bin");
      const std::string hex64(64, 'a');
      write_file(entry / "manifest.toml",
                 "manifest-version = 1\n\n[toolchain]\nfamily = \"" + family +
                     "\"\nversion = \"" + version +
                     "\"\ntarget = \"x86_64-linux-gnu\"\n\n[source]\n"
                     "upstream-url = \"https://example.com/x.tar.xz\"\n"
                     "upstream-commit = \"" + hex64.substr(0, 40) +
                     "\"\n\n[components]\ncc = \"" + hex64 +
                     "\"\ncxx = \"" + hex64 + "\"\nar = \"" + hex64 + "\"\n");
      write_file(entry / "bin/cc", "#!/bin/sh\n");
      write_file(entry / "bin/cxx", "#!/bin/sh\n");
      write_file(entry / "bin/ar", "#!/bin/sh\n");
    };

    // --- missing store root -> missing_resource ---
    {
      auto r = cap::toolchain::select_installed_default(
          dstore, "gcc", "x86_64-linux-gnu", filesystem, io);
      assert(!r.has_value());
      assert(r.error().code == cap::core::ErrorCode::missing_resource);
    }

    // --- a wrong family never matches ---
    make_entry(std::string(64, 'a'), "clang", "1.0.0");
    {
      auto r = cap::toolchain::select_installed_default(
          dstore, "gcc", "x86_64-linux-gnu", filesystem, io);
      assert(!r.has_value());
      assert(r.error().code == cap::core::ErrorCode::missing_resource);
    }

    // --- the highest version for (family, target) wins (numeric segment
    //     compare: 16.10.0 > 16.2.0) ---
    make_entry(std::string(64, 'b'), "gcc", "16.1.0");
    make_entry(std::string(64, 'c'), "gcc", "16.2.0");
    make_entry(std::string(64, 'd'), "gcc", "16.10.0");
    {
      auto r = cap::toolchain::select_installed_default(
          dstore, "gcc", "x86_64-linux-gnu", filesystem, io);
      assert(r.has_value());
      assert(r->digest == std::string(64, 'd'));
      assert(r->root == dstore + "/" + std::string(64, 'd'));
      assert(r->cc == r->root + "/bin/cc");
      assert(r->cxx == r->root + "/bin/cxx");
      assert(r->ar == r->root + "/bin/ar");
    }

    // --- a different target never matches ---
    {
      auto r = cap::toolchain::select_installed_default(
          dstore, "gcc", "aarch64-linux-gnu", filesystem, io);
      assert(!r.has_value());
      assert(r.error().code == cap::core::ErrorCode::missing_resource);
    }

    // --- ambiguous: two entries at the highest version -> invalid_input
    //     (ambiguity is reported before completeness) ---
    make_entry(std::string(64, 'e'), "gcc", "16.10.0");
    fs::remove(fs::path(dstore) / std::string(64, 'e') / "bin/ar");
    {
      auto r = cap::toolchain::select_installed_default(
          dstore, "gcc", "x86_64-linux-gnu", filesystem, io);
      assert(!r.has_value());
      assert(r.error().code == cap::core::ErrorCode::invalid_input);
      assert(r.error().message.find("ambiguous") != std::string::npos);
    }

    // --- the lone highest-version entry is incomplete -> integrity_failure ---
    fs::remove_all(fs::path(dstore) / std::string(64, 'd'));
    {
      auto r = cap::toolchain::select_installed_default(
          dstore, "gcc", "x86_64-linux-gnu", filesystem, io);
      assert(!r.has_value());
      assert(r.error().code == cap::core::ErrorCode::integrity_failure);
    }
  }

  std::printf("cap-toolchain store: all checks passed\n");
  return 0;
}
