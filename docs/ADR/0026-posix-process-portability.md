# ADR-0026 — Share process descriptor isolation on Linux and FreeBSD

Status: proposed; verify Linux regression locally and qualify FreeBSD separately.

[ADR-0025](0025-native-platform-support.md) keeps process details out of the
build engine. The current POSIX runner uses the Linux syscall number even
though glibc and FreeBSD expose `close_range` through libc. Use the libc
entry point with the same `CLOSE_RANGE_CLOEXEC` flag and bounds. Preserve
exit, signal, timeout, spawn-error, and `execve` semantics. If isolation
fails, report the error and do not exec. In particular, the exec error pipe
must still be usable before exec and must not leak into the new program.
There is no fallback to running without descriptor isolation.

Keep the existing process tests. Run child fixtures by the canonical path
of the test binary, passed as `argv[0]` by the test launcher, rather than
relying on Linux `/proc/self/exe`. Exercise fork failure using a temporary
soft `RLIMIT_NPROC` of one for non-root execution, restore the limit before
asserting the error and check that spawning works again. Skip that
fault only as root, which can bypass the limit; checked runs must be
unprivileged. No `/proc` mount or new dependency.

Acceptance: the C++26 named-module build and core tests pass on Linux,
including descriptor isolation, missing executable, timeout and the fault
injection above. Run applicable sanitizer, coverage and editor checks. A
local native CAP build still supports all four project modes with the same
compdb projection. This change alone does not qualify FreeBSD, add an
adapter for macOS or Windows, or change a public API or schema.
