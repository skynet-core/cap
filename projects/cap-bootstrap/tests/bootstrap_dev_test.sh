#!/bin/sh
# Run from the repository root: sh bootstrap_dev_test.sh SDK_ROOT VERSION COMMIT
set -eu

if [ "$#" -ne 3 ]; then
	echo "Usage: $0 SDK_ROOT VERSION COMMIT" >&2
	exit 1
fi

sdk_root=$1
version=$2
commit=$3
scratch=$(mktemp -d "./bootstrap-dev-test.XXXXXXXX")
trap 'rm -rf "$scratch"' 0
trap 'exit 1' HUP INT TERM
build_root="$scratch/build root"
mkdir "$build_root"
cp -R "$sdk_root/boost-install" "$build_root/boost-install"
cp "$sdk_root/boost-install.record" "$build_root/boost-install.record"

if make bootstrap-dev "BOOTSTRAP_ROOT=$build_root" "BOOST_VERSION=$version" "BOOST_COMMIT=$commit" >"$scratch/make.out"; then
	cat "$scratch/make.out"
else
	status=$?
	cat "$scratch/make.out" >&2
	exit "$status"
fi

binary=$(sed -n 's/^development cap: //p' "$scratch/make.out")
if [ ! -x "$binary" ]; then
	echo "ERROR: reported development cap is missing or not executable: $binary" >&2
	exit 1
fi
"$binary" build --help >/dev/null
