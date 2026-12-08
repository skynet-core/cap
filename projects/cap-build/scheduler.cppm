// cap-build: resource-bounded action scheduler.
// Ported 2026-12-08 from the M2 reference (amp.build.scheduler on
// work/stage2-sdk-review-candidate) per goal G3 ("port/re-verify/adapt
// M2 reference (... DAG, scheduling) to ADR-0027"). The M2 interface
// and semantics are carried over unchanged; the M2 mutex/condition-
// variable worker design is re-expressed over std::atomics per ADR-0027
// (contract: CONTRACTS.md "Frozen G3 slice — resource scheduler,
// ADR-0027 adaptation"). One scheduler thread owns every admission,
// reaping and report decision (the M2 locked worker-loop logic becomes
// single-threaded code); worker threads coordinate through per-slot
// std::atomics with release/acquire pairing and yield-backoff spins
// (no condition variables).
module;

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

export module cap.build.scheduler;

import cap.build.actions;
import cap.build.plan;
import cap.core.diagnostic;
import cap.core.stop_token;

export namespace cap::build {
/// Caller-supplied positive aggregate resource capacities.
struct ScheduleLimits {
  /// std::size_t — Maximum concurrent admitted CPU weight.
  std::size_t cpu_weight;
  /// std::uint64_t — Maximum concurrent estimated memory in bytes.
  std::uint64_t memory_bytes;
  /// std::size_t — Maximum concurrent compile actions.
  std::size_t compile_jobs;
  /// std::size_t — Maximum concurrent archive actions.
  std::size_t archive_jobs;
  /// std::size_t — Maximum concurrent link actions.
  std::size_t link_jobs;
};

/// Injected executor; implementations must support concurrent calls.
class IActionExecutor {
public:
  /// Prevent copying a polymorphic executor.
  /// @param[in] other const IActionExecutor & — Source; operation is deleted.
  /// @return No value; construction is forbidden.
  IActionExecutor(const IActionExecutor &other) = delete;
  /// Prevent moving a polymorphic executor.
  /// @param[in] other IActionExecutor && — Source; operation is deleted.
  /// @return No value; construction is forbidden.
  IActionExecutor(IActionExecutor &&other) = delete;
  /// Prevent copying through the executor interface.
  /// @param[in] other const IActionExecutor & — Source; operation is deleted.
  /// @return IActionExecutor & — Never returned; assignment is forbidden.
  IActionExecutor &operator=(const IActionExecutor &other) = delete;
  /// Prevent moving through the executor interface.
  /// @param[in] other IActionExecutor && — Source; operation is deleted.
  /// @return IActionExecutor & — Never returned; assignment is forbidden.
  IActionExecutor &operator=(IActionExecutor &&other) = delete;
  /// Destroy the interface without affecting scheduler-owned resources.
  /// @return No value.
  /// @note Does not throw.
  virtual ~IActionExecutor() = default;
  /// Execute an original action and verify its declared private outputs.
  /// @param[in] action const Action & — Borrowed immutable planned action.
  /// @param[in] stop const core::StopToken & — Borrowed cooperative stop flag.
  /// @return core::Status — Success if outputs are ready, else diagnostic.
  /// @throws Any exception propagated by the concrete implementation.
  virtual core::Status execute(const Action &action,
                               const core::StopToken &stop) const = 0;

protected:
  /// Construct the interface subobject of a derived executor.
  /// @return No value; initializes the base subobject.
  /// @note Does not throw.
  IActionExecutor() = default;
};

/// Final status of one plan entry.
enum class ScheduledActionState {
  /// Executor reported success.
  succeeded,
  /// Executor reported a non-cancellation diagnostic.
  failed,
  /// External stop prevented admission, or executor reported cancellation.
  cancelled,
  /// An earlier error prevented admission.
  blocked
};

/// Owned final outcome for one original node.
struct ScheduledActionResult {
  /// ScheduledActionState — Final status.
  ScheduledActionState state;
  /// std::optional<core::Diagnostic> — Executor error, if one was returned.
  std::optional<core::Diagnostic> diagnostic;
};

/// Owned ordered results and admission high-water marks.
struct ScheduleReport {
  /// std::vector<ScheduledActionResult> — Results indexed by plan node.
  std::vector<ScheduledActionResult> actions;
  /// std::size_t — Peak admitted CPU weight.
  std::size_t peak_cpu_weight;
  /// std::uint64_t — Peak admitted estimated memory in bytes.
  std::uint64_t peak_memory_bytes;
};

/// Execute a validated immutable graph under explicit resource bounds.
///
/// ADR-0027 adaptation: one scheduler thread owns admission/reaping
/// (single-threaded decisions); worker slots coordinate through
/// std::atomics — the scheduler stores the node index and then the
/// admitted state (release); the worker executes and stores the
/// status/exception and then the finished state (release); the
/// scheduler acquires the finished state. Idle waiting yields backoff
/// (no condition variables); shutdown is the terminal slot state.
/// @param[in] plan const BuildPlan & — Unmoved borrowed validated snapshot.
/// @param[in] limits const ScheduleLimits & — Positive admission capacities.
/// @param[in] executor const IActionExecutor & — Concurrent borrowed executor.
/// @param[in] stop const core::StopToken & — External cooperative stop flag.
/// @return core::Result<ScheduleReport> — Ordered report, or invalid_input
/// for zero limits or impossible action resource requirements.
/// @throws std::bad_alloc If allocation fails; started workers are joined.
/// @throws std::length_error If a container is too large; workers are joined.
/// @throws std::system_error For caller-side thread failure.
/// @throws Any callback exception from the lowest throwing node after joins.
/// @note Unrecoverable worker synchronization failure may terminate.
core::Result<ScheduleReport> execute_plan(const BuildPlan &plan,
                                          const ScheduleLimits &limits,
                                          const IActionExecutor &executor,
                                          const core::StopToken &stop);
} // namespace cap::build

namespace cap::build {
namespace {

/// One worker's coordination slot (ADR-0027 atomics; no mutex).
///
/// Memory orderings: the scheduler writes \c node then stores \c state
/// admitted (release); the worker acquires the admitted state, reads
/// \c node, executes, writes \c status/\c exception then stores \c
/// finished (release); the scheduler acquires the finished state, reads
/// the results and reclaims the slot (state idle, release). \c state
/// values: 0 idle, 1 admitted, 2 finished, 3 shutdown (terminal).
struct WorkerSlot {
  /// Slot state atomic (0 idle, 1 admitted, 2 finished, 3 shutdown).
  std::atomic<std::size_t> state{0};
  /// Plan node index (scheduler-written before the admitted store).
  std::size_t node = 0;
  /// Executor status (worker-written before the finished store).
  core::Status status;
  /// Captured callback exception (worker-written before the finished
  /// store; null when the call returned).
  std::exception_ptr exception;
};

/// Map a validated action kind to its class-capacity slot.
/// @param[in] kind ActionKind — Kind from a validated plan.
/// @return std::size_t — Compile 0, archive 1, or link 2.
/// @note Does not throw.
std::size_t class_index(ActionKind kind) noexcept {
  if (kind == ActionKind::compile)
    return 0;
  if (kind == ActionKind::archive)
    return 1;
  return 2;
}

/// Construct a resource-validation error.
/// @return core::Result<ScheduleReport> — An invalid_input diagnostic.
/// @throws std::bad_alloc If allocation fails.
/// @throws std::length_error If the diagnostic is too large.
core::Result<ScheduleReport> invalid_limits() {
  core::Diagnostic diagnostic;
  diagnostic.code = core::ErrorCode::invalid_input;
  diagnostic.message = "invalid scheduler limits or oversized action";
  return std::unexpected(std::move(diagnostic));
}

} // namespace

core::Result<ScheduleReport> execute_plan(const BuildPlan &plan,
                                          const ScheduleLimits &limits,
                                          const IActionExecutor &executor,
                                          const core::StopToken &stop) {
  const auto nodes = plan.nodes();
  const std::array<std::size_t, 3> capacities{
      limits.compile_jobs, limits.archive_jobs, limits.link_jobs};
  if (limits.cpu_weight == 0 || limits.memory_bytes == 0 ||
      limits.compile_jobs == 0 || limits.archive_jobs == 0 ||
      limits.link_jobs == 0)
    return invalid_limits();
  for (const auto &node : nodes)
    if (node.resources.cpu_weight > limits.cpu_weight ||
        node.resources.estimated_peak_memory_bytes > limits.memory_bytes)
      return invalid_limits();

  ScheduleReport report{{}, 0, 0};
  report.actions.resize(nodes.size(), {ScheduledActionState::blocked, {}});
  std::vector<std::vector<std::size_t>> successors(nodes.size());
  std::vector<std::size_t> pending(nodes.size());
  std::vector<std::size_t> ready;
  ready.reserve(nodes.size());
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    pending[i] = nodes[i].predecessors.size();
    if (pending[i] == 0)
      ready.push_back(i);
    for (const auto predecessor : nodes[i].predecessors)
      successors[predecessor].push_back(i);
  }
  if (stop.is_stop_requested()) {
    for (auto &result : report.actions)
      result.state = ScheduledActionState::cancelled;
    return report;
  }
  if (nodes.empty())
    return report;

  const std::size_t worker_count =
      std::min(limits.cpu_weight, nodes.size());
  std::vector<WorkerSlot> slots(worker_count);

  // Scheduler-thread state: admission decisions, reaping and the report
  // are single-threaded (the M2 locked worker-loop logic).
  std::array<std::size_t, 3> admitted{};
  std::size_t cpu = 0;
  std::uint64_t memory = 0;
  std::size_t cursor = 0;
  std::size_t completed = 0;
  bool halted = false;
  bool cancelled = false;
  std::exception_ptr exception;
  std::size_t exception_index = nodes.size();
  std::vector<bool> started(nodes.size(), false);
  std::vector<bool> slot_busy(worker_count, false);

  /// Admit the head ready action when it fits the budgets and an idle
  /// slot exists (M2 head-of-line semantics).
  /// @return bool — True when an action was admitted.
  auto admit = [&]() -> bool {
    if (cursor >= ready.size())
      return false;
    std::size_t slot_id = worker_count;
    for (std::size_t id = 0; id < worker_count; ++id)
      if (!slot_busy[id]) {
        slot_id = id;
        break;
      }
    if (slot_id == worker_count)
      return false;
    const std::size_t index = ready[cursor];
    const auto &node = nodes[index];
    const auto kind = class_index(node.action.kind);
    if (node.resources.cpu_weight > limits.cpu_weight - cpu ||
        node.resources.estimated_peak_memory_bytes >
            limits.memory_bytes - memory ||
        admitted[kind] == capacities[kind])
      return false;
    ++cursor;
    ++admitted[kind];
    cpu += node.resources.cpu_weight;
    memory += node.resources.estimated_peak_memory_bytes;
    report.peak_cpu_weight = std::max(report.peak_cpu_weight, cpu);
    report.peak_memory_bytes = std::max(report.peak_memory_bytes, memory);
    started[index] = true;
    // Release ordering: the worker acquires the admitted state and
    // thereby sees the node index.
    slots[slot_id].node = index;
    slots[slot_id].state.store(1, std::memory_order_release);
    slot_busy[slot_id] = true;
    return true;
  };

  /// Reap every finished slot (release its resources, publish its
  /// outcome, reclaim the slot).
  /// @return bool — True when at least one slot was reaped.
  auto reap = [&]() -> bool {
    bool reaped = false;
    for (std::size_t id = 0; id < worker_count; ++id) {
      if (!slot_busy[id])
        continue;
      // Acquire ordering: the finished state synchronizes with the
      // worker's status/exception/node writes.
      if (slots[id].state.load(std::memory_order_acquire) != 2)
        continue;
      const std::size_t index = slots[id].node;
      const auto kind = class_index(nodes[index].action.kind);
      --admitted[kind];
      cpu -= nodes[index].resources.cpu_weight;
      memory -= nodes[index].resources.estimated_peak_memory_bytes;
      slot_busy[id] = false;
      if (slots[id].exception) {
        if (index < exception_index) {
          exception_index = index;
          exception = slots[id].exception;
        }
        halted = true;
      } else if (slots[id].status) {
        report.actions[index].state = ScheduledActionState::succeeded;
        for (const auto next : successors[index])
          if (--pending[next] == 0)
            ready.push_back(next);
        ++completed;
      } else {
        if (!halted && stop.is_stop_requested())
          cancelled = true;
        report.actions[index].state =
            slots[id].status.error().code ==
                    core::ErrorCode::cancellation
                ? ScheduledActionState::cancelled
                : ScheduledActionState::failed;
        report.actions[index].diagnostic =
            std::move(slots[id].status.error());
        halted = true;
      }
      // Reclaim (release): a waiting worker only acts on states 1/3.
      slots[id].state.store(0, std::memory_order_release);
      reaped = true;
    }
    return reaped;
  };

  /// Any slot still executing?
  /// @return bool — True while a worker is mid-action.
  const auto any_busy = [&]() {
    return std::find(slot_busy.begin(), slot_busy.end(), true) !=
           slot_busy.end();
  };

  // Worker threads: wait for admission, execute, publish the outcome.
  const auto worker = [&](std::size_t id) {
    WorkerSlot &slot = slots[id];
    for (;;) {
      std::size_t seen = 0;
      for (;;) {
        seen = slot.state.load(std::memory_order_acquire);
        if (seen == 1 || seen == 3)
          break;
        std::this_thread::yield(); // backoff spin (ADR-0027: no CVs).
      }
      if (seen == 3)
        return; // shutdown marker (terminal).
      // Acquired the admitted state: the node index is visible.
      const std::size_t index = slot.node;
      try {
        slot.status = executor.execute(nodes[index].action, stop);
        slot.exception = nullptr;
      } catch (...) {
        slot.status = {};
        slot.exception = std::current_exception();
      }
      // Release ordering: the scheduler acquires the finished state and
      // sees the status/exception.
      slot.state.store(2, std::memory_order_release);
    }
  };

  std::vector<std::jthread> workers;
  workers.reserve(worker_count);
  try {
    for (std::size_t i = 0; i < worker_count; ++i)
      workers.emplace_back(worker, i);
  } catch (...) {
    // Launch failure: signal shutdown to every started worker, join,
    // and rethrow (the M2 semantics).
    for (auto &slot : slots)
      slot.state.store(3, std::memory_order_release);
    for (auto &thread : workers)
      if (thread.joinable())
        thread.join();
    throw;
  }

  // Scheduler loop: admit, reap, spin until completion or halt.
  while (completed < nodes.size() && !halted) {
    if (stop.is_stop_requested()) {
      cancelled = true;
      halted = true;
    }
    if (!halted)
      while (admit()) {
      }
    const bool reaped = reap();
    if (completed < nodes.size() && !halted && !reaped)
      std::this_thread::yield(); // backoff spin (ADR-0027: no CVs).
  }
  if (halted) {
    // Fail-fast: no further admissions; drain the in-flight actions.
    while (any_busy())
      reap();
  }

  // Shutdown markers (terminal): waiting workers return; every slot is
  // idle here (the drain above reaped all in-flight actions).
  for (auto &slot : slots)
    slot.state.store(3, std::memory_order_release);
  for (auto &thread : workers)
    thread.join();

  if (exception)
    std::rethrow_exception(exception);
  if (cancelled)
    for (std::size_t i = 0; i < nodes.size(); ++i)
      if (!started[i])
        report.actions[i].state = ScheduledActionState::cancelled;
  return report;
}
} // namespace cap::build
