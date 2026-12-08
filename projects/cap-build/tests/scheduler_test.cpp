// cap-build scheduler test. Ported 2026-12-08 from the M2 reference
// scheduler_test.cpp (scenarios verbatim: validation, overlap, FIFO
// head-of-line, per-class quotas, failure/exception halts, stop,
// dependency release); the fake executors' gate synchronization is
// test-only (the ADR-0027 scan excludes tests by path) — see cap-build
// CONTRACTS.md "Frozen G3 slice — resource scheduler, ADR-0027
// adaptation".
#include <array>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

import cap.build.actions;
import cap.build.plan;
import cap.build.scheduler;
import cap.core.diagnostic;
import cap.core.stop_token;

using namespace cap::build;

/// Build an independent valid synthetic node.
/// @param[in] id std::size_t — Distinct output identity.
/// @return PlanNode — Node with one CPU unit and ten estimated bytes.
/// @throws std::bad_alloc If allocation fails.
/// @throws std::length_error If a container exceeds its maximum size.
PlanNode make_node(std::size_t id) {
  return {{ActionKind::compile,
           "/w",
           {"/cc", std::to_string(id)},
           {"/source"},
           {"/out/" + std::to_string(id)}},
          {},
          {1, 10}};
}

/// Test executor with explicit admission and release synchronization.
class GatedExecutor final : public IActionExecutor {
public:
  /// Wait until at least the requested number of calls have entered.
  /// @param[in] count std::size_t — Required number of entered calls.
  /// @return bool — False when the deadline expires.
  /// @throws std::system_error If synchronization fails.
  bool wait_for(std::size_t count) const {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(10),
                             [&] { return entered_ >= count; });
  }
  /// Release every entered and future call.
  /// @return void — Wakes waiting executor calls.
  /// @throws std::system_error If synchronization fails.
  void release() {
    std::lock_guard lock(mutex_);
    released_ = true;
    changed_.notify_all();
  }
  /// Execute after the test releases the gate.
  /// @param[in] action const Action & — Borrowed action to record.
  /// @param[in] stop const cap::core::StopToken & — Borrowed stop token.
  /// @return cap::core::Status — Success or cancellation when stopped.
  /// @throws std::system_error If synchronization fails.
  /// @throws std::bad_alloc If allocation fails.
  cap::core::Status execute(const Action &action,
                            const cap::core::StopToken &stop) const override {
    std::unique_lock lock(mutex_);
    seen_.push_back(action.arguments[1]);
    ++entered_;
    changed_.notify_all();
    if (!changed_.wait_for(lock, std::chrono::seconds(10),
                           [&] { return released_; }))
      throw std::runtime_error("gate deadline");
    if (stop.is_stop_requested()) {
      cap::core::Diagnostic error;
      error.code = cap::core::ErrorCode::cancellation;
      return std::unexpected(error);
    }
    return {};
  }
  /// Number of calls observed so far.
  /// @return std::size_t — Count under the gate mutex.
  /// @throws std::system_error If synchronization fails.
  std::size_t count() const {
    std::lock_guard lock(mutex_);
    return entered_;
  }

private:
  /// std::mutex — Protects the gate state.
  mutable std::mutex mutex_;
  /// std::condition_variable — Coordinates entry and release.
  mutable std::condition_variable changed_;
  /// std::size_t — Number of calls that entered.
  mutable std::size_t entered_ = 0;
  /// std::vector<std::string> — Recorded action IDs.
  mutable std::vector<std::string> seen_;
  /// bool — Whether all calls may complete.
  bool released_ = false;
};

/// Immediate executor optionally reporting a failure or throwing.
class ImmediateExecutor final : public IActionExecutor {
public:
  /// int — 0 succeeds, 1 returns failure, 2 throws.
  int mode = 0;
  /// Execute the injected test behavior.
  /// @param[in] action const Action & — Unmodified borrowed action.
  /// @param[in] stop const cap::core::StopToken & — Borrowed stop token.
  /// @return cap::core::Status — Success or injected diagnostic.
  /// @throws std::runtime_error For mode 2.
  cap::core::Status execute(const Action &action,
                            const cap::core::StopToken &stop) const override {
    (void)action;
    (void)stop;
    if (mode == 2)
      throw std::runtime_error("injected");
    if (mode == 1) {
      cap::core::Diagnostic error;
      error.code = cap::core::ErrorCode::internal;
      return std::unexpected(error);
    }
    return {};
  }
};

static_assert(std::is_default_constructible_v<ImmediateExecutor>);
static_assert(!std::is_copy_constructible_v<ImmediateExecutor>);
static_assert(!std::is_move_constructible_v<ImmediateExecutor>);
static_assert(!std::is_copy_assignable_v<ImmediateExecutor>);
static_assert(!std::is_move_assignable_v<ImmediateExecutor>);
static_assert(!std::is_copy_assignable_v<IActionExecutor>);
static_assert(!std::is_move_assignable_v<IActionExecutor>);

/// Per-action gates with synchronized entry history and injected failures.
class OrderedExecutor final : public IActionExecutor {
public:
  /// bool — Throw instead of returning an error for nodes zero and one.
  bool throws = false;
  /// bool — Return errors from nodes zero and one.
  bool fails = false;

  /// Wait until a specified action has entered.
  /// @param[in] id std::size_t — Action index between zero and two.
  /// @return bool — True on entry, false on deadline.
  /// @throws std::system_error If synchronization fails.
  bool wait(std::size_t id) const {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(10),
                             [&] { return entered_[id]; });
  }
  /// Release one action.
  /// @param[in] id std::size_t — Action index between zero and two.
  /// @return void — Wakes the corresponding callback.
  /// @throws std::system_error If synchronization fails.
  void release(std::size_t id) {
    std::lock_guard lock(mutex_);
    released_[id] = true;
    changed_.notify_all();
  }
  /// Obtain a snapshot of callback entry order.
  /// @return std::vector<std::size_t> — Owned observed action indices.
  /// @throws std::bad_alloc If allocation fails.
  /// @throws std::system_error If synchronization fails.
  std::vector<std::size_t> history() const {
    std::lock_guard lock(mutex_);
    return history_;
  }
  /// Record entry and wait for the action's release.
  /// @param[in] action const Action & — Synthetic action with numeric ID.
  /// @param[in] stop const cap::core::StopToken & — Unused test token.
  /// @return cap::core::Status — Success or injected failure.
  /// @throws std::runtime_error On timeout or injected exception.
  /// @throws std::bad_alloc If allocation fails.
  /// @throws std::system_error If synchronization fails.
  /// @throws std::invalid_argument If the action ID is not numeric.
  /// @throws std::out_of_range If the action ID is too large.
  cap::core::Status execute(const Action &action,
                            const cap::core::StopToken &stop) const override {
    (void)stop;
    const auto id = std::stoul(action.arguments[1]);
    std::unique_lock lock(mutex_);
    entered_[id] = true;
    history_.push_back(id);
    changed_.notify_all();
    if (!changed_.wait_for(lock, std::chrono::seconds(10),
                           [&] { return released_[id]; }))
      throw std::runtime_error("gate deadline");
    if (id < 2 && throws)
      throw std::runtime_error(std::to_string(id));
    if (id < 2 && fails) {
      cap::core::Diagnostic error;
      error.code = cap::core::ErrorCode::internal;
      return std::unexpected(error);
    }
    return {};
  }

private:
  /// std::mutex — Guards gate state and history.
  mutable std::mutex mutex_;
  /// std::condition_variable — Signals entry and releases.
  mutable std::condition_variable changed_;
  /// std::array<bool, 3> — Whether each callback entered.
  mutable std::array<bool, 3> entered_{};
  /// std::array<bool, 3> — Whether each callback may return.
  std::array<bool, 3> released_{};
  /// std::vector<std::size_t> — Entry sequence.
  mutable std::vector<std::size_t> history_;
};

/// Test validation, real overlap, stop, errors and dependency release.
/// @return int — Zero if all assertions pass.
/// @throws std::exception For unexpected setup or executor errors.
int main() {
  auto empty = BuildPlan::create({});
  auto plan = BuildPlan::create({make_node(0), make_node(1), make_node(2)});
  assert(empty && plan);
  ScheduleLimits limits{2, 20, 2, 1, 1};
  cap::core::StopToken stop;
  ImmediateExecutor instant;
  auto empty_result = execute_plan(*empty, limits, instant, stop);
  assert(empty_result && empty_result->actions.empty());
  assert(!execute_plan(*plan, {0, 20, 2, 1, 1}, instant, stop));
  assert(!execute_plan(*plan, {2, 9, 2, 1, 1}, instant, stop));
  assert(!execute_plan(*plan, {2, 0, 2, 1, 1}, instant, stop));
  assert(!execute_plan(*plan, {2, 20, 0, 1, 1}, instant, stop));
  assert(!execute_plan(*plan, {2, 20, 2, 0, 1}, instant, stop));
  assert(!execute_plan(*plan, {2, 20, 2, 1, 0}, instant, stop));

  GatedExecutor gate;
  std::optional<cap::core::Result<ScheduleReport>> result;
  /// Invoke the scheduler in the test-owned thread.
  /// @return void — Stores the synchronous scheduler result.
  /// @throws Any exception from execute_plan terminates the test.
  std::jthread runner(
      [&] { result = execute_plan(*plan, limits, gate, stop); });
  assert(gate.wait_for(2));
  assert(gate.count() == 2);
  gate.release();
  runner.join();
  assert(result && *result);
  assert((*result)->peak_cpu_weight == 2 && (*result)->peak_memory_bytes == 20);
  for (const auto &entry : (*result)->actions)
    assert(entry.state == ScheduledActionState::succeeded);

  auto heavy = make_node(1);
  heavy.resources.cpu_weight = 2;
  auto fifo_plan = BuildPlan::create({make_node(0), heavy, make_node(2)});
  assert(fifo_plan);
  GatedExecutor fifo_gate;
  std::optional<cap::core::Result<ScheduleReport>> fifo_result;
  /// Exercise the resource-blocked FIFO head.
  /// @return void — Stores the resulting report.
  /// @throws Any exception from execute_plan terminates the test.
  std::jthread fifo_runner(
      [&] { fifo_result = execute_plan(*fifo_plan, limits, fifo_gate, stop); });
  assert(fifo_gate.wait_for(1));
  assert(fifo_gate.count() == 1);
  fifo_gate.release();
  fifo_runner.join();
  assert(fifo_result && *fifo_result);

  OrderedExecutor fifo_order;
  std::optional<cap::core::Result<ScheduleReport>> ordered_result;
  /// Run the FIFO scenario against per-action gates.
  /// @return void — Stores the final report.
  /// @throws Any scheduler exception terminates the test.
  std::jthread ordered_runner([&] {
    ordered_result = execute_plan(*fifo_plan, limits, fifo_order, stop);
  });
  assert(fifo_order.wait(0));
  fifo_order.release(0);
  assert(fifo_order.wait(1));
  fifo_order.release(1);
  assert(fifo_order.wait(2));
  fifo_order.release(2);
  ordered_runner.join();
  assert(ordered_result && *ordered_result);
  assert((fifo_order.history() == std::vector<std::size_t>{0, 1, 2}));

  for (const auto kind :
       {ActionKind::compile, ActionKind::archive, ActionKind::link}) {
    auto left = make_node(0);
    auto right = make_node(1);
    left.action.kind = right.action.kind = kind;
    auto same_class = BuildPlan::create({left, right});
    assert(same_class);
    GatedExecutor class_gate;
    std::optional<cap::core::Result<ScheduleReport>> class_result;
    /// Run two same-class actions with a quota of one.
    /// @return void — Stores the final report.
    /// @throws Any scheduler exception terminates the test.
    std::jthread class_runner([&] {
      class_result =
          execute_plan(*same_class, {2, 20, 1, 1, 1}, class_gate, stop);
    });
    assert(class_gate.wait_for(1));
    class_gate.release();
    class_runner.join();
    assert(class_result && *class_result);
    assert((*class_result)->peak_cpu_weight == 1);
  }

  for (const bool throwing : {false, true}) {
    OrderedExecutor failures;
    failures.throws = throwing;
    failures.fails = !throwing;
    std::optional<cap::core::Result<ScheduleReport>> failure_result;
    std::exception_ptr failure_exception;
    /// Run two simultaneous failing callbacks and retain any exception.
    /// @return void — Stores the report or the propagated exception.
    /// @note Does not throw.
    std::jthread failure_runner([&] {
      try {
        failure_result = execute_plan(*plan, limits, failures, stop);
      } catch (...) {
        failure_exception = std::current_exception();
      }
    });
    assert(failures.wait(0) && failures.wait(1));
    failures.release(1);
    failures.release(0);
    failure_runner.join();
    assert(failures.history().size() == 2);
    if (throwing) {
      assert(failure_exception);
      try {
        std::rethrow_exception(failure_exception);
      } catch (const std::runtime_error &error) {
        assert(std::string(error.what()) == "0");
      }
    } else {
      assert(failure_result && *failure_result);
      assert((*failure_result)->actions[0].state ==
             ScheduledActionState::failed);
      assert((*failure_result)->actions[1].state ==
             ScheduledActionState::failed);
      assert((*failure_result)->actions[2].state ==
             ScheduledActionState::blocked);
    }
  }

  for (const auto narrow :
       {ScheduleLimits{2, 10, 2, 1, 1}, ScheduleLimits{2, 20, 1, 1, 1}}) {
    GatedExecutor narrow_gate;
    std::optional<cap::core::Result<ScheduleReport>> narrow_result;
    /// Exercise one restrictive resource configuration.
    /// @return void — Stores the scheduler result.
    /// @throws Any exception from execute_plan terminates the test.
    std::jthread narrow_runner([&] {
      narrow_result = execute_plan(*plan, narrow, narrow_gate, stop);
    });
    assert(narrow_gate.wait_for(1));
    assert(narrow_gate.count() == 1);
    narrow_gate.release();
    narrow_runner.join();
    assert(narrow_result && *narrow_result);
    assert((*narrow_result)->peak_cpu_weight == 1);
  }

  cap::core::StopToken during;
  GatedExecutor cancel_gate;
  std::optional<cap::core::Result<ScheduleReport>> during_result;
  /// Execute a graph while the test requests cancellation.
  /// @return void — Stores the resulting report.
  /// @throws Any exception from execute_plan terminates the test.
  std::jthread cancel_runner([&] {
    during_result = execute_plan(*plan, limits, cancel_gate, during);
  });
  assert(cancel_gate.wait_for(2));
  during.request_stop();
  cancel_gate.release();
  cancel_runner.join();
  assert(during_result && *during_result);
  for (const auto &entry : (*during_result)->actions)
    assert(entry.state == ScheduledActionState::cancelled);

  cap::core::StopToken stopped;
  stopped.request_stop();
  auto cancelled = execute_plan(*plan, limits, instant, stopped);
  assert(cancelled);
  for (const auto &entry : cancelled->actions)
    assert(entry.state == ScheduledActionState::cancelled);

  auto first = make_node(0);
  auto second = make_node(1);
  second.predecessors = {0};
  auto dependent = BuildPlan::create({first, second});
  assert(dependent);
  auto third = make_node(2);
  third.predecessors = {0};
  auto fourth = make_node(3);
  fourth.predecessors = {1, 2};
  auto diamond = BuildPlan::create({first, second, third, fourth});
  assert(diamond);
  auto finished = execute_plan(*diamond, limits, instant, stop);
  assert(finished);
  for (const auto &entry : finished->actions)
    assert(entry.state == ScheduledActionState::succeeded);
  instant.mode = 1;
  auto failed = execute_plan(*dependent, limits, instant, stop);
  assert(failed && failed->actions[0].state == ScheduledActionState::failed);
  assert(failed->actions[1].state == ScheduledActionState::blocked);
  instant.mode = 2;
  bool caught = false;
  try {
    auto unexpected_result = execute_plan(*dependent, limits, instant, stop);
    assert(!unexpected_result);
  } catch (const std::runtime_error &) {
    caught = true;
  }
  assert(caught);
}
