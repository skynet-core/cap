#!/bin/sh
# Enforce ADR-0027: production sources are lock-free.
#
# Scans cap production module sources and the bootstrap for banned blocking
# synchronization symbols. Tests, fixtures and benchmark harnesses are
# excluded by path, never by suppression. The check is textual over source
# bytes: a comment naming a banned symbol also fails; rephrase such comments
# instead of weakening the check.
#
# Exit status: 0 when clean, 1 on any banned symbol (matches printed to
# stderr), 2 on usage/environment failure.
set -eu

script_path=$(realpath -- "$0")
repo=$(dirname -- "$(dirname -- "$(dirname -- "$script_path")")")
cd "$repo"

# A gate must never pass on an empty scan: require the scan roots and at
# least one production source file.
for root in projects bootstrap; do
	test -d "$root" || {
		printf '%s\n' "no-blocking-sync: ERROR: scan root '$root' missing from $repo" >&2
		exit 2
	}
done
source_count=$(find projects bootstrap -type f \( -name '*.cpp' -o -name '*.cppm' \) \
	-not -path '*/tests/*' -not -path '*/fixtures/*' -not -path '*/benchmarks/*' | wc -l)
test "$source_count" -gt 0 || {
	printf '%s\n' 'no-blocking-sync: ERROR: no production sources found; check the tree layout' >&2
	exit 2
}

# ADR-0027 section 1: std blocking synchronization, C++20 semaphores and
# pthread/POSIX mutexes, condvars and semaphores. Word boundaries keep
# longer identifiers (for example std::future_error) from matching.
patterns='std::(mutex|shared_mutex|recursive_mutex|timed_mutex|shared_timed_mutex|condition_variable|condition_variable_any|lock_guard|unique_lock|scoped_lock|call_once|once_flag|promise|shared_future|future|async|binary_semaphore|counting_semaphore)\b|pthread_(mutex|cond|rwlock|sem)|\bsem_(init|destroy|wait|trywait|post|getvalue)\b'

matches=$(find projects bootstrap -type f \( -name '*.cpp' -o -name '*.cppm' \) \
	-not -path '*/tests/*' -not -path '*/fixtures/*' -not -path '*/benchmarks/*' \
	-print0 | xargs -0 grep -nE "$patterns" || true)

if [ -n "$matches" ]; then
	printf '%s\n' "$matches" >&2
	printf '%s\n' 'no-blocking-sync: FAIL — banned synchronization symbol in production sources (ADR-0027)' >&2
	exit 1
fi

printf '%s\n' 'no-blocking-sync: PASS — no banned synchronization symbols in production sources'
