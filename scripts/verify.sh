#!/bin/sh
set -eu

keep_build=false
if [ "${1:-}" = "--keep-build" ]; then
    keep_build=true
    shift
fi
if [ "$#" -ne 0 ]; then
    printf 'Usage: %s [--keep-build]\n' "$0" >&2
    exit 2
fi

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)

temp_root=$(CDPATH= cd -- "${TMPDIR:-/tmp}" && pwd -P)
build_dir=$(mktemp -d "$temp_root/flock-verify.XXXXXXXX")

cleanup() {
    status=$?
    trap - EXIT
    if [ "$keep_build" = true ]; then
        printf 'Kept verification build at %s\n' "$build_dir" >&2
    elif ! rm -rf -- "$build_dir"; then
        printf 'Could not remove verification build at %s\n' "$build_dir" >&2
        if [ "$status" -eq 0 ]; then
            status=1
        fi
    fi
    exit "$status"
}

trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

jobs=$(getconf _NPROCESSORS_ONLN)
cmake --preset dev -S "$source_dir" -B "$build_dir"
cmake --build "$build_dir" --config Debug --parallel "$jobs" \
    --target flock flock_protected_input flock_supervised_policy
for test_name in flock_protected_input flock_supervised_policy; do
    ctest --test-dir "$build_dir" --build-config Debug --output-on-failure \
        --no-tests=error --parallel "$jobs" -R "^${test_name}$"
done
python3 "$source_dir/scripts/lint.py" --build "$build_dir"
