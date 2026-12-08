// cap-build: GCC depfile rule decoding.
// Ported 2026-12-08 from the M2 reference (amp.build.depfile on
// work/stage2-sdk-review-candidate) per goal G3 ("port/re-verify/adapt
// M2 reference ... depfile scans ... to ADR-0027"); behavior unchanged,
// contract in CONTRACTS.md "Frozen G3 slice — GCC depfile decoding".
// Pure synchronous decoding — no IO, no process, no synchronization.
module;

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.build.depfile;

import cap.core.diagnostic;

export namespace cap::build {
/// Decodes one pinned GCC 16 dependency rule without IO or Make evaluation.
/// @param[in] report std::string_view — Borrowed GCC report bytes.
/// @param[in] expected_object std::string_view — Borrowed absolute exact target
/// spelling. The report must end in LF and every continuation must precede
/// another prerequisite.
/// @return cap::core::Result<std::vector<std::string>> — Owned ordered
/// prerequisites, or invalid_input for malformed, unsupported or mismatched
/// input. Does not retain either view. GCC encoding is not injective, so the
/// decoded list alone does not establish cache safety.
/// @throws std::bad_alloc if allocation fails.
/// @throws std::length_error if an output exceeds its maximum size.
cap::core::Result<std::vector<std::string>>
parse_gcc_depfile(std::string_view report, std::string_view expected_object);
} // namespace cap::build

namespace cap::build {
namespace {
/// Reports an invalid GCC dependency rule.
/// @return cap::core::Result<std::vector<std::string>> — invalid_input.
/// @throws std::bad_alloc if allocation fails.
/// @throws std::length_error if the diagnostic exceeds its maximum size.
auto invalid() -> cap::core::Result<std::vector<std::string>> {
  cap::core::Diagnostic error;
  error.code = cap::core::ErrorCode::invalid_input;
  error.message = "invalid GCC dependency report";
  return std::unexpected(std::move(error));
}

/// Decodes one nonempty target or prerequisite token.
/// @param[in] report std::string_view — Borrowed report.
/// @param[in,out] pos std::size_t& — Current byte offset, advanced on success.
/// @param[out] spelling std::string& — Decoded spelling, appended to.
/// @param[in] target bool — Stop at a colon only after matching expected.
/// @param[in] expected std::string_view — Exact target spelling when target.
/// @return bool — True on a valid nonempty token; false on unsupported bytes.
/// @throws std::bad_alloc if allocation fails.
/// @throws std::length_error if the token exceeds its maximum size.
bool decode_token(std::string_view report, std::size_t &pos,
                  std::string &spelling, bool target,
                  std::string_view expected) {
  while (pos < report.size()) {
    const auto c = static_cast<unsigned char>(report[pos]);
    if (target && spelling.size() == expected.size() && c == ':')
      break;
    if (c == ' ' || c == '\t' || c == '\n')
      break;
    if (c < 0x20 || c == 0x7f || c == '#')
      return false;
    if (c == '$') {
      if (pos + 1 >= report.size() || report[pos + 1] != '$')
        return false;
      spelling += '$';
      pos += 2;
    } else if (c == '\\') {
      const auto start = pos;
      while (pos < report.size() && report[pos] == '\\')
        ++pos;
      const auto count = pos - start;
      if (pos == report.size() || report[pos] == '\n')
        return false;
      const char next = report[pos];
      if (next == ' ' || next == '\t') {
        if (count % 2 == 0)
          return false;
        spelling.append(count / 2, '\\');
        spelling += next;
        ++pos;
      } else if (next == '#') {
        spelling.append(count - 1, '\\');
        spelling += '#';
        ++pos;
      } else {
        spelling.append(count, '\\');
      }
    } else {
      spelling += static_cast<char>(c);
      ++pos;
    }
    if (target &&
        (spelling.size() > expected.size() ||
         expected.substr(spelling.size() - 1, 1) !=
             std::string_view(spelling).substr(spelling.size() - 1, 1)))
      return false;
  }
  return !spelling.empty() && (!target || spelling == expected);
}
} // namespace

cap::core::Result<std::vector<std::string>>
parse_gcc_depfile(std::string_view report, std::string_view expected_object) {
  std::size_t pos = 0;
  std::string target;
  if (expected_object.empty() || expected_object.front() != '/' ||
      report.empty() || report.back() != '\n' ||
      !decode_token(report, pos, target, true, expected_object) ||
      pos == report.size() || report[pos++] != ':')
    return invalid();

  std::vector<std::string> dependencies;
  bool continuation_pending = false;
  while (pos < report.size()) {
    if (report[pos] == ' ' || report[pos] == '\t') {
      ++pos;
    } else if (report[pos] == '\\' && pos + 1 < report.size() &&
               report[pos + 1] == '\n') {
      pos += 2;
      continuation_pending = true;
    } else if (report[pos] == '\n') {
      ++pos;
      if (pos != report.size() || continuation_pending)
        return invalid();
      break;
    } else {
      std::string dependency;
      if (!decode_token(report, pos, dependency, false, {}) ||
          (pos < report.size() && report[pos] == '\\' &&
           pos + 1 < report.size() && report[pos + 1] == '\n'))
        return invalid();
      dependencies.push_back(std::move(dependency));
      continuation_pending = false;
    }
  }
  if (dependencies.empty() || continuation_pending)
    return invalid();
  return dependencies;
}
} // namespace cap::build
