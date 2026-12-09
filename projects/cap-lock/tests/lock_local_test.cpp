#include <array>
#include <cassert>
#include <cstdio>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

import cap.core.digest;
import cap.core.diagnostic;
import cap.lock.local;

namespace {

using cap::core::Digest;
using cap::core::ErrorCode;
using cap::lock::LocalLockPackage;
using cap::lock::render_local_lock;

/// The contract's wire-example zero digest (64 lowercase hex zeros).
const std::string kZeroHex =
    "0000000000000000000000000000000000000000000000000000000000000000";

/// Builds one zero-digest package row.
/// @param[in] n Name.
/// @param[in] v Version.
/// @param[in] p Workspace-relative path.
/// @param[in] d Direct dependency names in declaration order.
/// @return LocalLockPackage Populated row.
LocalLockPackage pkg(std::string n, std::string v, std::string p,
                     std::vector<std::string> d = {}) {
  LocalLockPackage row;
  row.name = std::move(n);
  row.version = std::move(v);
  row.workspace_relative_path = std::move(p);
  row.manifest_digest = Digest{};
  row.dependencies = std::move(d);
  return row;
}

/// Test-side TOML escaping (quote and backslash only), independent of the
/// module implementation.
/// @param[in] s Source text.
/// @return std::string Escaped text without surrounding quotes.
std::string esc(std::string_view s) {
  std::string out;
  for (char c : s) {
    if (c == '"' || c == '\\')
      out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

/// Test-side oracle for the canonical encoded size, written from the
/// ADR-0020 format rules independently of the module.
/// @param[in] rows Package rows.
/// @param[in] root_hex 64-digit hex root digest.
/// @return std::size_t Exact encoded byte count.
std::size_t oracle_size(const std::vector<LocalLockPackage> &rows,
                        std::string_view root_hex) {
  std::size_t n = 17 + 30 + 1 + root_hex.size() + 1 + 1;
  for (const LocalLockPackage &row : rows) {
    const std::string id = "workspace:" + row.name;
    n += 13;                                  // "\n[[package]]\n"
    n += 5 + esc(id).size() + 3;              // id line
    n += 7 + esc(row.name).size() + 3;        // name line
    n += 10 + esc(row.version).size() + 3;    // version line
    n += 15 + esc(row.workspace_relative_path).size() + 2; // source line
    n += 11 + 64 + 3;                         // checksum line
    n += 16 + 2;                              // dependencies framing
    for (std::size_t j = 0; j < row.dependencies.size(); ++j) {
      n += esc("workspace:" + row.dependencies[j]).size() + 2;
      if (j + 1 < row.dependencies.size())
        n += 2;
    }
  }
  return n;
}

/// Builds a path of exactly \p total bytes: k components of 255 'a' with
/// '/' separators plus one final component.
/// @param[in] total Exact target length (helper asserts its grammar).
/// @return std::string Constructed path.
std::string make_path(std::size_t total) {
  const std::size_t k = (total - 1) / 256;
  const std::size_t last = total - 256 * k;
  assert(last >= 1 && last <= 255);
  std::string out;
  for (std::size_t i = 0; i < k; ++i) {
    out.append(255, 'a');
    out.push_back('/');
  }
  out.append(last, 'a');
  assert(out.size() == total);
  return out;
}

/// Unique path of exact \p total bytes with the index encoded at the end
/// (decimal digits are printable and grammar-valid; the overwritten tail
/// keeps every row's path distinct without changing the encoded length).
/// @param[in] i Row index.
/// @param[in] total Exact target length.
/// @return std::string Constructed path.
std::string unique_path(std::size_t i, std::size_t total) {
  std::string path = make_path(total);
  const std::string id_str = std::to_string(i);
  assert(id_str.size() <= path.size());
  for (std::size_t j = 0; j < id_str.size(); ++j)
    path[path.size() - id_str.size() + j] = id_str[j];
  return path;
}

/// Fixed-width index name ("p0000".."p4095"), always 5 bytes.
/// @param[in] i Row index.
/// @return std::string 5-byte name.
std::string idx_name(std::size_t i) {
  std::string name = "p" + std::to_string(i);
  while (name.size() < 5)
    name.insert(name.begin() + 1, '0');
  return name;
}

/// Asserts a render failure carries invalid_input, a message and remedy.
/// @param[in] result Failed render result.
/// @param[in] context Test context label.
void expect_invalid(const cap::core::Result<std::string> &result,
                    std::string_view context) {
  assert(!result);
  if (result) {
    const std::string label(context);
    std::fprintf(stderr, "%s: expected failure\n", label.c_str());
    std::abort();
  }
  const auto &d = result.error();
  assert(d.code == ErrorCode::invalid_input);
  assert(!d.message.empty());
  assert(!d.remediation.empty());
  // No raw user strings: the message must not carry quoted payloads.
  assert(d.message.find('"') == std::string::npos);
}

} // namespace

int main() {
  // Compile-time field/type/function assertions (ADR-0020 acceptance).
  static_assert(std::is_same_v<decltype(LocalLockPackage::name), std::string>);
  static_assert(
      std::is_same_v<decltype(LocalLockPackage::version), std::string>);
  static_assert(
      std::is_same_v<decltype(LocalLockPackage::workspace_relative_path),
                     std::string>);
  static_assert(std::is_same_v<decltype(LocalLockPackage::manifest_digest),
                               Digest>);
  static_assert(std::is_same_v<decltype(LocalLockPackage::dependencies),
                               std::vector<std::string>>);
  static_assert(
      std::is_same_v<decltype(&render_local_lock),
                     cap::core::Result<std::string> (*)(
                         const Digest &, std::optional<std::string_view>,
                         std::span<const LocalLockPackage>)>);

  const Digest zero{};

  // Golden: the contract's exact wire example (ADR-0020).
  {
    const std::vector<LocalLockPackage> rows = {
        pkg("app", "0.1.0", "apps/demo app")};
    auto out = render_local_lock(zero, std::nullopt, rows);
    assert(out);
    const std::string expected =
        "lock-version = 1\n"
        "workspace-manifest-checksum = \"" + kZeroHex + "\"\n"
        "\n"
        "[[package]]\n"
        "id = \"workspace:app\"\n"
        "name = \"app\"\n"
        "version = \"0.1.0\"\n"
        "source = \"path:apps/demo app\"\n"
        "checksum = \"" + kZeroHex + "\"\n"
        "dependencies = []\n";
    assert(*out == expected);
    assert(out->size() == oracle_size(rows, kZeroHex));
  }

  // Golden: empty graph is exactly the two header lines.
  {
    const std::vector<LocalLockPackage> rows;
    auto out = render_local_lock(zero, std::nullopt, rows);
    assert(out);
    const std::string expected =
        "lock-version = 1\n"
        "workspace-manifest-checksum = \"" + kZeroHex + "\"\n";
    assert(*out == expected);
  }

  // Golden: mixed root row (path ".", root digest in both checksums).
  {
    const std::vector<LocalLockPackage> rows = {pkg("demo", "1", ".")};
    auto out = render_local_lock(zero, std::string_view("demo"), rows);
    assert(out);
    const std::string expected =
        "lock-version = 1\n"
        "workspace-manifest-checksum = \"" + kZeroHex + "\"\n"
        "\n"
        "[[package]]\n"
        "id = \"workspace:demo\"\n"
        "name = \"demo\"\n"
        "version = \"1\"\n"
        "source = \"path:.\"\n"
        "checksum = \"" + kZeroHex + "\"\n"
        "dependencies = []\n";
    assert(*out == expected);
  }

  // Mixed-root negatives: virtual root with a "." row; missing row; wrong
  // root name; root digest mismatch.
  {
    const std::vector<LocalLockPackage> virtual_with_dot = {
        pkg("demo", "1", ".")};
    expect_invalid(
        render_local_lock(zero, std::nullopt, virtual_with_dot),
        "virtual root with dot row");

    const std::vector<LocalLockPackage> missing_row = {pkg("app", "1", "m/app")};
    expect_invalid(render_local_lock(zero, std::string_view("demo"),
                                     missing_row),
                   "mixed root missing row");

    const std::vector<LocalLockPackage> wrong_name = {pkg("other", "1", ".")};
    expect_invalid(render_local_lock(zero, std::string_view("demo"),
                                     wrong_name),
                   "mixed root wrong name");

    LocalLockPackage bad_digest = pkg("demo", "1", ".");
    bad_digest.manifest_digest =
        *Digest::parse("1111111111111111111111111111111111111111111111111111111111111111");
    expect_invalid(render_local_lock(zero, std::string_view("demo"), std::to_array
                                     ({bad_digest})),
                   "mixed root digest mismatch");

    expect_invalid(render_local_lock(zero, std::string_view("_bad"), std::to_array
                                     ({pkg("_bad", "1", ".")})),
                   "malformed root name argument");
  }

  // Golden: unordered diamond. Rows are passed in reverse lexical order;
  // serialization sorts by id; app's direct edges keep declaration order
  // (right before left); serialized row order differs from dependency
  // traversal order (core, right, left, app).
  {
    const std::vector<LocalLockPackage> rows = {
        pkg("right", "1", "m/right", {"core"}),
        pkg("left", "1", "m/left", {"core"}),
        pkg("core", "1", "m/core"),
        pkg("app", "1", "m/app", {"right", "left"})};
    auto out = render_local_lock(zero, std::nullopt, rows);
    assert(out);
    const std::string expected =
        "lock-version = 1\n"
        "workspace-manifest-checksum = \"" + kZeroHex + "\"\n"
        "\n"
        "[[package]]\n"
        "id = \"workspace:app\"\n"
        "name = \"app\"\n"
        "version = \"1\"\n"
        "source = \"path:m/app\"\n"
        "checksum = \"" + kZeroHex + "\"\n"
        "dependencies = [\"workspace:right\", \"workspace:left\"]\n"
        "\n"
        "[[package]]\n"
        "id = \"workspace:core\"\n"
        "name = \"core\"\n"
        "version = \"1\"\n"
        "source = \"path:m/core\"\n"
        "checksum = \"" + kZeroHex + "\"\n"
        "dependencies = []\n"
        "\n"
        "[[package]]\n"
        "id = \"workspace:left\"\n"
        "name = \"left\"\n"
        "version = \"1\"\n"
        "source = \"path:m/left\"\n"
        "checksum = \"" + kZeroHex + "\"\n"
        "dependencies = [\"workspace:core\"]\n"
        "\n"
        "[[package]]\n"
        "id = \"workspace:right\"\n"
        "name = \"right\"\n"
        "version = \"1\"\n"
        "source = \"path:m/right\"\n"
        "checksum = \"" + kZeroHex + "\"\n"
        "dependencies = [\"workspace:core\"]\n";
    assert(*out == expected);
    assert(out->size() == oracle_size(rows, kZeroHex));

    // Row permutation is serialization-invariant.
    std::vector<LocalLockPackage> reversed(rows.rbegin(), rows.rend());
    auto permuted = render_local_lock(zero, std::nullopt, reversed);
    assert(permuted && *permuted == *out);

    // Reordered direct edges change bytes (edge order is declaration order).
    std::vector<LocalLockPackage> swapped = rows;
    swapped[3].dependencies = {"left", "right"};
    auto edge_order = render_local_lock(zero, std::nullopt, swapped);
    assert(edge_order && *edge_order != *out);

    // Version, path, member digest and root digest each change bytes.
    std::vector<LocalLockPackage> versioned = rows;
    versioned[3].version = "2";
    auto v2 = render_local_lock(zero, std::nullopt, versioned);
    assert(v2 && *v2 != *out);
    std::vector<LocalLockPackage> pathlib = rows;
    pathlib[3].workspace_relative_path = "m/ap2";
    auto p2 = render_local_lock(zero, std::nullopt, pathlib);
    assert(p2 && *p2 != *out);
    std::vector<LocalLockPackage> digested = rows;
    digested[3].manifest_digest =
        *Digest::parse("2222222222222222222222222222222222222222222222222222222222222222");
    auto d2 = render_local_lock(zero, std::nullopt, digested);
    assert(d2 && *d2 != *out);
    auto root2 = render_local_lock(
        *Digest::parse("3333333333333333333333333333333333333333333333333333333333333333"),
        std::nullopt, rows);
    assert(root2 && *root2 != *out);
  }

  // Escaping: quotes and backslashes in version; quotes in path (the path
  // grammar excludes backslashes; quotes are escaped, not normalized).
  {
    const std::vector<LocalLockPackage> rows = {
        pkg("app", "v\"x\\y", "dir/qu\"ote")};
    auto out = render_local_lock(zero, std::nullopt, rows);
    assert(out);
    assert(out->find("version = \"v\\\"x\\\\y\"") != std::string::npos);
    assert(out->find("source = \"path:dir/qu\\\"ote\"") !=
           std::string::npos);
    assert(out->size() == oracle_size(rows, kZeroHex));
  }

  // Name grammar: 255 bytes valid as row and edge; 256 invalid; malformed
  // first/remaining characters invalid.
  {
    const std::string big(255, 'a');
    const std::vector<LocalLockPackage> rows = {
        pkg(big, "1", "m/big"),
        pkg("user", "1", "m/user", {big})};
    auto out = render_local_lock(zero, std::nullopt, rows);
    assert(out && out->size() == oracle_size(rows, kZeroHex));

    const std::string too_long(256, 'a');
    expect_invalid(render_local_lock(
                       zero, std::nullopt, std::to_array ({pkg(too_long, "1", "m/x")})),
                   "256-byte name");
    expect_invalid(render_local_lock(zero, std::nullopt, std::to_array ({pkg("", "1", "m/x")})),
                   "empty name");
    expect_invalid(
        render_local_lock(zero, std::nullopt, std::to_array ({pkg("_lead", "1", "m/x")})),
        "leading underscore name");
    expect_invalid(
        render_local_lock(zero, std::nullopt, std::to_array ({pkg("a b", "1", "m/x")})),
        "space in name");
  }

  // Version grammar: empty, control byte and 256 bytes invalid.
  {
    expect_invalid(
        render_local_lock(zero, std::nullopt, std::to_array ({pkg("app", "", "m/app")})),
        "empty version");
    expect_invalid(render_local_lock(
                       zero, std::nullopt, std::to_array ({pkg("app", std::string(1, '\x01'), "m/app")})),
                   "control byte version");
    expect_invalid(render_local_lock(
                       zero, std::nullopt, std::to_array
                       ({pkg("app", std::string(256, 'a'), "m/app")})),
                   "256-byte version");
  }

  // Path grammar negatives.
  {
    const std::vector<std::string> bad_paths = {
        "/absolute", "trailing/", "double//sep", std::string(4096, 'a'),
        "back\\slash", "colon:sep", "dot/..", "./relative",
        std::string(1, '\x01')};
    for (const std::string &bad : bad_paths) {
      expect_invalid(render_local_lock(
                         zero, std::nullopt, std::to_array ({pkg("app", "1", bad)})),
                     "bad path");
    }
    // Spaces and quotes are supported and escaped, not normalized.
    const std::vector<LocalLockPackage> rows = {
        pkg("app", "1", "my dir/with \"quote\"")};
    auto out = render_local_lock(zero, std::nullopt, rows);
    assert(out && out->size() == oracle_size(rows, kZeroHex));
  }

  // Duplicate names and duplicate paths.
  {
    expect_invalid(render_local_lock(
                       zero, std::nullopt, std::to_array
                       ({pkg("app", "1", "m/a"), pkg("app", "2", "m/b")})),
                   "duplicate name");
    expect_invalid(render_local_lock(
                       zero, std::nullopt, std::to_array
                       ({pkg("a", "1", "m/same"), pkg("b", "1", "m/same")})),
                   "duplicate path");
  }

  // Dependency negatives: unknown, self, duplicate within a row.
  {
    expect_invalid(render_local_lock(
                       zero, std::nullopt, std::to_array
                       ({pkg("app", "1", "m/app", {"ghost"})})),
                   "unknown dependency");
    expect_invalid(render_local_lock(
                       zero, std::nullopt, std::to_array
                       ({pkg("app", "1", "m/app", {"app"})})),
                   "self dependency");
    expect_invalid(render_local_lock(
                       zero, std::nullopt, std::to_array
                       ({pkg("app", "1", "m/app", {"b", "b"})})),
                   "duplicate dependency");
    expect_invalid(render_local_lock(
                       zero, std::nullopt, std::to_array
                       ({pkg("app", "1", "m/app", {"bad name"})})),
                   "malformed dependency name");
  }

  // Cycles: two-node and three-node, reported deterministically.
  {
    auto two = render_local_lock(
        zero, std::nullopt, std::to_array
        ({pkg("a", "1", "m/a", {"b"}), pkg("b", "1", "m/b", {"a"})}));
    expect_invalid(two, "two-node cycle");
    auto three = render_local_lock(
        zero, std::nullopt, std::to_array
        ({pkg("a", "1", "m/a", {"b"}), pkg("b", "1", "m/b", {"c"}),
         pkg("c", "1", "m/c", {"a"})}));
    expect_invalid(three, "three-node cycle");
    // Repeatable diagnostics for the same input order.
    auto again = render_local_lock(
        zero, std::nullopt, std::to_array
        ({pkg("a", "1", "m/a", {"b"}), pkg("b", "1", "m/b", {"a"})}));
    assert(!again && !two);
    assert(again.error().message == two.error().message);
  }

  // Count limits: 4097 packages; 65537 edges.
  {
    std::vector<LocalLockPackage> too_many;
    too_many.reserve(4097);
    for (std::size_t i = 0; i < 4097; ++i)
      too_many.push_back(pkg(idx_name(i), "1", unique_path(i, 64)));
    expect_invalid(render_local_lock(zero, std::nullopt, too_many),
                   "package count limit");

    std::vector<LocalLockPackage> edge_over;
    edge_over.reserve(4096);
    for (std::size_t i = 0; i < 4096; ++i) {
      std::vector<std::string> deps;
      // 4095 rows of 16 edges plus one row of 17: 65537 total. Dependency
      // names rotate forward, so no row references itself and each row's
      // names are distinct.
      const std::size_t count = i == 4095 ? 17 : 16;
      for (std::size_t j = 0; j < count; ++j)
        deps.push_back(idx_name((i + 1 + j) % 4096));
      edge_over.push_back(
          pkg(idx_name(i), "1", unique_path(i, 64), std::move(deps)));
    }
    expect_invalid(render_local_lock(zero, std::nullopt, edge_over),
                   "edge count limit");
  }

  // Encoded-size boundary: exact 8 MiB fit succeeds; +1 byte fails.
  {
    constexpr std::size_t target = 8u * 1024u * 1024u;
    std::vector<LocalLockPackage> rows;
    rows.reserve(4096);
    for (std::size_t i = 0; i < 4096; ++i)
      rows.push_back(pkg(idx_name(i), "1", unique_path(i, 1869)));
    const std::size_t delta = target - oracle_size(rows, kZeroHex);
    std::size_t remaining = delta;
    for (std::size_t i = 0; i < rows.size() && remaining > 0; ++i) {
      const std::size_t bump = remaining < 254 ? remaining : 254;
      rows[i].version.assign(bump + 1, 'a');
      remaining -= bump;
    }
    assert(remaining == 0); // delta within the tunable window
    assert(oracle_size(rows, kZeroHex) == target);
    auto exact = render_local_lock(zero, std::nullopt, rows);
    assert(exact);
    if (!exact) {
      std::fprintf(stderr, "exact-fit render failed\n");
      std::abort();
    }
    assert(exact->size() == target);
    // One more encoded byte (path, not version: the version grammar would
    // fire first at 256 bytes) must fail the size accounting.
    rows[0].workspace_relative_path = unique_path(0, 1870);
    assert(oracle_size(rows, kZeroHex) == target + 1);
    auto over = render_local_lock(zero, std::nullopt, rows);
    expect_invalid(over, "encoded size over limit");

    // The dependency accounting branch fails too: at the exact-fit total,
    // one more encoded dependency byte crosses the limit.
    rows[0].workspace_relative_path = unique_path(0, 1869);
    rows[0].dependencies = {"p4095"};
    assert(oracle_size(rows, kZeroHex) == target + 17);
    auto over_deps = render_local_lock(zero, std::nullopt, rows);
    expect_invalid(over_deps, "encoded size over limit (dependency)");
    rows[0].dependencies.clear();

    // The dependency-increment branch itself: 4095 tuned rows leave
    // exactly 10 bytes of capacity after the last input row's fields and
    // framing; its single 17-byte dependency must overflow on the
    // dependency increment.
    {
      constexpr std::size_t kLimit = 8u * 1024u * 1024u;
      // The oracle includes the 114-byte header. The last input row costs
      // 2047 encoded bytes (fields + framing); leave exactly 10 bytes of
      // capacity after it, so its single 17-byte dependency must overflow
      // on the dependency increment.
      const std::size_t tuned_target = kLimit - 2047 - 10;
      std::vector<LocalLockPackage> dep_rows;
      dep_rows.reserve(4096);
      for (std::size_t i = 0; i < 4095; ++i)
        dep_rows.push_back(pkg(idx_name(i), "1", unique_path(i, 1869)));
      std::size_t remaining = tuned_target - oracle_size(dep_rows, kZeroHex);
      for (std::size_t i = 0; i < dep_rows.size() && remaining > 0; ++i) {
        const std::size_t bump = remaining < 254 ? remaining : 254;
        dep_rows[i].version.assign(bump + 1, 'a');
        remaining -= bump;
      }
      assert(remaining == 0);
      dep_rows.push_back(
          pkg("p4095", "1", unique_path(4095, 1869), {"p0001"}));
      auto over_dep_branch = render_local_lock(zero, std::nullopt, dep_rows);
      expect_invalid(over_dep_branch, "encoded size over limit (dep branch)");
    }
  }

  // G5 coverage lift: the path/name grammar validators had no in-suite
  // rejection coverage — out-of-range version byte, oversized path
  // component, out-of-range component byte, oversized path — plus a
  // non-initial underscore name (valid; the name grammar's true
  // direction was untested).
  {
    expect_invalid(render_local_lock(zero, std::nullopt,
                                     std::to_array({pkg("v", std::string("1\x7f", 2), "m/v")})),
                   "version byte above printable ASCII");
    expect_invalid(render_local_lock(zero, std::nullopt,
                                     std::to_array({pkg("c", "1", "m/" + std::string(256, 'a'))})),
                   "path component over 255 bytes");
    expect_invalid(render_local_lock(zero, std::nullopt,
                                     std::to_array({pkg("c2", "1", std::string("m/a\x7f" "b"))})),
                   "component byte above 0x7e");
    expect_invalid(render_local_lock(zero, std::nullopt,
                                     std::to_array({pkg("p", "1", std::string(4096, 'a'))})),
                   "path over 4095 bytes");
    // A non-initial underscore is valid: the name grammar's true
    // direction renders.
    auto underscore = render_local_lock(zero, std::nullopt,
                                        std::to_array({pkg("my_pkg", "1", "m/my_pkg")}));
    assert(underscore);
    if (underscore)
      assert(underscore->find("my_pkg") != std::string::npos);
  }

  std::printf("cap-lock local writer: all checks passed\n");
  return 0;
}
