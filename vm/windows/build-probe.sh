#!/usr/bin/env bash
set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
state=${KORSAK_WINDOWS_DIR:-"$HOME/korsak-vms/windows"}
build="$state/build"
cmake -S "$repo" -B "$build" -DCMAKE_TOOLCHAIN_FILE="$repo/cmake/toolchain-mingw64.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS=-Werror
cmake --build "$build" -j 2
x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror \
    -static -D_WIN32_WINNT=0x0A00 -DWIN32_LEAN_AND_MEAN \
    -I"$repo/include" -I"$repo/src" "$repo/tests/windows/korsak_winprobe.c" \
    "$repo/vm/windows/probe_trace.c" "$build/libkorsak.a" \
    -Wl,--wrap=PowerRegisterSuspendResumeNotification,--wrap=__imp_PowerRegisterSuspendResumeNotification \
    -Wl,--wrap=korsak_mem_zero \
    -lpowrprof -lbcrypt -o "$build/korsak_winprobe_trace.exe"
x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror \
    -static -D_WIN32_WINNT=0x0A00 -DWIN32_LEAN_AND_MEAN "$repo/vm/windows/suspend.c" \
    -lpowrprof -ladvapi32 -o "$build/korsak_suspend.exe"
