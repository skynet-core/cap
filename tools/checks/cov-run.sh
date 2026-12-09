#!/bin/sh
# Per-binary GCOV_PREFIX wrapper for the coverage corpus (Makefile TEST_RUN).
#
# Usage: cov-run.sh BINARY [ARGS...]
#
# Runs BINARY with GCOV_PREFIX set to $COV_ROOT/<binary basename>, so the
# binary's .gcda files land in their own mirrored tree. This is what makes
# the corpus measurement sound: one module object linked into many test
# binaries would otherwise have every binary write the SAME .gcda path, and
# libgcov's cross-binary merge silently drops contributions (the run4
# baseline undercounted multi-binary modules — action_key line 208 proved
# it). Per-binary prefixes mean no merge ever happens at runtime; the
# coverage table unions the per-binary .gcda files instead.
set -eu

bin=$1
shift
name=$(basename "$bin")
GCOV_PREFIX="${COV_ROOT:?COV_ROOT must be set for the coverage corpus}/$name"
export GCOV_PREFIX
exec "$bin" "$@"
