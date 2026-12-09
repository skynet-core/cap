// cap-build plan validation test. The M2 suite covered BuildPlan only
// through the scheduler test; this dedicated suite pins the documented
// validation classes (cap-build CONTRACTS.md "Frozen G3 slice — build
// plan graph"): valid graphs, order preservation, and every rejection
// class including cycles and self-generated inputs.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

import cap.build.actions;
import cap.build.plan;
import cap.core.diagnostic;

namespace {

using cap::build::Action;
using cap::build::ActionKind;
using cap::build::ActionResources;
using cap::build::BuildPlan;
using cap::build::PlanNode;

/// Builds one compile node with the given outputs and predecessors.
/// @param[in] outputs Object output spellings (one).
/// @param[in] predecessors Direct predecessor indices.
/// @return PlanNode A valid compile node.
PlanNode make_node(std::vector<std::string> outputs,
                   std::vector<std::size_t> predecessors = {}) {
  PlanNode node;
  node.action.kind = ActionKind::compile;
  node.action.directory = "/build";
  node.action.arguments = {"/usr/bin/cxx", "-c", "/src/a.cpp", "-o",
                           outputs.front()};
  node.action.inputs = {"/src/a.cpp"};
  node.action.outputs = std::move(outputs);
  node.predecessors = std::move(predecessors);
  node.resources = ActionResources{1, 1024};
  return node;
}

/// Asserts a plan creation failed with invalid_input.
/// @param[in] result The creation result.
/// @param[in] context Test context label.
void expect_invalid(const cap::core::Result<BuildPlan> &result,
                    const char *context) {
  if (result) {
    std::fprintf(stderr, "%s: expected invalid_input\n", context);
    std::abort();
  }
  assert(!result);
  assert(result.error().code == cap::core::ErrorCode::invalid_input);
  assert(!result.error().message.empty());
}

} // namespace

int main() {
  // Empty graph.
  {
    auto plan = BuildPlan::create({});
    assert(plan);
    if (plan)
      assert(plan->nodes().empty());
  }

  // Valid chain: predecessor indices point backward (topological input
  // order); node order is preserved exactly.
  {
    auto plan = BuildPlan::create({make_node({"/build/a.o"}),
                                   make_node({"/build/b.o"}, {0}),
                                   make_node({"/build/c.o"}, {1})});
    assert(plan);
    if (!plan) {
      std::fprintf(stderr, "valid chain rejected: %s\n",
                   plan.error().message.c_str());
      std::abort();
    }
    assert(plan->nodes().size() == 3);
    assert(plan->nodes()[0].action.outputs.front() == "/build/a.o");
    assert(plan->nodes()[1].action.outputs.front() == "/build/b.o");
    assert(plan->nodes()[2].action.outputs.front() == "/build/c.o");
  }

  // Out-of-order input that is acyclic: Kahn's check accepts it and the
  // original caller order is preserved.
  {
    auto plan = BuildPlan::create({make_node({"/build/a.o"}, {1}),
                                   make_node({"/build/b.o"})});
    assert(plan);
    if (!plan) {
      std::fprintf(stderr, "out-of-order DAG rejected: %s\n",
                   plan.error().message.c_str());
      std::abort();
    }
    assert(plan->nodes()[0].action.outputs.front() == "/build/a.o");
  }

  // Archive with multiple inputs is valid when its producers are direct
  // predecessors (the distinct-direct-producer rule); compile with
  // multiple outputs is not.
  {
    PlanNode archive;
    archive.action.kind = ActionKind::archive;
    archive.action.directory = "/build";
    archive.action.arguments = {"/usr/bin/ar", "rcs", "/build/lib.a",
                                "/build/a.o", "/build/b.o"};
    archive.action.inputs = {"/build/a.o", "/build/b.o"};
    archive.action.outputs = {"/build/lib.a"};
    archive.predecessors = {0, 1};
    archive.resources = ActionResources{1, 1024};

    // The same archive without its direct producers is rejected.
    PlanNode orphan_inputs = archive;
    orphan_inputs.predecessors = {};
    expect_invalid(BuildPlan::create({make_node({"/build/a.o"}),
                                      make_node({"/build/b.o"}),
                                      std::move(orphan_inputs)}),
                   "archive without direct producers");

    auto plan = BuildPlan::create({make_node({"/build/a.o"}),
                                   make_node({"/build/b.o"}),
                                   std::move(archive)});
    assert(plan);
    if (!plan) {
      std::fprintf(stderr, "valid archive rejected: %s\n",
                   plan.error().message.c_str());
      std::abort();
    }

    // The ported M2 model exempts compiles from the single-output rule
    // (module compiles produce an object plus bindings); archive/link
    // require exactly one output.
    auto multi_compile = BuildPlan::create(
        {make_node({"/build/a.o", "/build/a.json"})});
    assert(multi_compile);

    PlanNode two_output_archive;
    two_output_archive.action.kind = ActionKind::archive;
    two_output_archive.action.directory = "/build";
    two_output_archive.action.arguments = {"/usr/bin/ar", "rcs",
                                           "/build/lib.a", "/build/x.o"};
    two_output_archive.action.inputs = {"/build/x.o"};
    two_output_archive.action.outputs = {"/build/lib.a", "/build/extra"};
    two_output_archive.resources = ActionResources{1, 1024};
    expect_invalid(BuildPlan::create({std::move(two_output_archive)}),
                   "archive with two outputs");
  }

  // Invalid action shape: zero resources, empty inputs/outputs, empty
  // arguments, relative directory, relative argv[0], relative input.
  {
    PlanNode zero_cpu = make_node({"/build/a.o"});
    zero_cpu.resources.cpu_weight = 0;
    expect_invalid(BuildPlan::create({zero_cpu}), "zero cpu weight");

    PlanNode zero_mem = make_node({"/build/a.o"});
    zero_mem.resources.estimated_peak_memory_bytes = 0;
    expect_invalid(BuildPlan::create({zero_mem}), "zero memory hint");

    PlanNode no_inputs = make_node({"/build/a.o"});
    no_inputs.action.inputs.clear();
    expect_invalid(BuildPlan::create({no_inputs}), "empty inputs");

    PlanNode no_outputs = make_node({"/build/a.o"});
    no_outputs.action.outputs.clear();
    expect_invalid(BuildPlan::create({no_outputs}), "empty outputs");

    PlanNode no_args = make_node({"/build/a.o"});
    no_args.action.arguments.clear();
    expect_invalid(BuildPlan::create({no_args}), "empty arguments");

    PlanNode relative_dir = make_node({"/build/a.o"});
    relative_dir.action.directory = "build";
    expect_invalid(BuildPlan::create({relative_dir}), "relative directory");

    PlanNode relative_tool = make_node({"/build/a.o"});
    relative_tool.action.arguments[0] = "cxx";
    expect_invalid(BuildPlan::create({relative_tool}), "relative argv[0]");

    PlanNode relative_input = make_node({"/build/a.o"});
    relative_input.action.inputs[0] = "src/a.cpp";
    expect_invalid(BuildPlan::create({relative_input}), "relative input");

    PlanNode empty_arg = make_node({"/build/a.o"});
    empty_arg.action.arguments.push_back("");
    expect_invalid(BuildPlan::create({empty_arg}), "empty argument");

    PlanNode nul_arg = make_node({"/build/a.o"});
    nul_arg.action.arguments.push_back(std::string("/bad\0arg", 8));
    expect_invalid(BuildPlan::create({nul_arg}), "NUL argument");
  }

  // Invalid output identities: relative, dot components, trailing
  // slash, and duplicates across nodes.
  {
    expect_invalid(BuildPlan::create({make_node({"build/a.o"})}),
                   "relative output");
    expect_invalid(BuildPlan::create({make_node({"/build/./a.o"})}),
                   "dot output component");
    expect_invalid(BuildPlan::create({make_node({"/build/../a.o"})}),
                   "dotdot output component");
    expect_invalid(BuildPlan::create({make_node({"/build/a.o/"})}),
                   "trailing-slash output");
    expect_invalid(
        BuildPlan::create({make_node({"/build/a.o"}),
                           make_node({"/build/a.o"})}),
        "duplicate output");
    // G5 coverage lift: the remaining absolute()/output_path() rejection
    // directions — an empty output spelling, the root-only output, a
    // doubled separator (empty component), and a NUL-bearing input.
    PlanNode empty_output = make_node({"/build/a.o"});
    empty_output.action.outputs = {"/build/a.o", ""};
    expect_invalid(BuildPlan::create({empty_output}), "empty output");
    PlanNode root_output = make_node({"/build/a.o"});
    root_output.action.outputs = {"/build/a.o", "/"};
    expect_invalid(BuildPlan::create({root_output}), "root-only output");
    PlanNode doubled_separator = make_node({"/build/a.o"});
    doubled_separator.action.outputs = {"/build/a.o", "/a//b"};
    expect_invalid(BuildPlan::create({doubled_separator}),
                   "empty path component");
    PlanNode nul_input = make_node({"/build/a.o"});
    nul_input.action.inputs = {std::string("/x\0y", 4)};
    expect_invalid(BuildPlan::create({nul_input}), "NUL-bearing input");
  }

  // Invalid predecessors: out of range, self, repeated.
  {
    expect_invalid(BuildPlan::create({make_node({"/build/a.o"}, {1})}),
                   "out-of-range predecessor");
    expect_invalid(BuildPlan::create({make_node({"/build/a.o"}, {0})}),
                   "self predecessor");
    expect_invalid(
        BuildPlan::create({make_node({"/build/a.o"}),
                           make_node({"/build/b.o"}, {0, 0})}),
        "repeated predecessor");
  }

  // A generated input that is one of the node's own outputs is
  // rejected (no distinct direct producer).
  {
    PlanNode self_input = make_node({"/build/a.o"});
    self_input.action.inputs = {"/build/a.o"};
    expect_invalid(BuildPlan::create({self_input}), "self-generated input");
  }

  // Cycles: mutual predecessors are rejected by the Kahn check.
  {
    expect_invalid(BuildPlan::create({make_node({"/build/a.o"}, {1}),
                                      make_node({"/build/b.o"}, {0})}),
                   "two-node cycle");
    expect_invalid(
        BuildPlan::create({make_node({"/build/a.o"}),
                           make_node({"/build/b.o"}, {2}),
                           make_node({"/build/c.o"}, {1}),
                           make_node({"/build/d.o"}, {0})}),
        "back-edge cycle");
  }

  std::printf("cap-build plan: all checks passed\n");
  return 0;
}
