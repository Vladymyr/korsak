#!/usr/bin/env bash
set -euo pipefail

script=$(realpath -- "${BASH_SOURCE[0]}")
repo=$(cd -- "$(dirname -- "$script")/../.." && pwd -P)
state=${KORSAK_WINDOWS_DIR:-"$HOME/korsak-vms/windows11"}
ref=${KORSAK_GIT_REF:-HEAD}

# This script deletes $state/src and $state/build. Before anything is created or
# deleted, refuse a path in any git checkout and directories that this script did
# not create. Then use only the resolved path, because cd resolves "link/.." in a
# different way.
state=$(realpath -m -- "$state")
refuse() {
    printf 'Refusing KORSAK_WINDOWS_DIR=%s: %s\n' "$state" "$1" >&2
    exit 1
}
for target in "${state%/}/src:vm/windows11/build-probe.sh" "${state%/}/build:CMakeCache.txt"; do
    dir=${target%:*}
    if [[ -e "$dir" && ! -f "$dir/${target##*:}" ]]; then
        refuse "this script did not create $dir"
    fi
    while [[ -n "$dir" ]]; do
        if [[ -e "$dir/.git" ]]; then refuse "$dir is a git checkout"; fi
        dir=${dir%/*}
    done
done
mkdir -p -- "$state"

commit=$(git -C "$repo" rev-parse --verify "${ref}^{commit}")
src="$state/src"
build="$state/build"
tmp="$state/src.tmp.$$"

rm -rf -- "$tmp" "$build"
mkdir -p -- "$tmp"
git -C "$repo" archive --format=tar "$commit" | tar -xf - -C "$tmp"
rm -rf -- "$src"
mv -- "$tmp" "$src"

cmake -S "$src" -B "$build" -DCMAKE_TOOLCHAIN_FILE="$src/cmake/toolchain-mingw64.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS=-Werror
cmake --build "$build" -j 2

x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror \
    -static -D_WIN32_WINNT=0x0A00 -DWIN32_LEAN_AND_MEAN \
    -I"$src/include" -I"$src/src" "$src/tests/windows/korsak_winprobe.c" \
    "$src/vm/windows/probe_trace.c" "$build/libkorsak.a" \
    -Wl,--wrap=__imp_GetProcAddress,--wrap=korsak_mem_zero \
    -lpowrprof -lbcrypt -o "$build/korsak_winprobe_trace.exe"

x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror \
    -static -D_WIN32_WINNT=0x0A00 -DWIN32_LEAN_AND_MEAN "$src/vm/windows/suspend.c" \
    -lpowrprof -ladvapi32 -o "$build/korsak_suspend.exe"

printf '%s\n' "$commit" > "$build/COMMIT"
printf 'Built Windows 11 probes and unit tests from commit %s into %s\n' "$commit" "$build"
