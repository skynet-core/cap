# Release checklist

Scope for the first release: [GOAL-linux-pm-release.md](GOAL-linux-pm-release.md)
freezes the Linux x86-64 package-manager release. Items covering plugins, the
VS Code extension, the registry server and stage-2 self-hosting are deferred
by that goal; deferrals are recorded as out-of-scope with rationale and are
not counted as passes.

- [ ] All 20 module design/API/contract/task documents reviewed against implementation.
- [ ] System compiler passes C++26 reflection feature probe and all ABI checks.
- [ ] Boost newest stable release identified; exact Git tag, commit and submodule revisions recorded and verified.
- [ ] `make boost-fetch`, `make boost-bootstrap`, `make boost-build` pass on supported hosts.
- [ ] `make bootstrap`, native self-host build, and offline/preseeded bootstrap pass.
- [ ] Unit/integration/property/negative tests pass.
- [ ] Coverage gate: >=95% line and >=95% branch for every production module on the exact candidate (waivers only by recorded human approval).
- [ ] ADR-0027 concurrency conformance: banned-synchronization static check clean, TSan stress green, memory orderings documented, no hot-path futex contention in profile evidence.
- [ ] Benchmark baselines recorded and release budgets met (median <=3%, p99 spike <=10%, memory <=5%); profiler output archived.
- [ ] Linux package-manager acceptance fixtures pass end-to-end on Linux x86-64, including `cap install` and `cap test` (GOAL-linux-pm-release.md).
- [ ] Sanitizers, benchmarks, profiling and regression comparisons recorded.
- [ ] `compile_commands.json` matches actual build plan; clangd smoke tests pass.
- [ ] Plugin and VS Code extension integration tests pass.
- [ ] Security checks, credentials isolation, download provenance, registry and toolchain verification pass.
- [ ] Every public class/interface documented and contract-tested.
- [ ] All frozen, applicable release checks pass on the exact candidate commit. Required evidence includes the acceptance revision and artifact provenance.
- [ ] Independent milestone approval and final audit identify the verified candidate. The audit includes the production artifacts and target.
- [ ] An authorized human approves the audited commit, artifact digests and target before production publication or deployment. Record the approval with the release evidence. See [Release approval](../CONTRIBUTING.md#release-approval).
