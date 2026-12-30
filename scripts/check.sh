#!/usr/bin/env bash
#
# Full verification suite for Korsak:
#   1. GCC Release build (-Werror) + ctest
#   2. Clang Release build (-Werror) + ctest
#   3. AddressSanitizer + UBSan build + ctest
#   4. ThreadSanitizer build + ctest
#   5. Valgrind memcheck (--leak-check=full --error-exitcode=1) on unit tests
#   6. cppcheck static analysis on src/
#   7. GCC -O3 -flto build + ctest, plus the same wipe check on the fallback
#   8. Python unit tests of the VM harness
#
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_ROOT="${KORSAK_CHECK_BUILD_DIR:-${ROOT}/build-check}"
JOBS="${KORSAK_JOBS:-$(nproc 2>/dev/null || echo 4)}"

mkdir -p -- "$BUILD_ROOT" || exit 1

declare -a CHECK_NAMES=()
declare -a CHECK_STATUS=()
declare -a CHECK_SECS=()
FAILURES=0

run_step() {
    local name="$1"
    shift
    echo "========================================================================"
    echo "[CHECK] ${name}"
    echo "========================================================================"
    local t0 t1 rc
    t0="$(date +%s)"
    rc=0
    "$@" || rc=$?
    t1="$(date +%s)"
    CHECK_NAMES+=("$name")
    CHECK_SECS+=("$((t1 - t0))")
    if [ "$rc" -eq 0 ]; then
        CHECK_STATUS+=("PASS")
        echo "[PASS ] ${name} ($((t1 - t0))s)"
    else
        CHECK_STATUS+=("FAIL")
        FAILURES=$((FAILURES + 1))
        echo "[FAIL ] ${name} (exit ${rc}, $((t1 - t0))s)"
    fi
    echo
}

check_gcc_release() {
    local dir="${BUILD_ROOT}/gcc-release"
    rm -rf -- "$dir" || return
    cmake -S "$ROOT" -B "$dir" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER=gcc \
        -DCMAKE_C_FLAGS="-Werror" \
        -DKORSAK_BUILD_TESTS=ON &&
    cmake --build "$dir" -j "$JOBS" &&
    ctest --test-dir "$dir" --no-tests=error --output-on-failure
}

check_clang_release() {
    local dir="${BUILD_ROOT}/clang-release"
    rm -rf -- "$dir" || return
    cmake -S "$ROOT" -B "$dir" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER=clang \
        -DCMAKE_C_FLAGS="-Werror" \
        -DKORSAK_BUILD_TESTS=ON &&
    cmake --build "$dir" -j "$JOBS" &&
    ctest --test-dir "$dir" --no-tests=error --output-on-failure
}

check_asan() {
    local dir="${BUILD_ROOT}/asan"
    rm -rf -- "$dir" || return
    cmake -S "$ROOT" -B "$dir" \
        -DCMAKE_BUILD_TYPE=Debug \
        -DCMAKE_C_COMPILER=gcc \
        -DKORSAK_SANITIZER=address \
        -DKORSAK_BUILD_TESTS=ON &&
    cmake --build "$dir" -j "$JOBS" &&
    UBSAN_OPTIONS=halt_on_error=1 ctest --test-dir "$dir" --no-tests=error --output-on-failure
}

check_tsan() {
    local -x TSAN_OPTIONS=halt_on_error=1
    local dir="${BUILD_ROOT}/tsan"
    rm -rf -- "$dir" || return
    cmake -S "$ROOT" -B "$dir" \
        -DCMAKE_BUILD_TYPE=Debug \
        -DCMAKE_C_COMPILER=gcc \
        -DKORSAK_SANITIZER=thread \
        -DKORSAK_BUILD_TESTS=ON &&
    cmake --build "$dir" -j "$JOBS" &&
    if command -v setarch >/dev/null 2>&1; then
        # Disable ASLR for TSan (GCC libtsan fails on Linux 6.6+ high mmap_rnd_bits).
        setarch -R ctest --test-dir "$dir" --no-tests=error --output-on-failure
    else
        ctest --test-dir "$dir" --no-tests=error --output-on-failure
    fi
}

check_valgrind_unit() {
    local dir="${BUILD_ROOT}/gcc-release"
    if [ ! -d "${dir}/tests" ]; then
        echo "gcc-release build missing; cannot run valgrind" >&2
        return 1
    fi
    local -a bins
    local manifest="${dir}/unit-tests.json"
    ctest --test-dir "$dir" -L unit --show-only=json-v1 >"$manifest" || return
    mapfile -t bins < <(python3 -c 'import json, sys
for test in json.load(sys.stdin)["tests"]:
    if test["name"] not in ("test_shared_binding", "test_shared_exports", "test_static_visibility"):
        print(test["command"][0])' <"$manifest")
    (( ${#bins[@]} )) || return 1
    local bin
    for bin in "${bins[@]}"; do
        if [ ! -x "$bin" ]; then
            echo "Missing unit test binary: ${bin}" >&2
            return 1
        fi
        echo "--- valgrind $(basename "$bin") ---"
        DBUS_SYSTEM_BUS_ADDRESS="unix:path=/nonexistent" \
            valgrind --leak-check=full --error-exitcode=1 "$bin" || return 1
    done
}

check_cppcheck() {
    if [ ! -d "${ROOT}/src" ]; then
        echo "src/ directory not found" >&2
        return 1
    fi
    cppcheck \
        --enable=warning,style,performance,portability \
        --std=c11 \
        --error-exitcode=1 \
        --inline-suppr \
        --suppress=missingIncludeSystem \
        --suppress=unusedFunction \
        --suppress=constParameterPointer \
        -I "${ROOT}/include" \
        -I "${ROOT}/src" \
        "${ROOT}/src"
}

configure_lto() {
    local dir="$1"
    shift
    rm -rf -- "$dir" || return
    local ar_bin ranlib_bin
    ar_bin="$(command -v gcc-ar || command -v ar)" || return
    ranlib_bin="$(command -v gcc-ranlib || command -v ranlib)" || return
    cmake -S "$ROOT" -B "$dir" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER=gcc \
        -DCMAKE_AR="$ar_bin" \
        -DCMAKE_RANLIB="$ranlib_bin" \
        -DCMAKE_C_FLAGS="-O3 -flto -Werror" \
        -DCMAKE_EXE_LINKER_FLAGS="-flto" \
        -DCMAKE_SHARED_LINKER_FLAGS="-flto" \
        -DKORSAK_BUILD_TESTS=ON "$@"
}

check_lto_zeroize() {
    local dir="${BUILD_ROOT}/lto-o3" fallback="${BUILD_ROOT}/lto-o3-fallback"
    configure_lto "$dir" &&
    cmake --build "$dir" -j "$JOBS" &&
    ctest --test-dir "$dir" --no-tests=error --output-on-failure &&
    nm -D "$dir/libkorsak.so" | grep -E ' U (explicit_bzero|__explicit_bzero_chk)(@|$)' &&
    configure_lto "$fallback" -DKORSAK_HAVE_EXPLICIT_BZERO=OFF &&
    cmake --build "$fallback" -j "$JOBS" --target test_unit_zeroize &&
    ctest --test-dir "$fallback" --no-tests=error --output-on-failure -R '^test_unit_zeroize$'
}

check_vm_python() {
    local dir output rc=0
    for dir in common linux windows; do
        echo "--- vm/${dir} ---"
        output="$(python3 -B -m unittest discover -s "${ROOT}/vm/${dir}" 2>&1)" || rc=1
        printf '%s\n' "$output"
        # Before Python 3.12, unittest exits 0 when it finds no tests.
        grep -qE '^Ran [1-9][0-9]* tests? in ' <<<"$output" || rc=1
    done
    return "$rc"
}

run_step "gcc-release (-Werror) + ctest"       check_gcc_release
run_step "clang-release (-Werror) + ctest"     check_clang_release
run_step "asan+ubsan + ctest"                  check_asan
run_step "tsan + ctest"                        check_tsan
run_step "valgrind (unit tests)"               check_valgrind_unit
run_step "cppcheck (src/)"                     check_cppcheck
run_step "gcc -O3 -flto zeroization + ctest"   check_lto_zeroize
run_step "python unit tests (vm/)"             check_vm_python

echo "========================================================================"
echo "VERIFICATION SUMMARY"
echo "========================================================================"
printf "%-38s %-8s %8s\n" "Check" "Result" "Time(s)"
printf "%-38s %-8s %8s\n" "--------------------------------------" "--------" "--------"
for i in "${!CHECK_NAMES[@]}"; do
    printf "%-38s %-8s %8s\n" "${CHECK_NAMES[$i]}" "${CHECK_STATUS[$i]}" "${CHECK_SECS[$i]}"
done
echo "========================================================================"

if [ "$FAILURES" -ne 0 ]; then
    echo "${FAILURES} check(s) FAILED." >&2
    exit 1
fi
echo "All checks PASSED."
exit 0
