// cap-build: validated immutable build plan graph.
// Ported 2026-12-08 from the M2 reference (amp.build.plan on
// work/stage2-sdk-review-candidate) per goal G3 ("port/re-verify/adapt
// M2 reference ... DAG ... to ADR-0027"); behavior unchanged, contract
// in CONTRACTS.md "Frozen G3 slice — build plan graph". Pure
// synchronous validation — no IO, no process, no synchronization.
module;

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module cap.build.plan;

import cap.build.actions;
import cap.core.diagnostic;

export namespace cap::build {
/// Positive scheduler hints; neither value enforces admission.
struct ActionResources {
  /// std::size_t — Relative CPU demand, strictly positive.
  std::size_t cpu_weight;
  /// std::uint64_t — Estimated peak memory in bytes, strictly positive.
  std::uint64_t estimated_peak_memory_bytes;
};

/// Owned action, direct predecessor indices and resource hints.
struct PlanNode {
  /// Action — Sole owned execution projection.
  Action action;
  /// std::vector<std::size_t> — Direct predecessor indices in caller order.
  std::vector<std::size_t> predecessors;
  /// ActionResources — Positive hints for future admission.
  ActionResources resources;
};

/// Validated immutable snapshot; indices refer to the original node order.
class BuildPlan {
public:
  /// Validate and own the supplied graph without IO.
  /// @param[in] nodes std::vector<PlanNode> — Nodes moved into the snapshot.
  /// @return cap::core::Result<BuildPlan> — Plan or invalid_input diagnostic.
  /// @throws std::bad_alloc If an allocation fails.
  /// @throws std::length_error If a container exceeds its maximum size.
  static cap::core::Result<BuildPlan> create(std::vector<PlanNode> nodes);

  /// Borrow the nodes until this plan is destroyed, moved or assigned.
  /// @return std::span<const PlanNode> — Immutable nodes in original order.
  /// @note Does not throw.
  std::span<const PlanNode> nodes() const & noexcept { return nodes_; }

  /// Prevent borrowing from a temporary plan.
  /// @return std::span<const PlanNode> — Never returned; overload is deleted.
  std::span<const PlanNode> nodes() const && = delete;

private:
  /// Store already validated nodes.
  /// @param[in] nodes std::vector<PlanNode> — Nodes transferred to the plan.
  /// @return No value; constructs the snapshot.
  /// @note Does not throw.
  explicit BuildPlan(std::vector<PlanNode> nodes) noexcept
      : nodes_(std::move(nodes)) {}
  /// std::vector<PlanNode> — Validated snapshot in caller order.
  std::vector<PlanNode> nodes_;
};
} // namespace cap::build

namespace cap::build {
namespace {
/// Check a borrowed absolute path without touching the filesystem.
/// @param[in] path std::string_view — Path spelling.
/// @return bool — Whether the path is absolute and NUL-free.
/// @note Does not throw.
bool absolute(std::string_view path) noexcept {
  return !path.empty() && path.front() == '/' &&
         path.find('\0') == std::string_view::npos;
}

/// Check an output is a normalized absolute file identity.
/// @param[in] path std::string_view — Path spelling.
/// @return bool — Whether all components are nonempty and neither dot form.
/// @note Does not throw.
bool output_path(std::string_view path) noexcept {
  if (!absolute(path) || path.size() == 1 || path.back() == '/')
    return false;
  std::size_t start = 1;
  while (start < path.size()) {
    const auto end = path.find('/', start);
    const auto part = path.substr(start, end - start);
    if (part.empty() || part == "." || part == "..")
      return false;
    if (end == std::string_view::npos)
      break;
    start = end + 1;
  }
  return true;
}

/// Create a deterministic validation failure.
/// @param[in] message const char * — Static diagnostic description.
/// @param[in] index std::size_t — Index of the node that failed validation.
/// @return cap::core::Result<BuildPlan> — An invalid_input diagnostic.
/// @throws std::bad_alloc If allocation fails.
/// @throws std::length_error If the message is too large.
cap::core::Result<BuildPlan> invalid(const char *message, std::size_t index) {
  cap::core::Diagnostic error;
  error.code = cap::core::ErrorCode::invalid_input;
  error.message = "node " + std::to_string(index) + ": " + message;
  return std::unexpected(std::move(error));
}
} // namespace

cap::core::Result<BuildPlan> BuildPlan::create(std::vector<PlanNode> nodes) {
  using Producer = std::pair<std::string_view, std::size_t>;
  std::vector<Producer> producers;
  producers.reserve(nodes.size());
  std::size_t invalid_index = nodes.size();
  const char *invalid_message = nullptr;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    const auto &node = nodes[i];
    const auto &action = node.action;
    if ((action.kind != ActionKind::compile &&
         action.kind != ActionKind::archive &&
         action.kind != ActionKind::link) ||
        !absolute(action.directory) || action.arguments.empty() ||
        !absolute(action.arguments.front()) || action.inputs.empty() ||
        action.outputs.empty() ||
        (action.kind != ActionKind::compile && action.outputs.size() != 1) ||
        node.resources.cpu_weight == 0 ||
        node.resources.estimated_peak_memory_bytes == 0) {
      invalid_index = i;
      invalid_message = "invalid action shape or resources";
      break;
    }
    for (const auto &arg : action.arguments)
      if (arg.empty() || arg.find('\0') != std::string::npos) {
        invalid_index = i;
        invalid_message = "invalid action argument";
        break;
      }
    if (invalid_message != nullptr)
      break;
    for (const auto &input : action.inputs)
      if (!absolute(input)) {
        invalid_index = i;
        invalid_message = "invalid action input";
        break;
      }
    if (invalid_message != nullptr)
      break;
    for (const auto &output : action.outputs)
      if (!output_path(output)) {
        invalid_index = i;
        invalid_message = "invalid or duplicate action output";
        break;
      } else {
        producers.emplace_back(output, i);
      }
    if (invalid_message != nullptr)
      break;
  }
  if (!std::ranges::is_sorted(producers))
    std::ranges::sort(producers);
  std::size_t duplicate_index = nodes.size();
  for (std::size_t i = 1; i < producers.size(); ++i)
    if (producers[i - 1].first == producers[i].first)
      duplicate_index = std::min(duplicate_index, producers[i].second);
  if (duplicate_index <= invalid_index && duplicate_index != nodes.size())
    return invalid("invalid or duplicate action output", duplicate_index);
  if (invalid_message != nullptr)
    return invalid(invalid_message, invalid_index);

  std::vector<std::size_t> seen(nodes.size(), nodes.size());
  bool ordered = true;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    for (const auto predecessor : nodes[i].predecessors) {
      if (predecessor >= nodes.size() || predecessor == i ||
          seen[predecessor] == i)
        return invalid("invalid or duplicate predecessor", i);
      seen[predecessor] = i;
      if (predecessor > i)
        ordered = false;
    }
    if (nodes[i].action.outputs.size() == 1 &&
        nodes[i].predecessors.size() == nodes.size() - 1) {
      for (const auto &input : nodes[i].action.inputs)
        if (input == nodes[i].action.outputs.front())
          return invalid("generated input lacks a distinct direct producer", i);
    } else {
      for (const auto &input : nodes[i].action.inputs) {
        const auto producer = std::ranges::lower_bound(
            producers, std::string_view(input), {}, &Producer::first);
        if (producer != producers.end() && producer->first == input &&
            (producer->second == i || seen[producer->second] != i))
          return invalid("generated input lacks a distinct direct producer", i);
      }
    }
  }
  if (ordered)
    return BuildPlan(std::move(nodes));

  std::vector<std::vector<std::size_t>> successors(nodes.size());
  std::vector<std::size_t> indegree(nodes.size());
  for (std::size_t i = 0; i < nodes.size(); ++i)
    for (const auto predecessor : nodes[i].predecessors) {
      successors[predecessor].push_back(i);
      ++indegree[i];
    }
  std::vector<std::size_t> ready;
  for (std::size_t i = 0; i < nodes.size(); ++i)
    if (indegree[i] == 0)
      ready.push_back(i);
  for (std::size_t cursor = 0; cursor < ready.size(); ++cursor)
    for (const auto next : successors[ready[cursor]])
      if (--indegree[next] == 0)
        ready.push_back(next);
  if (ready.size() != nodes.size())
    for (std::size_t i = 0; i < indegree.size(); ++i)
      if (indegree[i] != 0)
        return invalid("action graph contains a cycle", i);
  return BuildPlan(std::move(nodes));
}
} // namespace cap::build
