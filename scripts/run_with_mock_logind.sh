#!/usr/bin/env bash
#
# Run a command against a private dbus-daemon + python-dbusmock logind instance.
#
# Exports to the child command:
#   DBUS_SYSTEM_BUS_ADDRESS  Address of the private D-Bus daemon
#   KORSAK_TEST_MOCK_PID     PID of the initial dbusmock logind process
#   KORSAK_TEST_DBUS_PID     PID of the private dbus-daemon process
#   KORSAK_TEST_HARNESS_PID  Send SIGUSR1 to restart an exited mock mid-sleep or
#                           SIGUSR2 to restart an exited bus and the mock
#
set -euo pipefail

if [ "$#" -lt 1 ]; then
    echo "Usage: $0 <command> [args...]" >&2
    exit 2
fi

# CTest 3.28 kills the process tree on timeout, bypassing EXIT cleanup.
# The shorter command timeout lets this shell clean up first.
set +m
TMPDIR_MOCK="$(mktemp -d "${TMPDIR:-/tmp}/korsak-mock-logind.XXXXXX")"
DBUS_PID=""
MOCK_PID=""
COMMAND_PID=""

cleanup() {
    local rc=$? pid pending attempt
    trap '' INT TERM HUP USR1 USR2
    local -a pids=("$COMMAND_PID" "$MOCK_PID" "$DBUS_PID")
    # Also collect any job launched just before a signal interrupted startup.
    while IFS= read -r pid; do
        pids+=("$pid")
    done < <(jobs -p)
    for pid in "${pids[@]}"; do
        [ -z "$pid" ] || kill -TERM -- "$pid" 2>/dev/null || true
    done
    for ((attempt = 0; attempt < 20; attempt++)); do
        pending=false
        for pid in "${pids[@]}"; do
            if [ -n "$pid" ] && kill -0 -- "$pid" 2>/dev/null; then
                pending=true
            fi
        done
        "$pending" || break
        sleep 0.025
    done
    for pid in "${pids[@]}"; do
        if [ -n "$pid" ]; then
            kill -KILL -- "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        fi
    done
    if [ "$rc" -ne 0 ]; then
        local log
        for log in dbus.err mock.err; do
            if [ -s "${TMPDIR_MOCK}/$log" ]; then
                cat "${TMPDIR_MOCK}/$log" >&2
            fi
        done
    fi
    rm -rf -- "$TMPDIR_MOCK"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

BUS_SOCKET="${TMPDIR_MOCK}/bus.sock"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=${BUS_SOCKET}"

start_bus() {
    local attempt
    # Session policy lets the unprivileged mock own org.freedesktop.login1.
    rm -f -- "$BUS_SOCKET" "${TMPDIR_MOCK}/bus.addr"
    dbus-daemon \
        --session \
        --address="$DBUS_SYSTEM_BUS_ADDRESS" \
        --print-address=3 \
        --nofork \
        --nopidfile \
        --nosyslog \
        3>"${TMPDIR_MOCK}/bus.addr" \
        2>>"${TMPDIR_MOCK}/dbus.err" &
    DBUS_PID=$!

    for ((attempt = 0; attempt < 100; attempt++)); do
        if ! kill -0 "$DBUS_PID" 2>/dev/null; then
            echo "run_with_mock_logind: dbus-daemon exited prematurely" >&2
            exit 1
        fi
        [ ! -s "${TMPDIR_MOCK}/bus.addr" ] || return 0
        sleep 0.05
    done
    echo "run_with_mock_logind: timed out waiting for dbus-daemon address" >&2
    exit 1
}
start_bus

start_mock() {
    python3 -m dbusmock --system -t logind "$@" \
        >>"${TMPDIR_MOCK}/mock.out" \
        2>>"${TMPDIR_MOCK}/mock.err" &
    MOCK_PID=$!
}
start_mock

READY=0
deadline=$((SECONDS + 10))
while [ "$SECONDS" -lt "$deadline" ]; do
    if ! kill -0 "$MOCK_PID" 2>/dev/null; then
        echo "run_with_mock_logind: dbusmock exited prematurely:" >&2
        exit 1
    fi
    if busctl --system --timeout=250ms call \
        org.freedesktop.login1 \
        /org/freedesktop/login1 \
        org.freedesktop.login1.Manager \
        ListInhibitors >/dev/null 2>&1; then
        READY=1
        break
    fi
    sleep 0.05
done

if [ "$READY" -ne 1 ]; then
    echo "run_with_mock_logind: timed out waiting for org.freedesktop.login1" >&2
    exit 1
fi

export KORSAK_TEST_MOCK_PID="$MOCK_PID"
export KORSAK_TEST_DBUS_PID="$DBUS_PID"
export KORSAK_TEST_HARNESS_PID="$$"

# The traps only record a request. Restarting inside a trap can block: the
# trap may interrupt a wait that has already reaped the process it then waits
# for.
mock_restart_requested=false
bus_restart_requested=false
trap 'mock_restart_requested=true' USR1
trap 'bus_restart_requested=true' USR2

restart_mock() {
    # The test observed the name disappear. Reap the old mock and own the new
    # one directly so every failure path goes through the same cleanup.
    wait "$MOCK_PID" 2>/dev/null || true
    if [[ ${KORSAK_RESTART_AWAKE:-0} == 1 ]]; then
        start_mock
    else
        start_mock -p '{"PreparingForSleep":true}'
    fi
}
restart_bus() {
    wait "$DBUS_PID" 2>/dev/null || true
    kill -TERM "$MOCK_PID" 2>/dev/null || true
    for ((attempt=0;attempt<20;attempt++)); do
        kill -0 "$MOCK_PID" 2>/dev/null || break
        sleep 0.025
    done
    kill -KILL "$MOCK_PID" 2>/dev/null || true
    wait "$MOCK_PID" 2>/dev/null || true
    start_bus
    start_mock
}

if [ -n "${KORSAK_MOCK_COMMAND_TIMEOUT:-}" ]; then
    timeout --foreground --kill-after=1s "$KORSAK_MOCK_COMMAND_TIMEOUT" "$@" <&0 &
else
    "$@" <&0 &
fi
COMMAND_PID=$!

# Poll instead of waiting on the command, so a request that arrives between
# the checks below is still handled within one interval.
while kill -0 "$COMMAND_PID" 2>/dev/null; do
    if "$bus_restart_requested"; then
        bus_restart_requested=false
        restart_bus
    fi
    if "$mock_restart_requested"; then
        mock_restart_requested=false
        restart_mock
    fi
    sleep 0.02
done
rc=0
wait "$COMMAND_PID" || rc=$?
exit "$rc"
