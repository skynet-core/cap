#!/bin/sh
# Place each .gcno beside its .gcda copies under the coverage corpus root.
#
# Usage: cov-sync-gcno.sh COV_ROOT SRC_DIR...
#
# The corpus run writes per-binary .gcda trees under $COV_ROOT (via
# cov-run.sh's GCOV_PREFIX); the matching .gcno files stay in the build
# directories. gcov pairs a .gcda with the .gcno of the same basename in
# the same directory, so copy each .gcno next to every .gcda that needs it.
# Sources are the instrumented build dirs (test modules, cap-core modules).
set -eu

cov_root=$1
shift

find "$cov_root" -name '*.gcda' | while IFS= read -r gcda; do
	dir=$(dirname "$gcda")
	base=$(basename "$gcda" .gcda)
	for src in "$@"; do
		if [ -f "$src/$base.gcno" ]; then
			cp "$src/$base.gcno" "$dir/$base.gcno"
		fi
	done
done
