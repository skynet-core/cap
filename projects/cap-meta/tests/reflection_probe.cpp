// Compiler capability probe: C++26 static reflection.
// RELEASE-CHECKLIST.md: "System compiler passes C++26 reflection
// feature probe and all ABI checks." The pinned GCC 16.2.1 implements
// the P2996R6 syntax (^^T type reflection) behind -freflection; this
// probe compiles and runs under the pinned toolchain
// (make reflection-probe records the result). cap-meta is the only
// module allowed to depend on reflection (QUALITY.md) and stage-2
// self-hosting is deferred by GOAL-linux-pm-release.md, so no cap
// source uses reflection yet — this records the compiler capability.
#include <meta>
#include <string>

static constexpr auto int_info = ^^int;
static_assert(!std::meta::is_class_type(int_info));

/// Returns zero when the reflected type queries work at runtime.
/// @return int — 0 on success, 1 otherwise.
int main() {
  return std::meta::is_class_type(^^std::string) ? 0 : 1;
}
