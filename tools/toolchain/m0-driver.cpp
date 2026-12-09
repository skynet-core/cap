// M0 pipeline driver (dev harness, not the cap CLI): exercises the frozen
// T01 lifecycle end to end against a local-folder archive —
// fetch catalog + signature → verify the ed25519 signature against the
// anchor → parse → fetch the bundle → verify digest/size → install into the
// content-addressed store → (optional) probe the installed tools through
// cap.toolchain.host.
//
// The anchor is an argv-supplied 32-byte-hex public key file for M0; the
// cap CLI's embedded trust anchor (compile-time constant) lands with the
// M1/M2 wiring.
//
// usage: m0-driver <archive-dir> <store-root> <tar-tool> <zstd-tool>
//                  <anchor-pub-hex-file> [--probe]
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <span>
#include <string>
#include <vector>

import cap.core.diagnostic;
import cap.core.digest;
import cap.core.filesystem;
import cap.core.process;
import cap.toolchain.archive;
import cap.toolchain.catalog;
import cap.toolchain.host;
import cap.toolchain.store;

namespace {

/// Read a whole file into bytes.
/// @param[in] path const std::string& — File.
/// @return std::vector<std::byte> — Owned bytes (empty when unreadable).
std::vector<std::byte> read_file(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return {};
  const std::string text((std::istreambuf_iterator<char>(in)), {});
  std::vector<std::byte> out(text.size());
  for (std::size_t i = 0; i < text.size(); ++i)
    out[i] = static_cast<std::byte>(text[i]);
  return out;
}

/// Decode a 64-char hex string to 32 bytes.
/// @param[in] hex std::string_view — Hex text.
/// @param[out] out std::vector<std::byte>& — 32 bytes (cleared first).
/// @return bool — True on success.
bool hex32(std::string_view hex, std::vector<std::byte> &out) {
  out.clear();
  if (hex.size() != 64)
    return false;
  for (std::size_t i = 0; i < 64; i += 2) {
    const std::string byte_hex(hex.substr(i, 2));
    char *end = nullptr;
    const long v = std::strtol(byte_hex.c_str(), &end, 16);
    if (end == byte_hex.c_str() || *end != '\0')
      return false;
    out.push_back(static_cast<std::byte>(static_cast<unsigned>(v)));
  }
  return out.size() == 32;
}

/// Lowercase hex of bytes.
/// @param[in] bytes std::span<const std::byte> — Input.
/// @return std::string — 2 chars per byte.
std::string to_hex(std::span<const std::byte> bytes) {
  static const char k_hex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const auto b : bytes) {
    const auto v = static_cast<unsigned>(b);
    out.push_back(k_hex[v >> 4]);
    out.push_back(k_hex[v & 0x0F]);
  }
  return out;
}

} // namespace

/// @return int — 0 on success; nonzero on any pipeline failure.
/// @throws std::exception If file reads or allocation fail.
int main(int argc, char **argv) {
  bool probe = false;
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--probe")
      probe = true;
    else
      args.emplace_back(argv[i]);
  }
  if (args.size() != 5) {
    std::fprintf(stderr,
                 "usage: m0-driver <archive-dir> <store-root> <tar-tool> "
                 "<zstd-tool> <anchor-pub-hex-file> [--probe]\n");
    return 2;
  }
  // Canonicalize argv paths (absolute + symlink-resolved where they exist;
  // the store root may not exist yet — absolute() covers it).
  const auto canon = [](const std::string &p) {
    std::error_code ec;
    const auto c = std::filesystem::canonical(p, ec);
    return ec ? std::filesystem::absolute(p).string() : c.string();
  };
  const std::string archive_dir = canon(args[0]), store_root = canon(args[1]),
                    tar_tool = canon(args[2]), zstd_tool = canon(args[3]),
                    anchor_file = canon(args[4]);

  cap::core::LocalFileSystem filesystem;
  cap::core::LocalProcessRunner runner;
  cap::toolchain::LocalStoreIo io;
  cap::toolchain::LocalFolderArchive archive(archive_dir, filesystem);

  // 1. Fetch + verify the signed catalog.
  auto catalog_bytes = archive.fetch_catalog();
  if (!catalog_bytes) {
    std::fprintf(stderr, "fetch catalog: %s\n",
                 catalog_bytes.error().message.c_str());
    return 1;
  }
  auto sig_bytes = archive.fetch_signature();
  if (!sig_bytes) {
    std::fprintf(stderr, "fetch signature: %s\n",
                 sig_bytes.error().message.c_str());
    return 1;
  }
  const std::string sig_text(reinterpret_cast<const char *>(sig_bytes->data()),
                             sig_bytes->size());
  const std::span<const std::byte> catalog_span(
      catalog_bytes->data(), catalog_bytes->size());

  auto anchor_text = read_file(anchor_file);
  std::string anchor_hex(reinterpret_cast<const char *>(anchor_text.data()),
                         anchor_text.size());
  // Trim whitespace/newline.
  while (!anchor_hex.empty() &&
         (anchor_hex.back() == '\n' || anchor_hex.back() == '\r' ||
          anchor_hex.back() == ' '))
    anchor_hex.pop_back();
  std::vector<std::byte> anchor;
  if (!hex32(anchor_hex, anchor)) {
    std::fprintf(stderr, "anchor file must hold 64 hex chars\n");
    return 1;
  }

  auto verified = cap::toolchain::verify_catalog_signature(
      catalog_span, sig_text, std::span<const std::byte>(anchor));
  if (!verified) {
    std::fprintf(stderr, "catalog signature: %s\n",
                 verified.error().message.c_str());
    return 1;
  }
  std::printf("catalog signature: VERIFIED\n");

  auto catalog = cap::toolchain::parse_catalog(
      std::string_view(reinterpret_cast<const char *>(catalog_bytes->data()),
                       catalog_bytes->size()),
      "catalog.toml");
  if (!catalog) {
    std::fprintf(stderr, "catalog parse: %s\n",
                 catalog.error().message.c_str());
    return 1;
  }
  if (catalog->entries.empty()) {
    std::fprintf(stderr, "catalog has no entries\n");
    return 1;
  }
  const auto &entry = catalog->entries.front();
  std::printf("catalog entry: %s (sha256 %s…, size %llu)\n", entry.id.c_str(),
              entry.sha256.substr(0, 16).c_str(),
              static_cast<unsigned long long>(entry.size));

  // 2. Fetch + verify the bundle bytes.
  auto bundle = archive.fetch_bundle(entry.path);
  if (!bundle) {
    std::fprintf(stderr, "fetch bundle: %s\n",
                 bundle.error().message.c_str());
    return 1;
  }
  const std::span<const std::byte> bundle_span(bundle->data(), bundle->size());
  const cap::core::Digest bundle_digest =
      cap::core::Digest::from_bytes(bundle_span);
  const std::string actual_sha = to_hex(std::span<const std::byte>(
      reinterpret_cast<const std::byte *>(bundle_digest.bytes.data()),
      bundle_digest.bytes.size()));
  if (actual_sha != entry.sha256) {
    std::fprintf(stderr, "bundle digest mismatch: catalog %s, archive %s\n",
                 entry.sha256.c_str(), actual_sha.c_str());
    return 1;
  }
  if (bundle->size() != entry.size) {
    std::fprintf(stderr, "bundle size mismatch: catalog %llu, archive %zu\n",
                 static_cast<unsigned long long>(entry.size), bundle->size());
    return 1;
  }
  std::printf("bundle digest+size: VERIFIED\n");

  // 3. Install into the content-addressed store.
  auto installed = cap::toolchain::install_verified_bundle(
      store_root, bundle_span, entry.sha256, tar_tool, zstd_tool, filesystem,
      runner, io);
  if (!installed) {
    std::fprintf(stderr, "install: %s\n", installed.error().message.c_str());
    return 1;
  }
  std::printf("installed: %s\n", installed->root.c_str());
  std::printf("store digest: %s\n", installed->digest.c_str());

  // 4. Optional probe through cap.toolchain.host.
  if (probe) {
    cap::toolchain::HostTools tools;
    tools.c_compiler = installed->root + "/bin/cc";
    tools.cpp_compiler = installed->root + "/bin/cxx";
    tools.archiver = installed->root + "/bin/ar";
    auto host = cap::toolchain::probe_host_toolchain(tools, runner);
    if (!host) {
      std::fprintf(stderr, "probe: %s\n", host.error().message.c_str());
      return 1;
    }
    std::printf("probe: host triple %s\n", host->host_triple.c_str());
  }

  std::printf("M0-DRIVER: PIPELINE COMPLETE\n");
  return 0;
}
