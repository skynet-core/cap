#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

import cap.core.diagnostic;
import cap.resolver;

namespace {

using cap::core::ErrorCode;
using cap::core::Result;
using cap::resolver::Candidate;
using cap::resolver::Dependency;
using cap::resolver::Requirement;
using cap::resolver::ResolvedDependency;
using cap::resolver::SourceKind;
using cap::resolver::Version;
using cap::resolver::resolve;

/// Parses a version, aborting on failure (test fixture).
/// @param[in] text Version text.
/// @return Version Parsed version.
Version ver(std::string text) {
  auto parsed = Version::parse(text);
  if (!parsed) {
    std::fprintf(stderr, "fixture: invalid version %s\n", text.c_str());
    std::abort();
  }
  assert(parsed);
  return std::move(*parsed);
}

/// Parses a requirement, aborting on failure (test fixture).
/// @param[in] text Requirement text.
/// @return Requirement Parsed requirement.
Requirement req(std::string text) {
  auto parsed = Requirement::parse(text);
  if (!parsed) {
    std::fprintf(stderr, "fixture: invalid requirement %s\n", text.c_str());
    std::abort();
  }
  assert(parsed);
  return std::move(*parsed);
}

/// Builds a workspace dependency input.
/// @param[in] n Dependency name.
/// @param[in] r Requirement text (empty allowed).
/// @return Dependency Input.
Dependency ws_dep(std::string n, std::string r) {
  Dependency d;
  d.name = std::move(n);
  d.kind = SourceKind::Workspace;
  d.requirement = std::move(r);
  return d;
}

/// Builds a path dependency input.
/// @param[in] n Dependency name.
/// @param[in] p Declared relative path.
/// @return Dependency Input.
Dependency path_dep(std::string n, std::string p) {
  Dependency d;
  d.name = std::move(n);
  d.kind = SourceKind::Path;
  d.path = std::move(p);
  return d;
}

/// Builds a git dependency input.
/// @param[in] n Dependency name.
/// @param[in] u Git url.
/// @param[in] r Declared rev.
/// @return Dependency Input.
Dependency git_dep(std::string n, std::string u, std::string r) {
  Dependency d;
  d.name = std::move(n);
  d.kind = SourceKind::Git;
  d.git_url = std::move(u);
  d.git_rev = std::move(r);
  return d;
}

/// Builds a registry dependency input.
/// @param[in] n Dependency name.
/// @param[in] registry Registry name.
/// @param[in] r Requirement text.
/// @return Dependency Input.
Dependency reg_dep(std::string n, std::string registry, std::string r) {
  Dependency d;
  d.name = std::move(n);
  d.kind = SourceKind::Registry;
  d.registry = std::move(registry);
  d.requirement = std::move(r);
  return d;
}

/// Builds a candidate index entry.
/// @param[in] n Package name.
/// @param[in] v Version.
/// @return Candidate Entry.
Candidate cand(std::string n, Version v) {
  Candidate c;
  c.name = std::move(n);
  c.version = std::move(v);
  return c;
}

/// Canonical test rendering of a resolution for byte comparison.
/// @param[in] resolved Resolution output.
/// @return std::string Rendered text.
std::string render(const std::vector<ResolvedDependency> &resolved) {
  std::string out;
  for (const ResolvedDependency &entry : resolved) {
    out += entry.name;
    out += "|";
    out += std::to_string(static_cast<int>(entry.kind));
    out += "|";
    out += entry.version ? entry.version->to_string() : "-";
    out += "|";
    out += entry.path + "|" + entry.git_url + "|" + entry.git_rev + "|" +
           entry.registry;
    out += "\n";
  }
  return out;
}

/// Asserts a failure carries a diagnostic with message and remedy.
/// @param[in] result Failed result.
/// @param[in] context Test context label.
void expect_invalid(const auto &result, std::string_view context) {
  assert(!result);
  if (result) {
    const std::string label(context);
    std::fprintf(stderr, "%s: expected failure\n", label.c_str());
    std::abort();
  }
  const auto &diagnostic = result.error();
  assert(!diagnostic.message.empty());
  assert(!diagnostic.remediation.empty());
  assert(diagnostic.severity == cap::core::Severity::error);
}

} // namespace

int main() {
  // Compile-time field/type/signature assertions (frozen contract).
  static_assert(std::is_same_v<decltype(Version::major), std::uint32_t>);
  static_assert(std::is_same_v<decltype(Version::minor), std::uint32_t>);
  static_assert(std::is_same_v<decltype(Version::patch), std::uint32_t>);
  static_assert(std::is_same_v<decltype(Version::pre_release), std::string>);
  static_assert(std::is_same_v<decltype(Version::build), std::string>);
  static_assert(std::is_same_v<decltype(Dependency::kind), SourceKind>);
  static_assert(
      std::is_same_v<decltype(ResolvedDependency::version),
                     std::optional<Version>>);
  static_assert(std::is_same_v<decltype(&resolve),
                               Result<std::vector<ResolvedDependency>> (*)(
                                   std::span<const Dependency>,
                                   std::span<const std::string>,
                                   std::span<const Candidate>)>);

  // Version parsing goldens.
  {
    assert(ver("0.0.0").to_string() == "0.0.0");
    assert(ver("1.2.3").to_string() == "1.2.3");
    assert(ver("1.2.3-alpha").to_string() == "1.2.3-alpha");
    assert(ver("1.2.3-alpha.1").pre_release == "alpha.1");
    assert(ver("1.2.3+build").to_string() == "1.2.3+build");
    assert(ver("1.2.3-alpha+expand").to_string() == "1.2.3-alpha+expand");
    assert(ver("4294967295.0.0").major == 4294967295u);
  }

  // Version parsing negatives.
  {
    const std::vector<std::string> bad = {
        "",        "1",          "1.2",         "01.2.3",
        "1.02.3",  "1.2.3-01",   "1.2.3-",      "1.2.3+",
        "1.2.3 ",  " 1.2.3",     "1.2.3.4",     "v1.2.3",
        "1.2.3-alpha..1", "1.2.3-alpha.", "4294967296.0.0",
        "1.2.3-a b", "1.2.3-alpha:", "1.2.3+build!", "-1.2.3"};
    for (const std::string &text : bad) {
      auto parsed = Version::parse(text);
      assert(!parsed);
      if (parsed) {
        std::fprintf(stderr, "accepted invalid version\n");
        std::abort();
      }
      assert(parsed.error().code == ErrorCode::invalid_input);
    }
  }

  // Precedence: SemVer 2.7.0 §11 ordering, build ignored, sorting.
  {
    const std::vector<std::string> ordered = {
        "1.0.0-alpha",  "1.0.0-alpha.1", "1.0.0-alpha.beta", "1.0.0-beta",
        "1.0.0-beta.2", "1.0.0-beta.11", "1.0.0-rc.1",       "1.0.0"};
    std::vector<Version> shuffled;
    for (auto it = ordered.rbegin(); it != ordered.rend(); ++it)
      shuffled.push_back(ver(*it));
    std::stable_sort(shuffled.begin(), shuffled.end());
    for (std::size_t i = 0; i < ordered.size(); ++i)
      assert(shuffled[i].to_string() == ordered[i]);
    assert(ver("1.0.0+a") == ver("1.0.0+b"));
    assert(!(ver("1.0.0+a") != ver("1.0.0+c"))); // build ignored
    assert(ver("1.0.0") != ver("1.0.1"));
    assert(ver("2.0.0-beta") < ver("2.0.0"));
    assert(ver("1.0.0-1") < ver("1.0.0-alpha"));
    assert(ver("1.0.0-beta.2") < ver("1.0.0-beta.11"));
    assert(ver("1.0.0-alpha") < ver("1.0.0-alpha.1"));
    assert(!(ver("1.0.0") < ver("1.0.0")));
    assert(ver("1.0.0") <= ver("1.0.0"));
    assert(ver("1.0.1") > ver("1.0.0"));
    assert(ver("1.0.0") >= ver("1.0.0"));
  }

  // Requirement parsing negatives.
  {
    const std::vector<std::string> bad = {
        "",           "1.0.0",        ">=1",       ">= 1.0.0",
        "^1.2",       ">=1.2.3+build", "!=1.0.0",   "^",
        "~",          ">=",           ">=a.b.c",   "^1.0.0,,<2.0.0",
        ">=1.0.0,",   ",>=1.0.0",     "1.0.0 2.0.0", "^1.0.0 x"};
    for (const std::string &text : bad) {
      auto parsed = Requirement::parse(text);
      assert(!parsed);
      if (parsed) {
        std::fprintf(stderr, "accepted invalid requirement\n");
        std::abort();
      }
      assert(parsed.error().code == ErrorCode::invalid_input);
    }
    // Valid tokens parse.
    req("*");
    req("^1.0.0");
    req("~2.3.4");
    req("=1.2.3");
    req(">1.0.0");
    req("<=9.9.9");
    req("^1.0.0-alpha");
    req(" ^1.0.0 ");
    req("^1.0.0, <2.0.0");
  }

  // Requirement matching matrix.
  {
    // caret (Cargo semantics)
    assert(req("^1.2.3").matches(ver("1.2.3")));
    assert(req("^1.2.3").matches(ver("1.9.9")));
    assert(!req("^1.2.3").matches(ver("2.0.0")));
    assert(!req("^1.2.3").matches(ver("1.2.2")));
    assert(req("^0.2.3").matches(ver("0.2.9")));
    assert(!req("^0.2.3").matches(ver("0.3.0")));
    assert(req("^0.0.3").matches(ver("0.0.3")));
    assert(!req("^0.0.3").matches(ver("0.0.4")));
    // tilde
    assert(req("~1.2.3").matches(ver("1.2.9")));
    assert(!req("~1.2.3").matches(ver("1.3.0")));
    assert(!req("~1.2.3").matches(ver("1.2.2")));
    // equality and comparisons
    assert(req("=1.2.3").matches(ver("1.2.3")));
    assert(!req("=1.2.3").matches(ver("1.2.4")));
    assert(req(">=1.0.0").matches(ver("1.0.0")));
    assert(!req(">1.0.0").matches(ver("1.0.0")));
    assert(req("<=2.0.0").matches(ver("2.0.0")));
    assert(req("<2.0.0").matches(ver("1.9.9")));
    assert(!req("<2.0.0").matches(ver("2.0.0")));
    // star matches releases only
    assert(req("*").matches(ver("0.0.1")));
    assert(!req("*").matches(ver("1.0.0-alpha")));
    // pre-release rule
    assert(!req("^1.0.0").matches(ver("1.5.0-alpha")));
    assert(req("=1.0.0-alpha").matches(ver("1.0.0-alpha")));
    assert(!req("=1.0.0-alpha").matches(ver("1.0.0")));
    assert(req("^1.0.0-alpha").matches(ver("1.0.0-beta")));
    assert(req("^1.0.0-alpha").matches(ver("1.0.0"))); // releases pass
    assert(!req("^1.0.0-alpha").matches(ver("0.9.0")));
    // conjunctions (AND)
    assert(req("^1.0.0, <2.0.0").matches(ver("1.5.0")));
    assert(!req("^1.0.0, <1.5.0").matches(ver("1.5.0")));
    assert(req(">=1.2.0,<=1.4.0").matches(ver("1.3.0")));
    assert(!req(">=1.2.0,<=1.4.0").matches(ver("1.5.0")));
    // pre-release cores with tilde: precedence semantics — a pre-release
    // of the upper bound still satisfies <upper (1.1.0-beta < 1.1.0).
    assert(req("~1.0.0-beta").matches(ver("1.0.1-beta")));
    assert(req("~1.0.0-beta").matches(ver("1.1.0-beta")));
    assert(!req("~1.0.0-beta").matches(ver("1.1.0")));
    assert(!req("~1.0.0-beta").matches(ver("0.9.0-beta")));
    // unrepresentable caret/tilde upper bounds (uint32 max): the bound is
    // removed, so only versions at/above the core match (no component can
    // exceed uint32 max).
    assert(req("^4294967295.0.0").matches(ver("4294967295.0.0")));
    assert(req("^4294967295.0.0").matches(ver("4294967295.9.9")));
    assert(!req("^4294967295.0.0").matches(ver("4294967294.0.0")));
    assert(req("^0.0.4294967295").matches(ver("0.0.4294967295")));
    assert(!req("^0.0.4294967295").matches(ver("0.0.4294967294")));
    assert(req("~0.4294967295.0").matches(ver("0.4294967295.9")));
    assert(!req("~0.4294967295.0").matches(ver("0.4294967294.0")));
  }

  // Resolution golden: mixed kinds, input order, highest match, pins.
  {
    const std::vector<std::string> members = {"app", "lib"};
    const std::vector<Dependency> deps = {
        ws_dep("lib", ""),
        ws_dep("app", "^1.0.0"),
        path_dep("localpath", "vendor/local"),
        git_dep("gitdep", "https://example.invalid/g.git", "v1.2.3"),
        reg_dep("regdep", "example", "^1.0.0"),
    };
    const std::vector<Candidate> candidates = {
        cand("regdep", ver("1.0.0")),
        cand("regdep", ver("1.2.0")),
        cand("regdep", ver("2.0.0")),
    };
    auto out = resolve(deps, members, candidates);
    assert(out);
    if (!out) {
      std::fprintf(stderr, "golden resolution failed: %s\n",
                   out.error().message.c_str());
      std::abort();
    }
    assert(out->size() == 5);
    assert((*out)[0].name == "lib");
    assert((*out)[0].kind == SourceKind::Workspace);
    assert(!(*out)[0].version);
    assert((*out)[1].name == "app");
    assert((*out)[1].kind == SourceKind::Workspace);
    assert((*out)[2].kind == SourceKind::Path);
    assert((*out)[2].path == "vendor/local");
    assert((*out)[3].kind == SourceKind::Git);
    assert((*out)[3].git_url == "https://example.invalid/g.git");
    assert((*out)[3].git_rev == "v1.2.3");
    assert((*out)[4].kind == SourceKind::Registry);
    assert((*out)[4].version && (*out)[4].version->to_string() == "1.2.0");
    assert((*out)[4].registry == "example");

    // Determinism: identical inputs render identically.
    auto again = resolve(deps, members, candidates);
    assert(again && render(*again) == render(*out));
  }

  // Resolution negatives.
  {
    const std::vector<std::string> members = {"app", "lib"};
    const std::vector<Candidate> one_x = {cand("regdep", ver("1.0.0"))};

    {
      const std::vector<Dependency> deps = {ws_dep("ghost", "")};
      expect_invalid(resolve(deps, members, one_x), "unknown member");
    }
    {
      const std::vector<Dependency> deps = {reg_dep("regdep", "ex", "^1.0.0")};
      expect_invalid(resolve(deps, members, {}), "no candidates");
    }
    {
      const std::vector<Dependency> deps = {reg_dep("regdep", "ex", "^2.0.0")};
      expect_invalid(resolve(deps, members, one_x), "no match");
    }
    {
      const std::vector<Candidate> dup = {cand("regdep", ver("1.0.0")),
                                          cand("regdep", ver("1.0.0"))};
      const std::vector<Dependency> deps = {reg_dep("regdep", "ex", "^1.0.0")};
      expect_invalid(resolve(deps, members, dup), "duplicate candidate");
    }
    {
      const std::vector<Dependency> deps = {
          git_dep("app", "https://example.invalid/g.git", "v1")};
      expect_invalid(resolve(deps, members, one_x), "shadowing member");
    }
    {
      Dependency with_req = path_dep("local", "vendor");
      with_req.requirement = "^1.0.0";
      const std::vector<Dependency> deps = {with_req};
      expect_invalid(resolve(deps, members, one_x), "version on path");
    }
    {
      Dependency with_req = git_dep("gitdep", "https://x.invalid/g", "v1");
      with_req.requirement = "^1.0.0";
      const std::vector<Dependency> deps = {with_req};
      expect_invalid(resolve(deps, members, one_x), "version on git");
    }
    {
      const std::vector<Dependency> deps = {ws_dep("app", ""),
                                            ws_dep("app", "^1.0.0")};
      expect_invalid(resolve(deps, members, one_x), "duplicate name");
    }
    {
      const std::vector<Dependency> deps = {ws_dep("", "")};
      expect_invalid(resolve(deps, members, one_x), "empty name");
    }
    {
      const std::vector<Dependency> deps = {reg_dep("regdep", "", "^1.0.0")};
      expect_invalid(resolve(deps, members, one_x), "missing registry");
    }
    {
      const std::vector<Dependency> deps = {git_dep("gitdep", "", "v1")};
      expect_invalid(resolve(deps, members, one_x), "missing git url");
    }
    {
      const std::vector<Dependency> deps = {path_dep("local", "")};
      expect_invalid(resolve(deps, members, one_x), "missing path");
    }
    {
      const std::vector<Dependency> deps = {reg_dep("regdep", "ex", "bogus")};
      expect_invalid(resolve(deps, members, one_x), "bad requirement");
    }
    {
      const std::vector<Dependency> deps = {ws_dep("app", "bogus")};
      expect_invalid(resolve(deps, members, one_x), "bad workspace req");
    }
    {
      const std::vector<Candidate> bad_name = {cand("", ver("1.0.0"))};
      const std::vector<Dependency> deps = {reg_dep("regdep", "ex", "*")};
      expect_invalid(resolve(deps, members, bad_name), "empty cand name");
    }
  }

  // G5 coverage lift: the comparison directions, validation branches and
  // character classes the suite had not reached — best-match selection
  // over non-ascending candidates, precedence comparisons in both
  // orders, "*" against a pre-release candidate (Any matches release
  // versions only), the empty-requirement default, git field validation,
  // identifier character classes, and requirement trimming.
  {
    const std::vector<std::string> members = {"app", "lib"};
    // Non-ascending candidates: `>` takes its false direction and the
    // best re-selection stays.
    const std::vector<Candidate> unordered = {cand("regdep", ver("1.2.0")),
                                              cand("regdep", ver("1.0.0")),
                                              cand("regdep", ver("1.1.0"))};
    const std::vector<Dependency> caret_deps = {reg_dep("regdep", "ex",
                                                        "^1.0.0")};
    auto out = resolve(caret_deps, members, unordered);
    assert(out && out->size() == 1);
    if (out && out->size() == 1)
      assert(out->front().version->to_string() == "1.2.0");
    // Precedence comparisons in both orders.
    assert(ver("1.0.0") > ver("1.0.0-alpha"));
    assert(ver("1.0.0-alpha") < ver("1.0.0"));
    assert(ver("1.0.0-alpha.1") > ver("1.0.0-alpha"));
    assert(ver("1.0.0-alpha") < ver("1.0.0-alpha.1"));
    assert(ver("1.0.0-alpha") < ver("1.0.0-beta"));
    assert(ver("1.2.0") > ver("1.0.0"));
    // Numeric pre-release identifiers compare numerically (2 < 11).
    assert(ver("1.0.0-beta.2") < ver("1.0.0-beta.11"));
    // "*" matches release versions only: a pre-release candidate yields
    // no match.
    const std::vector<Candidate> pre = {cand("regdep", ver("1.0.0-alpha"))};
    const std::vector<Dependency> any_deps = {reg_dep("regdep", "ex", "*")};
    expect_invalid(resolve(any_deps, members, pre),
                   "any against pre-release");
    // An empty requirement defaults to "*".
    const std::vector<Dependency> empty_req = {reg_dep("regdep", "ex", "")};
    const std::vector<Candidate> one_plain = {cand("regdep", ver("1.0.0"))};
    out = resolve(empty_req, members, one_plain);
    assert(out && out->size() == 1);
    if (out && out->size() == 1)
      assert(out->front().version->to_string() == "1.0.0");
    // Git dependencies without url or rev fail.
    const std::vector<Dependency> git_no_url = {git_dep("g", "", "v1")};
    const std::vector<Dependency> git_no_rev = {
        git_dep("g", "https://x", "")};
    const std::vector<Candidate> no_cands{};
    expect_invalid(resolve(git_no_url, members, no_cands), "git without url");
    expect_invalid(resolve(git_no_rev, members, no_cands), "git without rev");
    // Identifier character classes: uppercase, numeric and dotted
    // pre-release identifiers, mixed-case build.
    assert(Version::parse("1.0.0-ALPHA"));
    assert(Version::parse("1.0.0-1"));
    assert(Version::parse("1.0.0-0.3.5"));
    assert(Version::parse("1.0.0+aB7"));
    // A non-digit core component is invalid.
    assert(!Version::parse("1.a.3"));
    // Requirement trimming: tabs and spaces around tokens and commas
    // (req aborts on failure).
    req("\t^1.0.0\t");
    req(" ^1.0.0 ");
    req("^1.0.0, ^2.0.0");
    req(">=1.0.0");
    req("<=1.0.0");
  }

  std::printf("cap-resolver: all checks passed\n");
  return 0;
}
