// cap-build scheduler benchmark (G3 exit: "scheduler benchmarks
// recorded"). A synthetic action graph runs through the ADR-0027
// scheduler with a sleeping fake executor (fixed simulated work per
// action); the report pairs median wall time with the ideal
// (work / parallelism) bound: efficiency = ideal / wall quantifies the
// admission overhead, and throughput reports scheduled actions per
// second. House bench pattern: warmup + samples + median (core_bench).
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

import cap.build.actions;
import cap.build.plan;
import cap.build.scheduler;
import cap.core.diagnostic;
import cap.core.stop_token;

namespace {
using Clock = std::chrono::steady_clock;
constexpr int warmups = 1;
constexpr int samples = 5;

/// Fake executor: sleeps a fixed simulated work duration per action.
class SleepingExecutor final : public cap::build::IActionExecutor {
public:
  /// Simulated per-action work.
  std::chrono::milliseconds work{0};

  /// Sleeps the simulated work, then succeeds.
  /// @param[in] action const cap::build::Action& — Planned action.
  /// @param[in] stop const cap::core::StopToken& — Cooperative stop.
  /// @return cap::core::Status — Success.
  cap::core::Status execute(const cap::build::Action &action,
                            const cap::core::StopToken &stop) const override {
    (void)action;
    (void)stop;
    std::this_thread::sleep_for(work);
    return {};
  }
};

/// Builds one synthetic compile action (valid identities; no IO).
/// @param[in] id std::size_t — Distinct identity.
/// @return cap::build::PlanNode A one-CPU-unit compile node.
cap::build::PlanNode make_node(std::size_t id) {
  cap::build::PlanNode node;
  node.action.kind = cap::build::ActionKind::compile;
  node.action.directory = "/bench";
  node.action.arguments = {"/bench/cxx", "-c", "/bench/src" +
                                               std::to_string(id) + ".cpp",
                           "-o", "/bench/out" + std::to_string(id) + ".o"};
  node.action.inputs = {"/bench/src" + std::to_string(id) + ".cpp"};
  node.action.outputs = {"/bench/out" + std::to_string(id) + ".o"};
  node.resources = cap::build::ActionResources{1, 64ULL << 20};
  return node;
}

/// Runs one benchmark scenario and prints the median report.
/// @param[in] name const std::string& — Scenario label.
/// @param[in] nodes std::vector<cap::build::PlanNode> — Synthetic graph.
/// @param[in] limits const cap::build::ScheduleLimits & — Capacities.
/// @param[in] work const std::chrono::milliseconds& — Simulated work.
/// @return void — Prints median wall, ideal bound, efficiency, rate.
void run_scenario(const std::string &name,
                  const std::vector<cap::build::PlanNode> &nodes,
                  const cap::build::ScheduleLimits &limits,
                  const std::chrono::milliseconds &work) {
  auto plan = cap::build::BuildPlan::create(nodes);
  if (!plan) {
    std::cerr << name << ": plan rejected\n";
    std::exit(1);
  }
  SleepingExecutor executor;
  executor.work = work;
  const cap::core::StopToken stop;
  for (int i = 0; i < warmups; ++i) {
    auto result = cap::build::execute_plan(*plan, limits, executor, stop);
    if (!result) {
      std::cerr << name << ": schedule rejected\n";
      std::exit(1);
    }
  }
  std::vector<double> walls;
  cap::build::ScheduleReport last;
  for (int i = 0; i < samples; ++i) {
    const auto start = Clock::now();
    auto result = cap::build::execute_plan(*plan, limits, executor, stop);
    if (!result) {
      std::cerr << name << ": schedule rejected\n";
      std::exit(1);
    }
    last = std::move(*result);
    walls.push_back(std::chrono::duration<double, std::milli>(Clock::now() -
                                                              start)
                        .count());
  }
  std::sort(walls.begin(), walls.end());
  const double median = walls[walls.size() / 2];
  // Ideal bound: simulated work / admission parallelism.
  const double parallelism =
      std::min<double>(static_cast<double>(limits.cpu_weight),
                       static_cast<double>(nodes.size()));
  const double ideal =
      work.count() * static_cast<double>(nodes.size()) / parallelism;
  const double efficiency = ideal / median;
  const double rate = nodes.size() / (median / 1000.0); // actions per second
  std::cout << name << ": nodes=" << nodes.size()
            << " workers<=" << limits.cpu_weight
            << " work=" << work.count() << "ms"
            << " median_ms=" << median << " ideal_ms=" << ideal
            << " efficiency=" << efficiency << " rate_per_s=" << rate
            << " peak_cpu=" << last.peak_cpu_weight << "\n";
}
} // namespace

int main() {
  // Scenario 1: serial admission (one worker) — overhead bound.
  {
    std::vector<cap::build::PlanNode> nodes;
    for (std::size_t i = 0; i < 16; ++i)
      nodes.push_back(make_node(i));
    run_scenario("serial-16x2ms", nodes,
                 cap::build::ScheduleLimits{1, 1ULL << 30, 1, 1, 1},
                 std::chrono::milliseconds(2));
  }
  // Scenario 2: parallel admission (four workers) — efficiency.
  {
    std::vector<cap::build::PlanNode> nodes;
    for (std::size_t i = 0; i < 16; ++i)
      nodes.push_back(make_node(i));
    run_scenario("parallel-16x2ms-cpu4", nodes,
                 cap::build::ScheduleLimits{4, 1ULL << 30, 4, 2, 2},
                 std::chrono::milliseconds(2));
  }
  // Scenario 3: throughput (eight workers, 64 short actions).
  {
    std::vector<cap::build::PlanNode> nodes;
    for (std::size_t i = 0; i < 64; ++i)
      nodes.push_back(make_node(i));
    run_scenario("throughput-64x1ms-cpu8", nodes,
                 cap::build::ScheduleLimits{8, 1ULL << 30, 8, 4, 4},
                 std::chrono::milliseconds(1));
  }
  // Scenario 4: the v1.4 mandatory 10k-node scale check (QUALITY.md
  // "v1.4 additional mandatory verification"): admission overhead must
  // stay bounded at graph sizes far beyond a real workspace.
  {
    std::vector<cap::build::PlanNode> nodes;
    for (std::size_t i = 0; i < 10000; ++i)
      nodes.push_back(make_node(i));
    run_scenario("scale-10000x1ms-cpu8", nodes,
                 cap::build::ScheduleLimits{8, 1ULL << 30, 8, 4, 4},
                 std::chrono::milliseconds(1));
  }
  return 0;
}
