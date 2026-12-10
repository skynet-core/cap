// cap-toolchain catalog test: T01 frozen schema validation (parse/grammar/
// strictness) + minisign-format signature verification against the embedded
// ed25519 module. Signature vectors: openssl-generated keypair over the
// exact catalog bytes, key id = SHA-512(anchor)[0:8] (M0 convention); the
// happy path was cross-checked with the validated Python reference.
#include <cassert>
#include <cctype>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

import cap.core.diagnostic;
import cap.toolchain.catalog;

namespace {

// --- embedded signature vectors (openssl-generated, see file header) ---
constexpr std::string_view k_pk_hex = "50f7c7229dcab39b8f268888938521badf900b63397d7cf455ffd32741180576";
constexpr std::string_view k_sig_comment = "untrusted comment: cap M0 test catalog signature";
constexpr std::string_view k_sig_b64 = "5UOU9e9+20AWtaMvv8oT1TV9l0zg2zGCNDeDs5FXQ0nlRJy9rbrEaOXeItFOXQgocNW48P1Uf77LTIf7NNSXBAhtVsAQqoN6";
constexpr std::string_view k_bad_keyid_b64 = "5UOU9e9+20AWtaMvv8oT1TV9l0zg2zGCNDeDs5FXQ0nlRJy9rbrEaOXeItFOXQgocNW48P1Uf77LTIf7NNSXBAAAAAAAAAAA";

/// The signed catalog text (exact bytes the signature covers).
constexpr std::string_view k_catalog = R"CAT(catalog-version = 1

[[toolchain]]
id      = "gcc-16.2.1-x86_64-linux-gnu"
family  = "gcc"
version = "16.2.1"
target  = "x86_64-linux-gnu"
sha256  = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
size    = 12345
path    = "gcc-16.2.1-x86_64-linux-gnu.tar.zst"
)CAT";

/// Decode the embedded hex public key.
/// @return std::vector<std::byte> — 32 anchor bytes.
std::vector<std::byte> anchor_key() {
  std::vector<std::byte> out;
  for (std::size_t i = 0; i < k_pk_hex.size(); i += 2) {
    const std::string byte_hex(k_pk_hex.substr(i, 2));
    out.push_back(static_cast<std::byte>(
        static_cast<unsigned>(std::strtoul(byte_hex.c_str(), nullptr, 16))));
  }
  assert(out.size() == 32);
  return out;
}

/// Build a minisig file text from comment + base64 payload.
/// @param[in] b64 std::string_view — Base64 payload line.
/// @return std::string — The signature file text.
std::string sig_file(std::string_view b64) {
  return std::string(k_sig_comment) + "\n" + std::string(b64) + "\n";
}

} // namespace

/// @return int — Zero when all checks pass.
/// @throws std::exception If allocation fails.
int main() {
  // --- happy-path parse ---
  auto cat = cap::toolchain::parse_catalog(k_catalog, "catalog.toml");
  assert(cat.has_value());
  assert(cat->entries.size() == 1);
  assert(cat->entries[0].id == "gcc-16.2.1-x86_64-linux-gnu");
  assert(cat->entries[0].family == "gcc");
  assert(cat->entries[0].version == "16.2.1");
  assert(cat->entries[0].target == "x86_64-linux-gnu");
  assert(cat->entries[0].sha256.size() == 64);
  assert(cat->entries[0].size == 12345);
  assert(cat->entries[0].path == "gcc-16.2.1-x86_64-linux-gnu.tar.zst");

  // --- empty catalog (version only) is valid ---
  auto empty = cap::toolchain::parse_catalog("catalog-version = 1\n", "c.toml");
  assert(empty.has_value());
  assert(empty->entries.empty());

  // --- foreign version ---
  {
    auto r = cap::toolchain::parse_catalog("catalog-version = 2\n", "c.toml");
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::invalid_input ||
           r.error().code == cap::core::ErrorCode::unsupported_capability);
  }

  // --- strictness cases ---
  auto invalid = [](std::string_view text) {
    auto r = cap::toolchain::parse_catalog(text, "c.toml");
    assert(!r.has_value());
    return r.error().message;
  };
  assert(invalid("catalog-version = 1\n\n[[toolchain]]\nid = \"x\"\n")
             .find("missing") != std::string::npos);
  // id != family-version-target
  assert(invalid(R"(catalog-version = 1

[[toolchain]]
id      = "wrong-id"
family  = "gcc"
version = "16.2.1"
target  = "x86_64-linux-gnu"
sha256  = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
size    = 1
path    = "b.tar.zst"
)").find("family-version-target") != std::string::npos);
  // duplicate ids
  assert(invalid(R"(catalog-version = 1

[[toolchain]]
id      = "gcc-16.2.1-x86_64-linux-gnu"
family  = "gcc"
version = "16.2.1"
target  = "x86_64-linux-gnu"
sha256  = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
size    = 1
path    = "b.tar.zst"

[[toolchain]]
id      = "gcc-16.2.1-x86_64-linux-gnu"
family  = "gcc"
version = "16.2.1"
target  = "x86_64-linux-gnu"
sha256  = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
size    = 2
path    = "c.tar.zst"
)").find("duplicate") != std::string::npos);
  // unsafe path
  assert(invalid(R"(catalog-version = 1

[[toolchain]]
id      = "gcc-16.2.1-x86_64-linux-gnu"
family  = "gcc"
version = "16.2.1"
target  = "x86_64-linux-gnu"
sha256  = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
size    = 1
path    = "../escape.tar.zst"
)").find("unsafe") != std::string::npos);
  // zero size
  assert(invalid(R"(catalog-version = 1

[[toolchain]]
id      = "gcc-16.2.1-x86_64-linux-gnu"
family  = "gcc"
version = "16.2.1"
target  = "x86_64-linux-gnu"
sha256  = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
size    = 0
path    = "b.tar.zst"
)").find("positive") != std::string::npos);
  // unknown key
  assert(invalid(std::string(k_catalog) + "\nextra = \"1\"\n")
             .find("unknown") != std::string::npos);

  // --- grammar matrix: per-entry field mutants (each rejected with
  // invalid_input naming the offending field) ---
  {
    // Builds a catalog with one [[toolchain]] entry; `size` is passed raw
    // (quoted or unquoted) because the size grammar differs.
    const std::string good_sha =
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    const auto entry = [&](std::string_view family, std::string_view version,
                           std::string_view target, std::string_view sha,
                           std::string_view size, std::string_view path) {
      return std::string("catalog-version = 1\n\n[[toolchain]]\n") +
             "id      = \"gcc-16.2.1-x86_64-linux-gnu\"\n" +
             "family  = \"" + std::string(family) + "\"\n" +
             "version = \"" + std::string(version) + "\"\n" +
             "target  = \"" + std::string(target) + "\"\n" +
             "sha256  = \"" + std::string(sha) + "\"\n" +
             "size    = " + std::string(size) + "\n" +
             "path    = \"" + std::string(path) + "\"\n";
    };
    // Sanity: the baseline entry is valid.
    {
      auto ok = cap::toolchain::parse_catalog(
          entry("gcc", "16.2.1", "x86_64-linux-gnu", good_sha, "12345",
                "b.tar.zst"),
          "m.toml");
      assert(ok.has_value());
      assert(ok->entries.size() == 1);
    }
    // family: grammar violation (uppercase head); empty values are
    // rejected earlier as "missing" by the need() helper.
    assert(invalid(entry("LLVM", "16.2.1", "x86_64-linux-gnu", good_sha,
                         "1", "b.tar.zst"))
               .find("invalid family") != std::string::npos);
    assert(invalid(entry("", "16.2.1", "x86_64-linux-gnu", good_sha, "1",
                         "b.tar.zst"))
               .find("missing") != std::string::npos);
    // version: non-numeric segment.
    assert(invalid(entry("gcc", "16.x.1", "x86_64-linux-gnu", good_sha, "1",
                         "b.tar.zst"))
               .find("invalid version") != std::string::npos);
    // target: unsupported triple (riscv64 is not in the whitelist; the
    // target check precedes the id check, so the builder's fixed id is
    // irrelevant here).
    assert(invalid(
               entry("gcc", "16.2.1", "riscv64-linux-gnu", good_sha, "1",
                     "b.tar.zst"))
               .find("unsupported target") != std::string::npos);
    // sha256: uppercase / 63 chars / non-hex char.
    std::string upper_sha(good_sha);
    for (char &c : upper_sha)
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    assert(invalid(entry("gcc", "16.2.1", "x86_64-linux-gnu", upper_sha, "1",
                         "b.tar.zst"))
               .find("lowercase hex") != std::string::npos);
    assert(invalid(entry("gcc", "16.2.1", "x86_64-linux-gnu",
                         good_sha.substr(0, 63), "1", "b.tar.zst"))
               .find("lowercase hex") != std::string::npos);
    assert(invalid(entry("gcc", "16.2.1", "x86_64-linux-gnu",
                         good_sha.substr(0, 63) + "g", "1",
                         "b.tar.zst"))
               .find("lowercase hex") != std::string::npos);
    // size: quoted non-numeric / unquoted overflow / empty quotes.
    assert(invalid(entry("gcc", "16.2.1", "x86_64-linux-gnu", good_sha,
                         "\"abc\"", "b.tar.zst"))
               .find("non-numeric size") != std::string::npos);
    assert(invalid(entry("gcc", "16.2.1", "x86_64-linux-gnu", good_sha,
                         "18446744073709551616", "b.tar.zst"))
               .find("non-numeric size") != std::string::npos);
    // path: absolute / backslash / embedded ..
    assert(invalid(entry("gcc", "16.2.1", "x86_64-linux-gnu", good_sha, "1",
                         "/abs/b.tar.zst"))
               .find("unsafe bundle path") != std::string::npos);
    assert(invalid(entry("gcc", "16.2.1", "x86_64-linux-gnu", good_sha, "1",
                         "a\\b.tar.zst"))
               .find("unsafe bundle path") != std::string::npos);
    assert(invalid(entry("gcc", "16.2.1", "x86_64-linux-gnu", good_sha, "1",
                         "ok/../b.tar.zst"))
               .find("unsafe bundle path") != std::string::npos);
    // unknown per-entry key.
    assert(invalid(entry("gcc", "16.2.1", "x86_64-linux-gnu", good_sha, "1",
                         "b.tar.zst") +
                   "foo = \"1\"\n")
               .find("unknown catalog key") != std::string::npos);
  }

  // --- grammar matrix: line-level violations ---
  {
    assert(invalid("catalog-version = 1\n[[toolchain\nid = \"x\"\n")
               .find("malformed array-table header") != std::string::npos);
    assert(invalid("catalog-version = 1\n[[tool.chain]]\n")
               .find("malformed array-table name") != std::string::npos);
    assert(invalid("catalog-version = 1\n[sec\n")
               .find("malformed section header") != std::string::npos);
    assert(invalid("catalog-version = 1\njusttext\n")
               .find("expected key") != std::string::npos);
    assert(invalid("catalog-version = 1\n= \"x\"\n")
               .find("non-empty key") != std::string::npos);
    assert(invalid("catalog-version = 1\nextra = abc\n")
               .find("double-quoted value or a decimal integer") !=
           std::string::npos);
    assert(invalid("[[toolchain]]\nid = \"x\"\n")
               .find("catalog-version is required") != std::string::npos);
  }

  // --- signature verification ---
  const auto key = anchor_key();
  const std::span<const std::byte> key_span(key);
  const std::span<const std::byte> catalog_span(
      reinterpret_cast<const std::byte *>(k_catalog.data()), k_catalog.size());

  // happy path
  {
    auto r = cap::toolchain::verify_catalog_signature(
        catalog_span, sig_file(k_sig_b64), key_span);
    assert(r.has_value());
  }
  // tampered catalog bytes -> integrity_failure
  {
    std::string tampered(k_catalog);
    tampered.replace(tampered.find("16.2.1"), 6, "16.2.2");
    const std::span<const std::byte> tampered_span(
        reinterpret_cast<const std::byte *>(tampered.data()), tampered.size());
    auto r = cap::toolchain::verify_catalog_signature(
        tampered_span, sig_file(k_sig_b64), key_span);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::integrity_failure);
  }
  // wrong key id -> integrity_failure
  {
    auto r = cap::toolchain::verify_catalog_signature(
        catalog_span, sig_file(k_bad_keyid_b64), key_span);
    assert(!r.has_value());
    assert(r.error().code == cap::core::ErrorCode::integrity_failure);
  }
  // malformed signature files -> invalid_input
  {
    auto r1 = cap::toolchain::verify_catalog_signature(
        catalog_span, "no newline here", key_span);
    assert(!r1.has_value());
    assert(r1.error().code == cap::core::ErrorCode::invalid_input);
    auto r2 = cap::toolchain::verify_catalog_signature(
        catalog_span, "not a comment\naGk=\n", key_span);
    assert(!r2.has_value());
    assert(r2.error().code == cap::core::ErrorCode::invalid_input);
    auto r3 = cap::toolchain::verify_catalog_signature(
        catalog_span, sig_file("!!!not base64!!!"), key_span);
    assert(!r3.has_value());
    assert(r3.error().code == cap::core::ErrorCode::invalid_input);
    // wrong-size anchor
    const std::vector<std::byte> short_key(31, std::byte{0});
    auto r4 = cap::toolchain::verify_catalog_signature(
        catalog_span, sig_file(k_sig_b64), std::span<const std::byte>(short_key));
    assert(!r4.has_value());
    assert(r4.error().code == cap::core::ErrorCode::invalid_input);
  }

  // --- Trusted-anchor LIST: a catalog signed by one key validates when that
  // key is ANYWHERE in the trusted list (embedded_anchors semantics: the
  // verifier tries each 32-byte key, the one whose SHA-512[0:8] matches the
  // minisig key id must verify the signature). ---
  {
    const std::span<const std::byte> catalog_bytes(
        reinterpret_cast<const std::byte *>(k_catalog.data()), k_catalog.size());
    const std::string sig = sig_file(k_sig_b64);
    const auto signer = anchor_key(); // the key k_sig_b64 signs k_catalog with
    const std::vector<std::byte> other(32, std::byte{0xA5}); // an unrelated key
    // [other, signer]: signer's key id matches -> verifies.
    std::vector<std::byte> list;
    list.insert(list.end(), other.begin(), other.end());
    list.insert(list.end(), signer.begin(), signer.end());
    auto ok = cap::toolchain::verify_catalog_signature(
        catalog_bytes, sig, std::span<const std::byte>(list));
    assert(ok.has_value());
    // [other] only: no trusted key matches the key id -> integrity_failure.
    auto bad = cap::toolchain::verify_catalog_signature(
        catalog_bytes, sig, std::span<const std::byte>(other));
    assert(!bad.has_value());
    assert(bad.error().code == cap::core::ErrorCode::integrity_failure);
    // Empty list -> invalid_input (fail closed).
    auto empty = cap::toolchain::verify_catalog_signature(
        catalog_bytes, sig, std::span<const std::byte>());
    assert(!empty.has_value());
    assert(empty.error().code == cap::core::ErrorCode::invalid_input);
  }

  // --- Version comparison + latest-stable selection (T08/goal foundation)
  // ---
  {
    using cap::toolchain::compare_toolchain_versions;
    assert(compare_toolchain_versions("16.2.0", "16.2.1") < 0);
    assert(compare_toolchain_versions("16.2.1", "16.2.0") > 0);
    assert(compare_toolchain_versions("16.2.0", "16.2.0") == 0);
    assert(compare_toolchain_versions("16.2", "16.2.0") == 0);
    assert(compare_toolchain_versions("16.2", "16.2.1") < 0);
    assert(compare_toolchain_versions("15.9.0", "16.0.0") < 0);
    // Numeric, not lexicographic: 2.0 < 10.0 and 16.10.0 > 16.9.0.
    assert(compare_toolchain_versions("2.0", "10.0") < 0);
    assert(compare_toolchain_versions("16.10.0", "16.9.0") > 0);

    const auto multi = cap::toolchain::parse_catalog(
        "catalog-version = 1\n"
        "\n[[toolchain]]\n"
        "id      = \"gcc-16.2.0-x86_64-linux-gnu\"\nfamily  = \"gcc\"\n"
        "version = \"16.2.0\"\ntarget  = \"x86_64-linux-gnu\"\n"
        "sha256  = \"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\"\n"
        "size    = 1\npath    = \"a.tar.zst\"\n"
        "\n[[toolchain]]\n"
        "id      = \"gcc-16.2.1-x86_64-linux-gnu\"\nfamily  = \"gcc\"\n"
        "version = \"16.2.1\"\ntarget  = \"x86_64-linux-gnu\"\n"
        "sha256  = \"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\"\n"
        "size    = 1\npath    = \"b.tar.zst\"\n"
        "\n[[toolchain]]\n"
        "id      = \"gcc-15.1.0-x86_64-linux-gnu\"\nfamily  = \"gcc\"\n"
        "version = \"15.1.0\"\ntarget  = \"x86_64-linux-gnu\"\n"
        "sha256  = \"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\"\n"
        "size    = 1\npath    = \"c.tar.zst\"\n",
        "m.toml");
    assert(multi.has_value());
    const auto *latest = cap::toolchain::select_latest_stable(
        *multi, "gcc", "x86_64-linux-gnu");
    assert(latest != nullptr);
    assert(latest->version == "16.2.1");
    assert(latest->id == "gcc-16.2.1-x86_64-linux-gnu");
    // No match for a different family or target.
    assert(cap::toolchain::select_latest_stable(
               *multi, "clang", "x86_64-linux-gnu") == nullptr);
    assert(cap::toolchain::select_latest_stable(
               *multi, "gcc", "aarch64-linux-gnu") == nullptr);
  }

  // --- Cross-platform target whitelist (M0 amendment for the
  // platform-default toolchain goal): every target cap.toolchain.host's
  // default_toolchain_preference produces (linux→gcc, freebsd/macos→clang,
  // windows→msvc, on x86_64 + aarch64) parses; an unknown target rejects. ---
  {
    const auto cat_for = [](std::string_view family, std::string_view version,
                            std::string_view target) -> std::string {
      const std::string id = std::string(family) + "-" + std::string(version) +
                             "-" + std::string(target);
      return std::string("catalog-version = 1\n\n[[toolchain]]\nid      = \"") +
             id + "\"\nfamily  = \"" + std::string(family) +
             "\"\nversion = \"" + std::string(version) + "\"\ntarget  = \"" +
             std::string(target) +
             "\"\nsha256  = \"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\"\n"
             "size    = 1\npath    = \"b.tar.zst\"\n";
    };
    const auto accepts = [&](std::string_view family,
                             std::string_view target) {
      auto r = cap::toolchain::parse_catalog(
          cat_for(family, "1.0.0", target), "m.toml");
      assert(r.has_value());
      assert(r->entries.size() == 1);
      assert(r->entries[0].target == target);
    };
    accepts("gcc", "x86_64-linux-gnu");
    accepts("gcc", "x86_64-pc-linux-gnu");
    accepts("gcc", "aarch64-linux-gnu");
    accepts("clang", "x86_64-unknown-freebsd");
    accepts("clang", "aarch64-unknown-freebsd");
    accepts("clang", "x86_64-apple-darwin");
    accepts("clang", "aarch64-apple-darwin");
    accepts("msvc", "x86_64-pc-windows-msvc");
    accepts("msvc", "aarch64-pc-windows-msvc");
    // An unknown target rejects.
    auto bad = cap::toolchain::parse_catalog(
        cat_for("gcc", "1.0.0", "riscv64-linux-gnu"), "m.toml");
    assert(!bad.has_value());
    assert(bad.error().message.find("unsupported target") !=
           std::string::npos);
  }

  std::printf("cap-toolchain catalog: all checks passed\n");
  return 0;
}
