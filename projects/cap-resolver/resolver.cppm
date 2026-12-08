// cap-resolver: SemVer and source-pinned dependency resolution.
// Normative contract: projects/cap-resolver/CONTRACTS.md
// ("Frozen G2 slice — SemVer and source-pinned resolution", 2026-12-08).
// Pure computation: no filesystem, process, network or registry access;
// workspace membership and candidate versions are injected by the caller.
module;

#include <compare>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

export module cap.resolver;

import cap.core.diagnostic;

export namespace cap::resolver {

using cap::core::Diagnostic;
using cap::core::ErrorCode;
using cap::core::Result;
using cap::core::Severity;

/// Semantic version (SemVer 2.7.0) with build metadata ignored for
/// precedence.
struct Version {
  /// Major component.
  std::uint32_t major = 0;
  /// Minor component.
  std::uint32_t minor = 0;
  /// Patch component.
  std::uint32_t patch = 0;
  /// Pre-release identifiers without the leading '-', empty for a release.
  std::string pre_release;
  /// Build metadata without the leading '+', empty when absent; ignored
  /// for precedence.
  std::string build;

  /// Parses a SemVer 2.7.0 version.
  /// @param[in] text Borrowed version text, valid for this call.
  /// @return Result<Version> The parsed version, or invalid_input with a
  ///         stable reason and offset; the raw input never appears.
  /// @throws std::bad_alloc, std::length_error While building the result.
  static Result<Version> parse(std::string_view text);

  /// Renders the canonical encoding (major.minor.patch[-pre][+build]).
  /// @return std::string Canonical text; may throw std::bad_alloc.
  [[nodiscard]] std::string to_string() const;

  /// Precedence comparison; build metadata is ignored.
  /// @param[in] other Right operand.
  /// @return std::strong_ordering Ordering by SemVer 2.7.0 §11.
  [[nodiscard]] std::strong_ordering
  operator<=>(const Version &other) const noexcept {
    const int order = compare_precedence(*this, other);
    if (order < 0)
      return std::strong_ordering::less;
    if (order > 0)
      return std::strong_ordering::greater;
    return std::strong_ordering::equal;
  }

  /// Precedence equality; build metadata is ignored (1.0.0+a equals
  /// 1.0.0+b).
  /// @param[in] other Right operand.
  /// @return bool True when precedence is equal.
  [[nodiscard]] bool
  operator==(const Version &other) const noexcept {
    return compare_precedence(*this, other) == 0;
  }

private:
  /// Full precedence comparison as -1/0/1 (build ignored).
  /// @param[in] a Left version.
  /// @param[in] b Right version.
  /// @return int Ordering sign.
  static int compare_precedence(const Version &a, const Version &b) noexcept;

  /// Compares two dot-separated pre-release identifier sequences.
  /// @param[in] a Left pre-release text (no leading '-').
  /// @param[in] b Right pre-release text (no leading '-').
  /// @return int Ordering sign; numeric identifiers compare by length then
  ///         bytes (exact for arbitrary size); a shorter identifier set
  ///         ranks lower when all shared identifiers are equal.
  static int compare_pre_release(std::string_view a,
                                 std::string_view b) noexcept;

  /// Reads one numeric core identifier at \p pos (no leading zeros,
  /// uint32 range).
  /// @param[in] text Source text.
  /// @param[in,out] pos Cursor advanced past the identifier on success.
  /// @param[out] value Parsed value on success.
  /// @return bool True on success.
  static bool parse_numeric(std::string_view text, std::size_t &pos,
                            std::uint32_t &value) noexcept;

  /// True when every byte is an ASCII digit.
  /// @param[in] s Candidate text.
  /// @return bool True for nonempty all-digit text.
  static bool all_digits(std::string_view s) noexcept;

  /// True for a valid pre-release sequence (numeric identifiers reject
  /// leading zeros).
  /// @param[in] s Pre-release text (no leading '-').
  /// @return bool True when valid.
  static bool valid_pre_release(std::string_view s) noexcept;

  /// True for a valid build sequence (numeric identifiers may have
  /// leading zeros).
  /// @param[in] s Build text (no leading '+').
  /// @return bool True when valid.
  static bool valid_build(std::string_view s) noexcept;

  /// Validates one dot-separated identifier sequence.
  /// @param[in] s Identifier sequence text.
  /// @param[in] numeric_no_leading_zeros True for pre-release (reject
  ///            leading zeros in numeric identifiers).
  /// @return bool True when valid.
  static bool valid_identifiers(std::string_view s,
                                bool numeric_no_leading_zeros) noexcept;
};

/// One parsed requirement token over the frozen subset.
/// @internal
struct RequirementToken {
  /// Token operator.
  enum class Op { Any, Eq, Caret, Tilde, Gt, Ge, Lt, Le };
  /// Token operator.
  Op op = Op::Any;
  /// Core version of the token (pre-release present for explicit
  /// pre-release tokens).
  Version core;
};

/// A parsed version requirement over the frozen subset.
class Requirement {
public:
  /// Parses one token or a comma-separated conjunction (AND semantics).
  /// @param[in] text Borrowed requirement text, valid for this call.
  /// @return Result<Requirement> The parsed requirement, or invalid_input
  ///         with a stable reason; the raw text never appears.
  /// @throws std::bad_alloc, std::length_error While building the result.
  static Result<Requirement> parse(std::string_view text);

  /// True when \p version satisfies every token (with the frozen
  /// pre-release rule).
  /// @param[in] version Candidate version.
  /// @return bool Match result; never throws.
  [[nodiscard]] bool matches(const Version &version) const noexcept {
    const bool version_is_pre = !version.pre_release.empty();
    bool any_pre_token = false;
    for (const RequirementToken &token : tokens_) {
      if (!token.core.pre_release.empty())
        any_pre_token = true;
      if (!token_matches(token, version))
        return false;
    }
    // Frozen pre-release rule: a pre-release version matches only when an
    // explicit pre-release token's comparison includes it.
    return !version_is_pre || any_pre_token;
  }

private:
  /// Parsed tokens in source order.
  std::vector<RequirementToken> tokens_;

  /// Evaluates one token against a version.
  /// @param[in] token Candidate token.
  /// @param[in] version Candidate version.
  /// @return bool Match result; never throws.
  static bool token_matches(const RequirementToken &token,
                            const Version &version) noexcept;

  /// True when \p v is below the exclusive caret upper bound of \p core
  /// (major+1.0.0, or 0.minor+1.0, or 0.0.patch+1 per Cargo semantics;
  /// an unrepresentable bound removes the upper limit).
  /// @param[in] core Token core version.
  /// @param[in] v Candidate version.
  /// @return bool Bound result.
  static bool below_caret_upper(const Version &core,
                                const Version &v) noexcept;

  /// True when \p v is below the exclusive tilde upper bound of \p core
  /// (major.minor+1.0; an unrepresentable bound removes the upper limit).
  /// @param[in] core Token core version.
  /// @param[in] v Candidate version.
  /// @return bool Bound result.
  static bool below_tilde_upper(const Version &core,
                                const Version &v) noexcept;
};

/// Dependency source kind (frozen G2 vocabulary).
enum class SourceKind {
  /// Workspace member resolved by name.
  Workspace,
  /// Declared workspace-relative path (pinned verbatim).
  Path,
  /// Git url + declared rev (immutable revision resolution is the fetch
  /// layer's job).
  Git,
  /// Registry name + SemVer requirement resolved against injected
  /// candidates.
  Registry,
};

/// One declared dependency input.
struct Dependency {
  /// Declared dependency name (required, unique across the input).
  std::string name;
  /// Source kind.
  SourceKind kind = SourceKind::Workspace;
  /// Requirement text (Workspace/Registry; must be empty for Path/Git).
  std::string requirement;
  /// Declared relative path (Path).
  std::string path;
  /// Git url (Git).
  std::string git_url;
  /// Declared git rev (Git).
  std::string git_rev;
  /// Registry name (Registry).
  std::string registry;
};

/// One candidate version entry from the injected index.
struct Candidate {
  /// Package name.
  std::string name;
  /// Candidate version.
  Version version;
};

/// One resolved dependency output entry (input declaration order).
struct ResolvedDependency {
  /// Dependency name.
  std::string name;
  /// Resolved version (Registry kind in this slice; otherwise empty).
  std::optional<Version> version;
  /// Source kind.
  SourceKind kind = SourceKind::Workspace;
  /// Passed-through path (Path).
  std::string path;
  /// Passed-through git url (Git).
  std::string git_url;
  /// Passed-through declared rev (Git).
  std::string git_rev;
  /// Passed-through registry name (Registry).
  std::string registry;
};

/// Resolves each dependency independently, in declaration order.
///
/// Pure: identical inputs produce identical output; independent calls run
/// concurrently with no shared state. Workspace dependencies must name a
/// member; external sources shadowing a member name are integrity
/// failures; path/git pins pass through verbatim; registry dependencies
/// select the highest matching candidate. A duplicate dependency name is
/// invalid_input.
/// @param[in] dependencies Borrowed inputs, valid for this call.
/// @param[in] workspace_members Borrowed member names, valid for this call.
/// @param[in] candidates Borrowed candidate index, valid for this call.
/// @return Result<std::vector<ResolvedDependency>> Resolution in input
///         order, or invalid_input / missing_resource / integrity_failure
///         with a stable reason naming the dependency and requirement.
/// @throws std::bad_alloc, std::length_error While building the result.
Result<std::vector<ResolvedDependency>> resolve(
    std::span<const Dependency> dependencies,
    std::span<const std::string> workspace_members,
    std::span<const Candidate> candidates);

} // namespace cap::resolver

namespace cap::resolver::detail {

/// Builds a failed value result carrying one diagnostic.
/// @tparam T Result value type.
/// @param[in] code Diagnostic error code.
/// @param[in] message Stable reason text.
/// @param[in] fix One-line remedy.
/// @return Result<T> Failed result carrying the diagnostic.
template <typename T>
Result<T> resolver_error(ErrorCode code, std::string message,
                         std::string fix) {
  Diagnostic d;
  d.code = code;
  d.severity = Severity::error;
  d.message = std::move(message);
  d.remediation = std::move(fix);
  return std::unexpected<Diagnostic>(std::move(d));
}

/// Strips leading and trailing spaces and tabs.
/// @param[in] text Candidate text.
/// @return std::string_view Trimmed view.
inline std::string_view trim(std::string_view text) noexcept {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t'))
    ++begin;
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t'))
    --end;
  return text.substr(begin, end - begin);
}

} // namespace cap::resolver::detail

namespace cap::resolver {

// ---------------------------------------------------------------------------
// Version implementation
// ---------------------------------------------------------------------------

bool Version::all_digits(std::string_view s) noexcept {
  if (s.empty())
    return false;
  for (char c : s)
    if (c < '0' || c > '9')
      return false;
  return true;
}

bool Version::valid_identifiers(std::string_view s,
                                bool numeric_no_leading_zeros) noexcept {
  if (s.empty())
    return false;
  std::size_t start = 0;
  while (true) {
    const std::size_t dot = s.find('.', start);
    const std::size_t end = dot == std::string_view::npos ? s.size() : dot;
    const std::string_view id = s.substr(start, end - start);
    if (id.empty())
      return false;
    for (char c : id) {
      const unsigned char u = static_cast<unsigned char>(c);
      if (!((u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') ||
            (u >= 'a' && u <= 'z') || u == '-'))
        return false;
    }
    if (numeric_no_leading_zeros && id.size() > 1 && id[0] == '0' &&
        all_digits(id))
      return false;
    if (dot == std::string_view::npos)
      break;
    start = dot + 1;
  }
  return true;
}

bool Version::valid_pre_release(std::string_view s) noexcept {
  return !s.empty() && valid_identifiers(s, true);
}

bool Version::valid_build(std::string_view s) noexcept {
  return !s.empty() && valid_identifiers(s, false);
}

bool Version::parse_numeric(std::string_view text, std::size_t &pos,
                            std::uint32_t &value) noexcept {
  const std::size_t start = pos;
  while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
    ++pos;
  const std::size_t length = pos - start;
  if (length == 0)
    return false;
  if (length > 1 && text[start] == '0')
    return false; // leading zeros are invalid
  std::uint64_t accumulator = 0;
  for (std::size_t i = start; i < pos; ++i) {
    accumulator = accumulator * 10 + static_cast<std::uint64_t>(text[i] - '0');
    if (accumulator > UINT32_MAX)
      return false; // out of uint32 range
  }
  value = static_cast<std::uint32_t>(accumulator);
  return true;
}

Result<Version> Version::parse(std::string_view text) {
  Version version;
  std::size_t pos = 0;
  std::uint32_t *const components[3] = {&version.major, &version.minor,
                                        &version.patch};
  for (std::size_t i = 0; i < 3; ++i) {
    if (i > 0) {
      if (pos >= text.size() || text[pos] != '.')
        return detail::resolver_error<Version>(
            ErrorCode::invalid_input,
            "SemVer core requires dot-separated numeric identifiers",
            "use MAJOR.MINOR.PATCH");
      ++pos;
    }
    if (!parse_numeric(text, pos, *components[i]))
      return detail::resolver_error<Version>(
          ErrorCode::invalid_input,
          "invalid numeric core identifier at offset " + std::to_string(pos),
          "use decimal identifiers without leading zeros within uint32");
  }
  if (pos < text.size() && text[pos] == '-') {
    ++pos;
    std::size_t end = pos;
    while (end < text.size() && text[end] != '+')
      ++end;
    version.pre_release.assign(text.substr(pos, end - pos));
    if (!valid_pre_release(version.pre_release))
      return detail::resolver_error<Version>(
          ErrorCode::invalid_input,
          "invalid pre-release identifiers at offset " +
              std::to_string(pos - 1),
          "use dot-separated alphanumeric/hyphen identifiers; numeric "
          "identifiers reject leading zeros");
    pos = end;
  }
  if (pos < text.size() && text[pos] == '+') {
    ++pos;
    version.build.assign(text.substr(pos));
    if (!valid_build(version.build))
      return detail::resolver_error<Version>(
          ErrorCode::invalid_input, "invalid build metadata",
          "use dot-separated alphanumeric/hyphen identifiers");
    pos = text.size();
  }
  if (pos != text.size())
    return detail::resolver_error<Version>(
        ErrorCode::invalid_input,
        "trailing characters at offset " + std::to_string(pos),
        "a version is MAJOR.MINOR.PATCH[-pre][+build]");
  return version;
}

std::string Version::to_string() const {
  std::string out = std::to_string(major) + "." + std::to_string(minor) +
                    "." + std::to_string(patch);
  if (!pre_release.empty())
    out += "-" + pre_release;
  if (!build.empty())
    out += "+" + build;
  return out;
}

int Version::compare_precedence(const Version &a, const Version &b) noexcept {
  if (a.major != b.major)
    return a.major < b.major ? -1 : 1;
  if (a.minor != b.minor)
    return a.minor < b.minor ? -1 : 1;
  if (a.patch != b.patch)
    return a.patch < b.patch ? -1 : 1;
  const bool a_pre = !a.pre_release.empty();
  const bool b_pre = !b.pre_release.empty();
  if (!a_pre && !b_pre)
    return 0;
  if (!a_pre)
    return 1; // a release outranks its pre-releases
  if (!b_pre)
    return -1;
  return compare_pre_release(a.pre_release, b.pre_release);
}

int Version::compare_pre_release(std::string_view a,
                                 std::string_view b) noexcept {
  std::size_t a_pos = 0;
  std::size_t b_pos = 0;
  while (true) {
    const std::size_t a_dot = a.find('.', a_pos);
    const std::size_t b_dot = b.find('.', b_pos);
    const std::string_view a_id =
        a.substr(a_pos, a_dot == std::string_view::npos
                                ? std::string_view::npos
                                : a_dot - a_pos);
    const std::string_view b_id =
        b.substr(b_pos, b_dot == std::string_view::npos
                                ? std::string_view::npos
                                : b_dot - b_pos);
    const bool a_numeric = all_digits(a_id);
    const bool b_numeric = all_digits(b_id);
    if (a_numeric && b_numeric) {
      // No leading zeros in valid identifiers: longer means larger; equal
      // lengths compare bytewise.
      if (a_id.size() != b_id.size())
        return a_id.size() < b_id.size() ? -1 : 1;
    } else if (a_numeric != b_numeric) {
      return a_numeric ? -1 : 1; // numeric ranks below alphanumeric
    }
    const int order = a_id.compare(b_id);
    if (order != 0)
      return order < 0 ? -1 : 1;
    const bool a_done = a_dot == std::string_view::npos;
    const bool b_done = b_dot == std::string_view::npos;
    if (a_done && b_done)
      return 0;
    if (a_done)
      return -1; // fewer identifiers rank lower
    if (b_done)
      return 1;
    a_pos = a_dot + 1;
    b_pos = b_dot + 1;
  }
}

// ---------------------------------------------------------------------------
// Requirement implementation
// ---------------------------------------------------------------------------

namespace {

/// Parses one token (operator prefix + SemVer core, or "*") into \p out.
/// @param[in] token Trimmed token text.
/// @param[out] out Parsed token on success.
/// @return bool True on success; build metadata in a core is rejected.
bool parse_requirement_token(std::string_view token,
                             RequirementToken &out) noexcept {
  if (token == "*") {
    out.op = RequirementToken::Op::Any;
    return true;
  }
  RequirementToken::Op op;
  std::size_t skip;
  if (token.starts_with(">=")) {
    op = RequirementToken::Op::Ge;
    skip = 2;
  } else if (token.starts_with("<=")) {
    op = RequirementToken::Op::Le;
    skip = 2;
  } else if (token.starts_with('^')) {
    op = RequirementToken::Op::Caret;
    skip = 1;
  } else if (token.starts_with('~')) {
    op = RequirementToken::Op::Tilde;
    skip = 1;
  } else if (token.starts_with('=')) {
    op = RequirementToken::Op::Eq;
    skip = 1;
  } else if (token.starts_with('>')) {
    op = RequirementToken::Op::Gt;
    skip = 1;
  } else if (token.starts_with('<')) {
    op = RequirementToken::Op::Lt;
    skip = 1;
  } else {
    return false;
  }
  auto core = Version::parse(token.substr(skip));
  if (!core || !core->build.empty())
    return false;
  out.op = op;
  out.core = std::move(*core);
  return true;
}

} // namespace

Result<Requirement> Requirement::parse(std::string_view text) {
  Requirement requirement;
  std::size_t start = 0;
  while (true) {
    const std::size_t comma = text.find(',', start);
    std::string_view token = text.substr(
        start, comma == std::string_view::npos ? std::string_view::npos
                                               : comma - start);
    token = detail::trim(token);
    if (token.empty())
      return detail::resolver_error<Requirement>(
          ErrorCode::invalid_input, "empty requirement token",
          "use the frozen subset: * = ^ ~ > >= < <= with comma conjunctions");
    RequirementToken parsed;
    if (!parse_requirement_token(token, parsed))
      return detail::resolver_error<Requirement>(
          ErrorCode::invalid_input, "invalid requirement token",
          "use the frozen subset: * = ^ ~ > >= < <= with comma conjunctions");
    requirement.tokens_.push_back(std::move(parsed));
    if (comma == std::string_view::npos)
      break;
    start = comma + 1;
  }
  return requirement;
}

bool Requirement::token_matches(const RequirementToken &token,
                                const Version &version) noexcept {
  switch (token.op) {
  case RequirementToken::Op::Any:
    return version.pre_release.empty();
  case RequirementToken::Op::Eq:
    return version == token.core;
  case RequirementToken::Op::Gt:
    return version > token.core;
  case RequirementToken::Op::Ge:
    return version >= token.core;
  case RequirementToken::Op::Lt:
    return version < token.core;
  case RequirementToken::Op::Le:
    return version <= token.core;
  case RequirementToken::Op::Caret:
    return version >= token.core &&
           below_caret_upper(token.core, version);
  case RequirementToken::Op::Tilde:
    return version >= token.core &&
           below_tilde_upper(token.core, version);
  }
  return false; // unreachable for valid tokens
}

bool Requirement::below_caret_upper(const Version &core,
                                    const Version &v) noexcept {
  Version upper;
  if (core.major > 0) {
    if (core.major == UINT32_MAX)
      return true; // the bound is unrepresentable: no upper limit
    upper.major = core.major + 1;
  } else if (core.minor > 0) {
    upper.minor = core.minor + 1;
  } else {
    if (core.patch == UINT32_MAX)
      return true;
    upper.patch = core.patch + 1;
  }
  return v < upper;
}

bool Requirement::below_tilde_upper(const Version &core,
                                    const Version &v) noexcept {
  if (core.minor == UINT32_MAX)
    return true; // the bound is unrepresentable: no upper limit
  Version upper;
  upper.major = core.major;
  upper.minor = core.minor + 1;
  return v < upper;
}

// ---------------------------------------------------------------------------
// resolve implementation
// ---------------------------------------------------------------------------

Result<std::vector<ResolvedDependency>> resolve(
    std::span<const Dependency> dependencies,
    std::span<const std::string> workspace_members,
    std::span<const Candidate> candidates) {
  std::unordered_set<std::string_view> members;
  members.reserve(workspace_members.size() * 2);
  for (const std::string &member : workspace_members)
    members.insert(member);

  std::unordered_map<std::string_view, std::vector<const Candidate *>>
      by_name;
  by_name.reserve(candidates.size() * 2);
  for (const Candidate &candidate : candidates) {
    if (candidate.name.empty())
      return detail::resolver_error<std::vector<ResolvedDependency>>(
          ErrorCode::invalid_input, "candidate with empty name",
          "the candidate index must carry package names");
    std::vector<const Candidate *> &list = by_name[candidate.name];
    for (const Candidate *existing : list)
      if (existing->version == candidate.version)
        return detail::resolver_error<std::vector<ResolvedDependency>>(
            ErrorCode::invalid_input,
            "duplicate candidate version: " + candidate.name + " " +
                candidate.version.to_string(),
            "each (name, version) pair must appear once");
    list.push_back(&candidate);
  }

  std::unordered_set<std::string_view> seen_names;
  seen_names.reserve(dependencies.size() * 2);
  std::vector<ResolvedDependency> resolved;
  resolved.reserve(dependencies.size());

  for (const Dependency &dependency : dependencies) {
    if (dependency.name.empty())
      return detail::resolver_error<std::vector<ResolvedDependency>>(
          ErrorCode::invalid_input, "dependency with empty name",
          "every dependency declares its package name");
    if (!seen_names.insert(dependency.name).second)
      return detail::resolver_error<std::vector<ResolvedDependency>>(
          ErrorCode::invalid_input,
          "duplicate dependency name: " + dependency.name,
          "declare each dependency once");
    if (dependency.kind != SourceKind::Workspace &&
        members.count(dependency.name) != 0)
      return detail::resolver_error<std::vector<ResolvedDependency>>(
          ErrorCode::integrity_failure,
          "dependency shadows workspace member: " + dependency.name,
          "workspace members are authoritative; remove the external "
          "dependency or the member");

    ResolvedDependency entry;
    entry.name = dependency.name;
    entry.kind = dependency.kind;
    switch (dependency.kind) {
    case SourceKind::Workspace: {
      if (members.count(dependency.name) == 0)
        return detail::resolver_error<std::vector<ResolvedDependency>>(
            ErrorCode::missing_resource,
            "workspace member not found: " + dependency.name,
            "add the member to the workspace or change the dependency");
      if (!dependency.requirement.empty()) {
        auto requirement = Requirement::parse(dependency.requirement);
        if (!requirement)
          return detail::resolver_error<std::vector<ResolvedDependency>>(
              ErrorCode::invalid_input,
              "invalid version requirement for dependency " +
                  dependency.name,
              "use the frozen subset: * = ^ ~ > >= < <= with comma "
              "conjunctions");
      }
      break;
    }
    case SourceKind::Path: {
      if (dependency.path.empty())
        return detail::resolver_error<std::vector<ResolvedDependency>>(
            ErrorCode::invalid_input,
            "path dependency without a path: " + dependency.name,
            "declare the workspace-relative path");
      if (!dependency.requirement.empty())
        return detail::resolver_error<std::vector<ResolvedDependency>>(
            ErrorCode::invalid_input,
            "version requirement on path dependency: " + dependency.name,
            "path dependencies pin by path in this slice");
      entry.path = dependency.path;
      break;
    }
    case SourceKind::Git: {
      if (dependency.git_url.empty() || dependency.git_rev.empty())
        return detail::resolver_error<std::vector<ResolvedDependency>>(
            ErrorCode::invalid_input,
            "git dependency without url or rev: " + dependency.name,
            "declare the git url and rev");
      if (!dependency.requirement.empty())
        return detail::resolver_error<std::vector<ResolvedDependency>>(
            ErrorCode::invalid_input,
            "version requirement on git dependency: " + dependency.name,
            "git dependencies pin by url and rev in this slice");
      entry.git_url = dependency.git_url;
      entry.git_rev = dependency.git_rev;
      break;
    }
    case SourceKind::Registry: {
      if (dependency.registry.empty())
        return detail::resolver_error<std::vector<ResolvedDependency>>(
            ErrorCode::invalid_input,
            "registry dependency without a registry: " + dependency.name,
            "declare the registry name");
      auto requirement = Requirement::parse(
          dependency.requirement.empty() ? "*" : dependency.requirement);
      if (!requirement)
        return detail::resolver_error<std::vector<ResolvedDependency>>(
            ErrorCode::invalid_input,
            "invalid version requirement for dependency " +
                dependency.name,
            "use the frozen subset: * = ^ ~ > >= < <= with comma "
            "conjunctions");
      const Version *best = nullptr;
      const auto found = by_name.find(dependency.name);
      if (found != by_name.end()) {
        for (const Candidate *candidate : found->second) {
          if (!requirement->matches(candidate->version))
            continue;
          if (best == nullptr || candidate->version > *best)
            best = &candidate->version;
        }
      }
      if (best == nullptr)
        return detail::resolver_error<std::vector<ResolvedDependency>>(
            ErrorCode::missing_resource,
            "no candidate version satisfies " + dependency.name + " " +
                dependency.requirement,
            "add a matching candidate to the index or relax the "
            "requirement");
      entry.version = *best;
      entry.registry = dependency.registry;
      break;
    }
    }
    resolved.push_back(std::move(entry));
  }
  return resolved;
}

} // namespace cap::resolver
