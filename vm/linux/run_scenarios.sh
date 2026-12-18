#!/usr/bin/env bash
# Automated QEMU/KVM suspend & hibernate test suite for Korsak (S1-S9).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "$SCRIPT_DIR/common.sh"

RUN_ID="${KORSAK_RUN_ID:-$(date -u +%Y%m%dT%H%M%SZ)}"
RUN_DIR="${KORSAK_RUN_DIR:-$VM_DIR/runs/$RUN_ID}"
mkdir -p "$RUN_DIR"

RESULTS_FILE="$RUN_DIR/results.tsv"
if [[ ! -f "$RESULTS_FILE" ]]; then
    printf 'scenario\tstatus\tdetails\n' > "$RESULTS_FILE"
fi

FAILURES=0

record_result() {
    local sc="$1"
    local st="$2"
    local details="$3"
    printf '%s\t%s\t%s\n' "$sc" "$st" "$details" | tee -a "$RESULTS_FILE"
    if [[ "$st" != "PASS" && "$st" != "INFO" && "$st" != "SKIP" ]]; then
        FAILURES=$((FAILURES + 1))
    fi
}

rtc_original=""
cleanup_guest_overrides() {
    if vm_is_running && ! vm_ssh true >/dev/null 2>&1; then
        vm_qmp wakeup >/dev/null 2>&1 || true
        wait_for_ssh 60 || true
    fi
    if vm_is_running && vm_ssh true >/dev/null 2>&1; then
        if [[ -n "$rtc_original" ]]; then
            vm_ssh "echo '$rtc_original' | sudo tee /sys/bus/pnp/devices/00:04/power/wakeup" || true
        fi
        vm_ssh "sudo rm -f /etc/systemd/logind.conf.d/zz-korsak-test.conf /etc/systemd/sleep.conf.d/zz-korsak-s7.conf && sudo systemctl restart systemd-logind" >/dev/null 2>&1 || true
    fi
}

enable_logind_debug() {
    vm_ssh "sudo systemctl service-log-level systemd-logind debug" >/dev/null 2>&1 || true
}

stop_probe() {
    local unit="$1"
    vm_ssh "sudo systemctl stop '$unit' 2>/dev/null || true; sudo systemctl reset-failed '$unit' 2>/dev/null || true" >/dev/null 2>&1 || true
}

PROBE_INV_ID=""

get_invocation_id() {
    local unit="$1"
    local id=""
    for _ in $(seq 1 20); do
        id=$(vm_ssh "systemctl show -p InvocationID --value '$unit'" 2>/dev/null | tr -d '[:space:]' || true)
        if [[ -n "$id" ]]; then
            echo "$id"
            return 0
        fi
        sleep 0.2
    done
    return 1
}

start_probe() {
    local unit="$1"
    shift
    stop_probe "$unit"
    vm_ssh "sudo systemd-run --unit='$unit' --property=LimitMEMLOCK=infinity /usr/local/bin/korsak_vmprobe $*" >/dev/null || return 1
    PROBE_INV_ID=$(get_invocation_id "$unit") || return 1
    # Wait up to 15s for EVENT=SENTINELS
    local deadline=$(( $(date +%s) + 15 ))
    while (( $(date +%s) < deadline )); do
        if vm_ssh "sudo journalctl _SYSTEMD_INVOCATION_ID='$PROBE_INV_ID' -o cat --no-pager" 2>/dev/null | grep 'EVENT=SENTINELS' >/dev/null; then
            return 0
        fi
        sleep 0.25
    done
    echo "ERROR: Probe $unit (inv=$PROBE_INV_ID) did not emit EVENT=SENTINELS" >&2
    vm_ssh "sudo journalctl -u '$unit' -n 20 --no-pager" >&2 || true
    return 1
}

fetch_probe_log() {
    local unit="$1"
    local out="$2"
    local inv="${3:-$PROBE_INV_ID}"
    if [[ -n "$inv" ]]; then
        vm_ssh "sudo journalctl _SYSTEMD_INVOCATION_ID='$inv' -o cat --no-pager" > "$out"
    else
        vm_ssh "sudo journalctl -u '$unit' -o cat --no-pager" > "$out"
    fi
}

fetch_logind_journal() {
    local since_epoch="$1"
    local out_json="$2"
    local out_txt="$3"
    vm_ssh "sudo journalctl -u systemd-logind -u systemd-suspend -u systemd-hibernate -u systemd-suspend-then-hibernate --since '@${since_epoch}' -o json --no-pager" > "$out_json"
    vm_ssh "sudo journalctl -u systemd-logind -u systemd-suspend -u systemd-hibernate -u systemd-suspend-then-hibernate --since '@${since_epoch}' -o short-unix --no-pager" > "$out_txt"
}

extract_field() {
    local log="$1"
    local event="$2"
    local key="$3"
    awk -v event="EVENT=$event" -v key="$key=" '
        $2 == event {
            value = ""
            for (i=3; i<=NF; i++) if (index($i,key)==1) value=substr($i,length(key)+1)
        }
        END { print value }' "$log"
}

delay_count() {
    vm_ssh "systemd-inhibit --list --no-pager --no-legend" |
        awk -v pid="$1" '$1=="korsak" && $4==pid && $NF=="delay" {n++} END {print n+0}'
}

ready_for_sleep() {
    [[ "$(extract_field "$1" READY caps)" == 0xf &&
       "$(extract_field "$1" READY cap_delay)" == 1 &&
       "$2" =~ ^[1-9][0-9]*$ && "$(delay_count "$2")" == 1 ]]
}

extract_sentinels() {
    local log="$1"
    SECRET_PREFIX=$(extract_field "$log" "SENTINELS" "secret_prefix")
    SECRET_HEX=$(extract_field "$log" "SENTINELS" "secret_hex")
    CONTROL_PREFIX=$(extract_field "$log" "SENTINELS" "control_prefix")
    CONTROL_HEX=$(extract_field "$log" "SENTINELS" "control_hex")
    [[ -n "$SECRET_PREFIX" && -n "$SECRET_HEX" && -n "$CONTROL_PREFIX" && -n "$CONTROL_HEX" ]] || return 1
    SECRET_SENTINEL="${SECRET_PREFIX}${SECRET_HEX}"
    CONTROL_SENTINEL="${CONTROL_PREFIX}${CONTROL_HEX}"
}

wait_probe_pattern() {
    local unit="$1"
    local pattern="$2"
    local timeout="${3:-25}"
    local deadline=$(( $(date +%s) + timeout ))
    while (( $(date +%s) < deadline )); do
        if vm_ssh "sudo journalctl _SYSTEMD_INVOCATION_ID='$PROBE_INV_ID' -o cat --no-pager" 2>/dev/null | grep -E "$pattern" >/dev/null; then
            return 0
        fi
        sleep 0.3
    done
    return 1
}

scan_file_count() {
    local file="$1"
    local pattern="$2"
    python3 "$QMP_PY" scan-file "$file" "$pattern"
}

guest_epoch() {
    vm_ssh "date +%s"
}

run_env_and_polkit() {
    echo "=== [ENV/POLKIT] Capturing guest environment and polkit behavior ==="
    vm_ssh "bash -s" > "$RUN_DIR/env.txt" <<'EOF'
set -euo pipefail
echo "KERNEL=$(uname -a)"
echo "CMDLINE=$(cat /proc/cmdline)"
echo "SYS_POWER_STATE=$(cat /sys/power/state)"
echo "SYS_POWER_MEM_SLEEP=$(cat /sys/power/mem_sleep)"
echo "SYS_POWER_DISK=$(cat /sys/power/disk)"
echo "SYSTEMD=$(systemctl --version | head -n 1)"
echo "INHIBIT_DELAY_MAX_USEC=$(busctl get-property org.freedesktop.login1 /org/freedesktop/login1 org.freedesktop.login1.Manager InhibitDelayMaxUSec)"
for m in CanSuspend CanHibernate CanHybridSleep CanSuspendThenHibernate; do
    echo "${m}=$(sudo busctl call org.freedesktop.login1 /org/freedesktop/login1 org.freedesktop.login1.Manager "$m")"
done
echo "SWAP=$(swapon --show --noheadings | tr '\n' ';')"
EOF
    cat "$RUN_DIR/env.txt"

    # Polkit check: non-root non-session user via systemd-run --uid=korsaktest
    local unit="korsak-polkit-check"
    stop_probe "$unit"
    vm_ssh "sudo systemd-run --unit='$unit' --uid=korsaktest --gid=users /usr/local/bin/korsak_vmprobe" >/dev/null
    PROBE_INV_ID=$(get_invocation_id "$unit")
    wait_probe_pattern "$unit" "EVENT=SENTINELS" 15
    fetch_probe_log "$unit" "$RUN_DIR/polkit-nonroot.probe.log" "$PROBE_INV_ID"
    vm_ssh "systemd-inhibit --list --no-pager" > "$RUN_DIR/polkit-nonroot.inhibit.txt"
    stop_probe "$unit"

    local nr_caps nr_delay nr_uid
    nr_caps=$(extract_field "$RUN_DIR/polkit-nonroot.probe.log" "READY" "caps")
    nr_delay=$(extract_field "$RUN_DIR/polkit-nonroot.probe.log" "READY" "cap_delay")
    nr_uid=$(extract_field "$RUN_DIR/polkit-nonroot.probe.log" "READY" "uid")
    record_result "ENV_POLKIT" "INFO" "nonroot_uid=${nr_uid} caps=${nr_caps} cap_delay=${nr_delay} log=$RUN_DIR/polkit-nonroot.probe.log"
}

run_s1() {
    echo "=== [S1] Suspend-to-RAM ==="
    enable_logind_debug
    local unit="korsak-probe-s1"
    start_probe "$unit"
    fetch_probe_log "$unit" "$RUN_DIR/s1.init.log"
    extract_sentinels "$RUN_DIR/s1.init.log"
    local pid inhib_pre
    pid=$(extract_field "$RUN_DIR/s1.init.log" "READY" "pid")
    inhib_pre=$(delay_count "$pid") || inhib_pre=-1

    local t0
    t0=$(guest_epoch)
    vm_ssh "sudo systemd-run --unit=korsak-trig-s1 --on-active=2 systemctl suspend" >/dev/null
    vm_qmp --timeout 45 wait-status suspended >/dev/null
    sleep 2

    local dump="$RUN_DIR/s1-mem.elf"
    vm_qmp --timeout 120 dump-memory "$dump" > "$RUN_DIR/s1.dump.json"
    local secret_cnt control_cnt
    secret_cnt=$(scan_file_count "$dump" "$SECRET_SENTINEL")
    control_cnt=$(scan_file_count "$dump" "$CONTROL_SENTINEL")

    vm_qmp wakeup >/dev/null
    vm_qmp --timeout 30 wait-status running >/dev/null
    wait_for_ssh 60
    wait_probe_pattern "$unit" "EVENT=RESUME_REFILLED cycle=1" 25 || true

    fetch_probe_log "$unit" "$RUN_DIR/s1.probe.log"
    fetch_logind_journal "$t0" "$RUN_DIR/s1.logind.json" "$RUN_DIR/s1.logind.txt"
    local inhib_post
    inhib_post=$(delay_count "$pid") || inhib_post=-1
    python3 "$SCRIPT_DIR/parse_timings.py" "$RUN_DIR/s1.probe.log" "$RUN_DIR/s1.logind.json" > "$RUN_DIR/s1.timings.json"
    stop_probe "$unit"

    local res all_zero ctrl_ok
    res=$(extract_field "$RUN_DIR/s1.probe.log" "RESUME_ENTER" "result")
    all_zero=$(extract_field "$RUN_DIR/s1.probe.log" "RESUME_ENTER" "all_zero")
    ctrl_ok=$(extract_field "$RUN_DIR/s1.probe.log" "RESUME_ENTER" "control_intact")

    if [[ "$secret_cnt" == "0" && "$control_cnt" -gt 0 && "$res" == "OK" && "$all_zero" == "1" && "$ctrl_ok" == "1" && "$inhib_pre" -ge 1 && "$inhib_post" -ge 1 ]]; then
        record_result "S1" "PASS" "secret_hits=${secret_cnt} control_hits=${control_cnt} result=${res} all_zero=${all_zero} inhib=${inhib_pre}->${inhib_post} dump=${dump} log=$RUN_DIR/s1.probe.log"
    else
        record_result "S1" "FAIL" "secret_hits=${secret_cnt} control_hits=${control_cnt} result=${res} all_zero=${all_zero} ctrl_ok=${ctrl_ok} inhib=${inhib_pre}->${inhib_post} dump=${dump} log=$RUN_DIR/s1.probe.log"
    fi
}

run_s2() {
    if ! vm_ssh "grep -E '(^|[[:space:]])hibernate=nocompress([[:space:]]|$)' /proc/cmdline" >/dev/null; then
        record_result "S2" "INCONCLUSIVE" "hibernate=nocompress missing"
        return
    fi
    echo "=== [S2] Hibernate ==="
    enable_logind_debug
    local unit="korsak-probe-s2"
    start_probe "$unit"
    fetch_probe_log "$unit" "$RUN_DIR/s2.init.log"
    extract_sentinels "$RUN_DIR/s2.init.log"
    local pid_pre boot_id_pre
    pid_pre=$(extract_field "$RUN_DIR/s2.init.log" "READY" "pid")
    boot_id_pre=$(vm_ssh "cat /proc/sys/kernel/random/boot_id")

    local t0
    t0=$(guest_epoch)
    vm_ssh "sudo systemd-run --unit=korsak-trig-s2 --on-active=2 systemctl hibernate" >/dev/null
    wait_for_vm_exit 120

    local secret_cnt control_cnt
    secret_cnt=$(scan_file_count "$SWAP_DISK" "$SECRET_SENTINEL")
    control_cnt=$(scan_file_count "$SWAP_DISK" "$CONTROL_SENTINEL")

    "$SCRIPT_DIR/vm.sh" start >/dev/null
    wait_for_ssh 120
    wait_probe_pattern "$unit" "EVENT=RESUME_REFILLED cycle=1" 30 || true

    local boot_id_post pid_post hib_exit inhib_post
    boot_id_post=$(vm_ssh "cat /proc/sys/kernel/random/boot_id")
    pid_post=$(vm_ssh "systemctl show -p MainPID --value '$unit'" || echo "0")
    hib_exit=$(vm_ssh "sudo dmesg | grep -c 'hibernation exit'" || true)
    inhib_post=$(delay_count "$pid_pre") || inhib_post=-1

    fetch_probe_log "$unit" "$RUN_DIR/s2.probe.log"
    fetch_logind_journal "$t0" "$RUN_DIR/s2.logind.json" "$RUN_DIR/s2.logind.txt"
    python3 "$SCRIPT_DIR/parse_timings.py" "$RUN_DIR/s2.probe.log" "$RUN_DIR/s2.logind.json" > "$RUN_DIR/s2.timings.json"
    stop_probe "$unit"

    local res all_zero ctrl_ok
    res=$(extract_field "$RUN_DIR/s2.probe.log" "RESUME_ENTER" "result")
    all_zero=$(extract_field "$RUN_DIR/s2.probe.log" "RESUME_ENTER" "all_zero")
    ctrl_ok=$(extract_field "$RUN_DIR/s2.probe.log" "RESUME_ENTER" "control_intact")

    if [[ "$secret_cnt" == "0" && "$control_cnt" -ge 2000 && "$boot_id_pre" == "$boot_id_post" && "$pid_pre" == "$pid_post" && "$res" == "OK" && "$all_zero" == "1" && "$ctrl_ok" == "1" && "$inhib_post" -ge 1 ]]; then
        record_result "S2" "PASS" "swap_secret_hits=${secret_cnt} swap_control_hits=${control_cnt} pid=${pid_pre}==${pid_post} same_boot_id=1 hib_dmesg=${hib_exit} result=${res} all_zero=${all_zero} swap=${SWAP_DISK} log=$RUN_DIR/s2.probe.log"
    else
        record_result "S2" "FAIL" "swap_secret_hits=${secret_cnt} swap_control_hits=${control_cnt} pid=${pid_pre}/${pid_post} boot_id=${boot_id_pre}/${boot_id_post} hib_dmesg=${hib_exit} result=${res} all_zero=${all_zero} inhib_post=${inhib_post} log=$RUN_DIR/s2.probe.log"
    fi
}

run_s3() {
    echo "=== [S3] Repeated suspend cycles (10x S1 back-to-back) ==="
    enable_logind_debug
    local unit="korsak-probe-s3"
    if ! start_probe "$unit" --require-all-caps; then
        record_result "S3" "FAIL" "probe failed to start with required capabilities"
        stop_probe "$unit"
        return
    fi
    fetch_probe_log "$unit" "$RUN_DIR/s3.init.log"
    extract_sentinels "$RUN_DIR/s3.init.log"
    local pid_pre
    pid_pre=$(extract_field "$RUN_DIR/s3.init.log" "READY" "pid")
    if ! ready_for_sleep "$RUN_DIR/s3.init.log" "$pid_pre"; then
        record_result "S3" "FAIL" "missing capabilities or delay inhibitor"
        stop_probe "$unit"
        return
    fi

    local t0 ok_cycles=0 total_secret=0 min_ctrl=999999999
    t0=$(guest_epoch)
    local dump="$RUN_DIR/s3-latest-mem.elf"

    for c in $(seq 1 10); do
        vm_ssh "sudo systemd-run --unit=korsak-trig-s3-${c} --on-active=1 systemctl suspend" >/dev/null
        vm_qmp --timeout 45 wait-status suspended >/dev/null
        vm_qmp --timeout 120 dump-memory "$dump" >/dev/null
        local sc cc
        sc=$(scan_file_count "$dump" "$SECRET_SENTINEL")
        cc=$(scan_file_count "$dump" "$CONTROL_SENTINEL")
        total_secret=$((total_secret + sc))
        if (( cc < min_ctrl )); then min_ctrl=$cc; fi

        vm_qmp wakeup >/dev/null
        vm_qmp --timeout 30 wait-status running >/dev/null
        wait_for_ssh 60
        wait_probe_pattern "$unit" "EVENT=RESUME_REFILLED cycle=${c}" 25 || true

        local line
        line=$(vm_ssh "sudo journalctl _SYSTEMD_INVOCATION_ID='$PROBE_INV_ID' -o cat --no-pager" | grep "EVENT=RESUME_ENTER cycle=${c} " | tail -n 1 || true)
        echo "  [S3 cycle $c/10] secret_hits=$sc control_hits=$cc $line"
        if [[ "$sc" == 0 && "$cc" -gt 0 && "$line" == *" result=OK "* &&
              "$line" == *" all_zero=1 "* && "$line" == *" control_intact=1 "* &&
              "$line" == *" caps=0xf "* && "$(delay_count "$pid_pre")" == 1 ]]; then
            ok_cycles=$((ok_cycles + 1))
        fi
    done

    local pid_post
    pid_post=$(vm_ssh "systemctl show -p MainPID --value '$unit'" || echo "0")
    fetch_probe_log "$unit" "$RUN_DIR/s3.probe.log"
    fetch_logind_journal "$t0" "$RUN_DIR/s3.logind.json" "$RUN_DIR/s3.logind.txt"
    stop_probe "$unit"

    python3 "$SCRIPT_DIR/parse_timings.py" "$RUN_DIR/s3.probe.log" "$RUN_DIR/s3.logind.json" > "$RUN_DIR/s3.timings.json"
    if [[ "$ok_cycles" == "10" && "$total_secret" == "0" && "$min_ctrl" -gt 0 && "$pid_pre" == "$pid_post" ]]; then
        record_result "S3" "PASS" "ok_cycles=10/10 total_secret_hits=${total_secret} min_control_hits=${min_ctrl} pid=${pid_pre} dump=${dump} log=$RUN_DIR/s3.probe.log"
    else
        record_result "S3" "FAIL" "ok_cycles=${ok_cycles}/10 total_secret_hits=${total_secret} min_control_hits=${min_ctrl} pid=${pid_pre}/${pid_post} log=$RUN_DIR/s3.probe.log"
    fi
}

run_s4() {
    echo "=== [S4] Deadline overrun (InhibitDelayMaxSec=2, slow_ms=4000) ==="
    # Use zz- prefix so our drop-in sorts lexically AFTER Ubuntu's
    # /usr/lib/systemd/logind.conf.d/unattended-upgrades-logind-maxdelay.conf
    vm_ssh "sudo mkdir -p /etc/systemd/logind.conf.d && printf '[Login]\nInhibitDelayMaxSec=2\n' | sudo tee /etc/systemd/logind.conf.d/zz-korsak-test.conf >/dev/null && sudo systemctl restart systemd-logind"
    sleep 1
    enable_logind_debug
    local delay_val
    delay_val=$(vm_ssh "busctl get-property org.freedesktop.login1 /org/freedesktop/login1 org.freedesktop.login1.Manager InhibitDelayMaxUSec")
    echo "  Configured InhibitDelayMaxUSec: $delay_val"
    if [[ "$delay_val" != "t 2000000" ]]; then
        echo "ERROR: Expected InhibitDelayMaxUSec 't 2000000', got '$delay_val'" >&2
        vm_ssh "sudo rm -f /etc/systemd/logind.conf.d/zz-korsak-test.conf && sudo systemctl restart systemd-logind" || true
        record_result "S4" "FAIL" "inhibit_delay_not_applied=$delay_val"
        return 0
    fi

    local unit="korsak-probe-s4"
    start_probe "$unit" --slow-ms 4000
    fetch_probe_log "$unit" "$RUN_DIR/s4.init.log"
    extract_sentinels "$RUN_DIR/s4.init.log"

    local t0
    t0=$(guest_epoch)
    vm_ssh "sudo systemd-run --unit=korsak-trig-s4 --on-active=2 systemctl suspend" >/dev/null
    vm_qmp --timeout 45 wait-status suspended >/dev/null
    sleep 2

    local dump="$RUN_DIR/s4-mem.elf"
    vm_qmp --timeout 120 dump-memory "$dump" > "$RUN_DIR/s4.dump.json"
    local secret_cnt control_cnt
    secret_cnt=$(scan_file_count "$dump" "$SECRET_SENTINEL")
    control_cnt=$(scan_file_count "$dump" "$CONTROL_SENTINEL")

    vm_qmp wakeup >/dev/null
    vm_qmp --timeout 30 wait-status running >/dev/null
    wait_for_ssh 60
    wait_probe_pattern "$unit" "EVENT=RESUME_ENTER cycle=1" 25 || true
    sleep 1

    fetch_probe_log "$unit" "$RUN_DIR/s4.probe.log"
    fetch_logind_journal "$t0" "$RUN_DIR/s4.logind.json" "$RUN_DIR/s4.logind.txt"
    stop_probe "$unit"

    # Restore default InhibitDelayMaxSec
    vm_ssh "sudo rm -f /etc/systemd/logind.conf.d/zz-korsak-test.conf && sudo systemctl restart systemd-logind"
    sleep 1
    enable_logind_debug

    local res q_ret timeout_ms all_zero
    res=$(extract_field "$RUN_DIR/s4.probe.log" "RESUME_ENTER" "result")
    all_zero=$(extract_field "$RUN_DIR/s4.probe.log" "RESUME_ENTER" "all_zero")
    q_ret=$(extract_field "$RUN_DIR/s4.probe.log" "QUIESCE_RETURN" "return")
    timeout_ms=$(extract_field "$RUN_DIR/s4.probe.log" "QUIESCE_ENTER" "timeout_ms")

    if [[ "$secret_cnt" -gt 0 && "$control_cnt" -gt 0 && "$res" == "FAILED" && "$q_ret" == "true" && "$all_zero" == "1" ]]; then
        record_result "S4" "PASS" "secret_hits=${secret_cnt}(expected_leak) control_hits=${control_cnt} timeout_ms=${timeout_ms} q_ret=${q_ret} result=${res} all_zero=${all_zero} dump=${dump} log=$RUN_DIR/s4.probe.log"
    else
        record_result "S4" "FAIL" "secret_hits=${secret_cnt} control_hits=${control_cnt} timeout_ms=${timeout_ms} q_ret=${q_ret} result=${res} all_zero=${all_zero} dump=${dump} log=$RUN_DIR/s4.probe.log"
    fi
}

run_s5() {
    echo "=== [S5] Logind bypass (direct /sys/power/state write, D14) ==="
    enable_logind_debug
    local unit="korsak-probe-s5"
    start_probe "$unit" --poll-ms 500
    fetch_probe_log "$unit" "$RUN_DIR/s5.init.log"
    extract_sentinels "$RUN_DIR/s5.init.log"
    local pid
    pid=$(extract_field "$RUN_DIR/s5.init.log" "READY" "pid")

    local t0
    t0=$(guest_epoch)
    vm_ssh "sudo systemd-run --unit=korsak-trig-s5 --on-active=2 /bin/sh -c 'echo mem > /sys/power/state'" >/dev/null
    vm_qmp --timeout 45 wait-status suspended >/dev/null
    sleep 3

    vm_qmp wakeup >/dev/null
    vm_qmp --timeout 30 wait-status running >/dev/null
    wait_for_ssh 60
    wait_probe_pattern "$unit" "EVENT=POLL_SANITIZE last_sanitize=UNKNOWN" 15 || true
    vm_ssh "sudo kill -USR1 '$pid' 2>/dev/null || true"
    sleep 0.5

    fetch_probe_log "$unit" "$RUN_DIR/s5.probe.log"
    fetch_logind_journal "$t0" "$RUN_DIR/s5.logind.json" "$RUN_DIR/s5.logind.txt"
    stop_probe "$unit"

    local q_cnt r_cnt poll_unk
    q_cnt=$(grep -c "EVENT=QUIESCE_ENTER" "$RUN_DIR/s5.probe.log" || true)
    r_cnt=$(grep -c "EVENT=RESUME_ENTER" "$RUN_DIR/s5.probe.log" || true)
    poll_unk=$(grep -c "EVENT=POLL_SANITIZE last_sanitize=UNKNOWN" "$RUN_DIR/s5.probe.log" || true)
    local bmm
    bmm=$(extract_field "$RUN_DIR/s5.probe.log" "POLL_SANITIZE" "boot_minus_mono_ms")

    if [[ "$q_cnt" == "0" && "$r_cnt" == "0" && "$poll_unk" -ge 1 ]]; then
        record_result "S5" "PASS" "quiesce_cb=${q_cnt} resume_cb=${r_cnt} poll_unknown=${poll_unk} boot_minus_mono_ms=${bmm} log=$RUN_DIR/s5.probe.log"
    else
        record_result "S5" "FAIL" "quiesce_cb=${q_cnt} resume_cb=${r_cnt} poll_unknown=${poll_unk} boot_minus_mono_ms=${bmm} log=$RUN_DIR/s5.probe.log"
    fi
}

run_s6() {
    echo "=== [S6] Quiesce refusal ==="
    enable_logind_debug
    local unit="korsak-probe-s6"
    start_probe "$unit" --refuse
    fetch_probe_log "$unit" "$RUN_DIR/s6.init.log"
    extract_sentinels "$RUN_DIR/s6.init.log"

    local t0
    t0=$(guest_epoch)
    vm_ssh "sudo systemd-run --unit=korsak-trig-s6 --on-active=2 systemctl suspend" >/dev/null
    vm_qmp --timeout 45 wait-status suspended >/dev/null
    sleep 1

    local dump="$RUN_DIR/s6-mem.elf"
    vm_qmp --timeout 120 dump-memory "$dump" > "$RUN_DIR/s6.dump.json"
    local secret_cnt control_cnt
    secret_cnt=$(scan_file_count "$dump" "$SECRET_SENTINEL")
    control_cnt=$(scan_file_count "$dump" "$CONTROL_SENTINEL")

    vm_qmp wakeup >/dev/null
    vm_qmp --timeout 30 wait-status running >/dev/null
    wait_for_ssh 60
    wait_probe_pattern "$unit" "EVENT=RESUME_ENTER cycle=1" 25 || true

    fetch_probe_log "$unit" "$RUN_DIR/s6.probe.log"
    fetch_logind_journal "$t0" "$RUN_DIR/s6.logind.json" "$RUN_DIR/s6.logind.txt"
    stop_probe "$unit"

    local res q_ret all_zero sec_intact
    res=$(extract_field "$RUN_DIR/s6.probe.log" "RESUME_ENTER" "result")
    all_zero=$(extract_field "$RUN_DIR/s6.probe.log" "RESUME_ENTER" "all_zero")
    sec_intact=$(extract_field "$RUN_DIR/s6.probe.log" "RESUME_ENTER" "secret_intact")
    q_ret=$(extract_field "$RUN_DIR/s6.probe.log" "QUIESCE_RETURN" "return")

    if [[ "$secret_cnt" -gt 0 && "$control_cnt" -gt 0 && "$q_ret" == "false" && "$res" == "FAILED" && "$all_zero" == "0" && "$sec_intact" == "1" ]]; then
        record_result "S6" "PASS" "secret_hits=${secret_cnt} control_hits=${control_cnt} q_ret=${q_ret} result=${res} all_zero=${all_zero} secret_intact=${sec_intact} dump=${dump} log=$RUN_DIR/s6.probe.log"
    else
        record_result "S6" "FAIL" "secret_hits=${secret_cnt} control_hits=${control_cnt} q_ret=${q_ret} result=${res} all_zero=${all_zero} secret_intact=${sec_intact} dump=${dump} log=$RUN_DIR/s6.probe.log"
    fi
}

run_s7() {
    if ! vm_ssh "grep -E '(^|[[:space:]])hibernate=nocompress([[:space:]]|$)' /proc/cmdline" >/dev/null; then
        record_result "S7" "INCONCLUSIVE" "hibernate=nocompress missing"
        return
    fi
    echo "=== [S7] Suspend-then-hibernate ==="
    enable_logind_debug
    # Disable QEMU rtc_cmos (00:04) wakeup during S7 because its 1-second
    # truncation can wake slightly before CLOCK_BOOTTIME_ALARM expires; we
    # instead trigger the wake via QMP once HibernateDelaySec=5s has elapsed.
    rtc_original=$(vm_ssh "cat /sys/bus/pnp/devices/00:04/power/wakeup")
    [[ "$rtc_original" == enabled || "$rtc_original" == disabled ]]
    vm_ssh "echo disabled | sudo tee /sys/bus/pnp/devices/00:04/power/wakeup >/dev/null && sudo mkdir -p /etc/systemd/sleep.conf.d && printf '[Sleep]\nHibernateDelaySec=5s\n' | sudo tee /etc/systemd/sleep.conf.d/zz-korsak-s7.conf >/dev/null"

    local unit="korsak-probe-s7"
    if ! start_probe "$unit" --require-all-caps; then
        record_result "S7" "FAIL" "probe failed to start with required capabilities"
        stop_probe "$unit"
        cleanup_guest_overrides
        return
    fi
    fetch_probe_log "$unit" "$RUN_DIR/s7.init.log"
    extract_sentinels "$RUN_DIR/s7.init.log"
    local pid_pre boot_id_pre
    pid_pre=$(extract_field "$RUN_DIR/s7.init.log" "READY" "pid")
    if ! ready_for_sleep "$RUN_DIR/s7.init.log" "$pid_pre"; then
        record_result "S7" "FAIL" "missing capabilities or delay inhibitor"
        stop_probe "$unit"
        cleanup_guest_overrides
        return
    fi
    boot_id_pre=$(vm_ssh "cat /proc/sys/kernel/random/boot_id")

    local t0
    t0=$(guest_epoch)
    vm_ssh "sudo systemd-run --unit=korsak-trig-s7 --on-active=2 systemctl suspend-then-hibernate" >/dev/null
    vm_qmp --timeout 45 wait-status suspended >/dev/null
    echo "  Guest entered S3; dumping S3 memory and waiting past HibernateDelaySec=5s..."

    local s3_dump="$RUN_DIR/s7-s3-mem.elf"
    local t_s3_start
    t_s3_start=$(date +%s)
    vm_qmp --timeout 120 dump-memory "$s3_dump" > "$RUN_DIR/s7-s3.dump.json"
    local s3_secret_cnt s3_control_cnt
    s3_secret_cnt=$(scan_file_count "$s3_dump" "$SECRET_SENTINEL")
    s3_control_cnt=$(scan_file_count "$s3_dump" "$CONTROL_SENTINEL")

    # Ensure at least 7s have elapsed in S3 so CLOCK_BOOTTIME_ALARM timerfd is expired
    local elapsed=$(( $(date +%s) - t_s3_start ))
    if (( elapsed < 7 )); then
        sleep $(( 7 - elapsed ))
    fi

    echo "  Waking guest from S3 to trigger S3->S4 hibernate transition..."
    vm_qmp wakeup >/dev/null

    if ! wait_for_vm_exit 90; then
        echo "  WARNING: Guest did not hibernate/poweroff after S3 wakeup" >&2
        wait_for_ssh 60 || true
        vm_ssh "sudo rm -f /etc/systemd/sleep.conf.d/zz-korsak-s7.conf; echo '$rtc_original' | sudo tee /sys/bus/pnp/devices/00:04/power/wakeup >/dev/null" >/dev/null 2>&1 || true
        fetch_probe_log "$unit" "$RUN_DIR/s7.probe.log" || true
        fetch_logind_journal "$t0" "$RUN_DIR/s7.logind.json" "$RUN_DIR/s7.logind.txt" || true
        stop_probe "$unit"
        record_result "S7" "FAIL" "guest_did_not_transition_s3_to_s4 s3_secret_hits=${s3_secret_cnt} log=$RUN_DIR/s7.probe.log"
        return 0
    fi

    local swap_secret_cnt swap_control_cnt
    swap_secret_cnt=$(scan_file_count "$SWAP_DISK" "$SECRET_SENTINEL")
    swap_control_cnt=$(scan_file_count "$SWAP_DISK" "$CONTROL_SENTINEL")

    "$SCRIPT_DIR/vm.sh" start >/dev/null
    wait_for_ssh 120
    wait_probe_pattern "$unit" "EVENT=RESUME_REFILLED cycle=1" 30 || true

    local boot_id_post pid_post
    boot_id_post=$(vm_ssh "cat /proc/sys/kernel/random/boot_id")
    pid_post=$(vm_ssh "systemctl show -p MainPID --value '$unit'" || echo "0")

    local s7_delay
    s7_delay=$(delay_count "$pid_pre") || s7_delay=-1
    fetch_probe_log "$unit" "$RUN_DIR/s7.probe.log"
    fetch_logind_journal "$t0" "$RUN_DIR/s7.logind.json" "$RUN_DIR/s7.logind.txt"
    python3 "$SCRIPT_DIR/parse_timings.py" "$RUN_DIR/s7.probe.log" "$RUN_DIR/s7.logind.json" > "$RUN_DIR/s7.timings.json"
    vm_ssh "sudo rm -f /etc/systemd/sleep.conf.d/zz-korsak-s7.conf; echo '$rtc_original' | sudo tee /sys/bus/pnp/devices/00:04/power/wakeup >/dev/null"
    stop_probe "$unit"

    local res all_zero q_cnt r_cnt
    res=$(extract_field "$RUN_DIR/s7.probe.log" "RESUME_ENTER" "result")
    all_zero=$(extract_field "$RUN_DIR/s7.probe.log" "RESUME_ENTER" "all_zero")
    q_cnt=$(grep -c "EVENT=QUIESCE_ENTER" "$RUN_DIR/s7.probe.log" || true)
    r_cnt=$(grep -c "EVENT=RESUME_ENTER" "$RUN_DIR/s7.probe.log" || true)

    if [[ "$s3_secret_cnt" == "0" && "$s3_control_cnt" -gt 0 && "$swap_secret_cnt" == "0" && "$swap_control_cnt" -ge 2000 &&
          "$(extract_field "$RUN_DIR/s7.probe.log" RESUME_ENTER control_intact)" == 1 &&
          "$(extract_field "$RUN_DIR/s7.probe.log" RESUME_ENTER caps)" == 0xf && "$s7_delay" == 1 && "$boot_id_pre" == "$boot_id_post" && "$pid_pre" == "$pid_post" && "$res" == "OK" && "$all_zero" == "1" &&
          "$q_cnt" == "1" && "$r_cnt" == "1" ]]; then
        record_result "S7" "PASS" "s3_secret_hits=${s3_secret_cnt} s3_control_hits=${s3_control_cnt} swap_secret_hits=${swap_secret_cnt} swap_control_hits=${swap_control_cnt} pid=${pid_pre}==${pid_post} q_cnt=${q_cnt} r_cnt=${r_cnt} result=${res} all_zero=${all_zero} s3_dump=${s3_dump} swap=${SWAP_DISK} log=$RUN_DIR/s7.probe.log"
    else
        record_result "S7" "FAIL" "s3_secret_hits=${s3_secret_cnt} s3_control_hits=${s3_control_cnt} swap_secret_hits=${swap_secret_cnt} swap_control_hits=${swap_control_cnt} pid=${pid_pre}/${pid_post} boot_id=${boot_id_pre}/${boot_id_post} q_cnt=${q_cnt} r_cnt=${r_cnt} result=${res} all_zero=${all_zero} log=$RUN_DIR/s7.probe.log"
    fi
}

run_s8() {
    echo "=== [S8] App lock across a real suspend (korsak_notify) ==="
    enable_logind_debug
    local unit="korsak-probe-s8"
    start_probe "$unit"
    fetch_probe_log "$unit" "$RUN_DIR/s8.init.log"
    extract_sentinels "$RUN_DIR/s8.init.log"
    local pid inhib_pre
    pid=$(extract_field "$RUN_DIR/s8.init.log" "READY" "pid")
    inhib_pre=$(delay_count "$pid") || inhib_pre=-1

    # 1. Probe calls korsak_notify(SUSPEND) -> wipes memory and acquires APP_HOLD.
    vm_ssh "sudo kill -USR2 '$pid'"
    wait_probe_pattern "$unit" "EVENT=APP_NOTIFY_SUSPEND" 15 || true
    fetch_probe_log "$unit" "$RUN_DIR/s8.locked.log"
    local app_susp_st app_alloc_st app_susp_res app_delay_locked
    app_susp_st=$(extract_field "$RUN_DIR/s8.locked.log" "APP_NOTIFY_SUSPEND" "status")
    app_alloc_st=$(extract_field "$RUN_DIR/s8.locked.log" "APP_NOTIFY_SUSPEND" "alloc_status")
    app_susp_res=$(extract_field "$RUN_DIR/s8.locked.log" "APP_NOTIFY_SUSPEND" "last_sanitize")
    app_delay_locked=$(extract_field "$RUN_DIR/s8.locked.log" "APP_NOTIFY_SUSPEND" "cap_delay")

    # 2. Trigger a real systemctl suspend while APP_HOLD is active.
    local t0
    t0=$(guest_epoch)
    vm_ssh "sudo systemd-run --unit=korsak-trig-s8 --on-active=2 systemctl suspend" >/dev/null
    vm_qmp --timeout 45 wait-status suspended >/dev/null
    sleep 2

    # 3. Dump guest RAM while suspended: secret must be 0, control > 0.
    local dump="$RUN_DIR/s8-mem.elf"
    vm_qmp --timeout 120 dump-memory "$dump" > "$RUN_DIR/s8.dump.json"
    local secret_cnt control_cnt
    secret_cnt=$(scan_file_count "$dump" "$SECRET_SENTINEL")
    control_cnt=$(scan_file_count "$dump" "$CONTROL_SENTINEL")

    # 4. Wake guest: logind sends PrepareForSleep(false), inhibitor re-arms,
    #    but on_resume MUST NOT have fired yet because APP_HOLD is still active.
    vm_qmp wakeup >/dev/null
    vm_qmp --timeout 30 wait-status running >/dev/null
    wait_for_ssh 60

    local inhib_after_wake=0
    local wake_deadline=$(( $(date +%s) + 15 ))
    while (( $(date +%s) < wake_deadline )); do
        inhib_after_wake=$(delay_count "$pid") || { inhib_after_wake=-1; break; }
        if (( inhib_after_wake >= 1 )); then
            break
        fi
        sleep 0.3
    done
    sleep 1
    fetch_probe_log "$unit" "$RUN_DIR/s8.postwake.log"
    local resume_before_unlock quiesce_before_unlock
    resume_before_unlock=$(grep -c "EVENT=RESUME_ENTER" "$RUN_DIR/s8.postwake.log" || true)
    quiesce_before_unlock=$(grep -c "EVENT=QUIESCE_ENTER" "$RUN_DIR/s8.postwake.log" || true)

    # 5. Now probe calls korsak_notify(RESUME) -> releases APP_HOLD -> on_resume(OK).
    vm_ssh "sudo kill -HUP '$pid'"
    wait_probe_pattern "$unit" "EVENT=APP_NOTIFY_RESUME" 15 || true
    wait_probe_pattern "$unit" "EVENT=RESUME_REFILLED cycle=1" 15 || true

    fetch_probe_log "$unit" "$RUN_DIR/s8.probe.log"
    fetch_logind_journal "$t0" "$RUN_DIR/s8.logind.json" "$RUN_DIR/s8.logind.txt"
    python3 "$SCRIPT_DIR/parse_timings.py" "$RUN_DIR/s8.probe.log" "$RUN_DIR/s8.logind.json" > "$RUN_DIR/s8.timings.json"
    stop_probe "$unit"

    local app_res_st res all_zero ctrl_ok q_cnt r_cnt inhib_rel_ms delay_timeout_cnt
    app_res_st=$(extract_field "$RUN_DIR/s8.probe.log" "APP_NOTIFY_RESUME" "status")
    res=$(extract_field "$RUN_DIR/s8.probe.log" "RESUME_ENTER" "result")
    all_zero=$(extract_field "$RUN_DIR/s8.probe.log" "RESUME_ENTER" "all_zero")
    ctrl_ok=$(extract_field "$RUN_DIR/s8.probe.log" "RESUME_ENTER" "control_intact")
    q_cnt=$(grep -c "EVENT=QUIESCE_ENTER" "$RUN_DIR/s8.probe.log" || true)
    r_cnt=$(grep -c "EVENT=RESUME_ENTER" "$RUN_DIR/s8.probe.log" || true)
    inhib_rel_ms=$(python3 -c "import json,sys; d=json.load(open(sys.argv[1])); v=d.get('total_will_sleep_to_inhib_release_ms'); print('' if v is None else v)" "$RUN_DIR/s8.timings.json")
    delay_timeout_cnt=$(grep -Ec "Delay lock is active.*timed out|timed out.*delay" "$RUN_DIR/s8.logind.txt" || true)

    local fast_release=0
    if [[ -n "$inhib_rel_ms" ]] && python3 -c "import sys; sys.exit(0 if float(sys.argv[1]) < 1000.0 else 1)" "$inhib_rel_ms"; then
        fast_release=1
    fi

    if [[ "$app_susp_st" == "0" && "$app_alloc_st" == "4" && "$app_susp_res" == "OK" && \
          "$app_delay_locked" == "1" && "$inhib_pre" -ge 1 && \
          "$fast_release" == "1" && "$delay_timeout_cnt" == "0" && \
          "$secret_cnt" == "0" && "$control_cnt" -gt 0 && \
          "$inhib_after_wake" -ge 1 && "$resume_before_unlock" == "0" && "$quiesce_before_unlock" == "1" && \
          "$app_res_st" == "0" && "$res" == "OK" && "$all_zero" == "1" && "$ctrl_ok" == "1" && \
          "$q_cnt" == "1" && "$r_cnt" == "1" ]]; then
        record_result "S8" "PASS" "secret_hits=${secret_cnt} control_hits=${control_cnt} inhib_release_ms=${inhib_rel_ms} delay_timeouts=${delay_timeout_cnt} pre_unlock_resumes=${resume_before_unlock} inhib=${inhib_pre}->${inhib_after_wake} q_cnt=${q_cnt} r_cnt=${r_cnt} result=${res} all_zero=${all_zero} dump=${dump} log=$RUN_DIR/s8.probe.log timings=$RUN_DIR/s8.timings.json"
    else
        record_result "S8" "FAIL" "app_susp=${app_susp_st}/${app_alloc_st}/${app_susp_res} secret_hits=${secret_cnt} control_hits=${control_cnt} inhib_release_ms=${inhib_rel_ms} delay_timeouts=${delay_timeout_cnt} pre_unlock_resumes=${resume_before_unlock} inhib=${inhib_pre}->${inhib_after_wake} q_cnt=${q_cnt} r_cnt=${r_cnt} app_res=${app_res_st} result=${res} all_zero=${all_zero} ctrl_ok=${ctrl_ok} log=$RUN_DIR/s8.probe.log"
    fi
}

run_s9() {
    echo "=== [S9] s2idle suspend ==="
    enable_logind_debug
    # Under s2idle QEMU stays "running" and system_wakeup does not apply.
    # Detect entry on the serial console (console loglevel raised to 7) and
    # wake with the ACPI power button: the SCI is a wakeup IRQ in s2idle and
    # the button driver drops the key press while suspended. The RTC alarm
    # cannot wake s2idle here: HPET legacy mode owns IRQ 8 and ICH9 raises no
    # RTC SCI while running. Restore deep and the loglevel on exit.
    local lvl
    lvl=$(vm_ssh "cut -f1 /proc/sys/kernel/printk")
    # shellcheck disable=SC2064  # expand $lvl now; it is local
    trap "vm_ssh 'echo deep | sudo tee /sys/power/mem_sleep; sudo dmesg -n $lvl' >/dev/null 2>&1 || true" EXIT
    vm_ssh "echo s2idle | sudo tee /sys/power/mem_sleep >/dev/null && sudo dmesg -n 7"

    local unit="korsak-probe-s9"
    start_probe "$unit"
    fetch_probe_log "$unit" "$RUN_DIR/s9.init.log"
    extract_sentinels "$RUN_DIR/s9.init.log"
    local pid
    pid=$(extract_field "$RUN_DIR/s9.init.log" READY pid)
    local inhib_pre
    inhib_pre=$(delay_count "$pid") || inhib_pre=-1

    local t0 con_off deadline
    t0=$(guest_epoch)
    con_off=$(( $(stat -c %s "$CONSOLE_LOG") + 1 ))
    vm_ssh "sudo systemd-run --unit=korsak-trig-s9 --on-active=2 systemctl suspend" >/dev/null
    deadline=$(( $(date +%s) + 45 ))
    until tail -c +"$con_off" "$CONSOLE_LOG" | grep -a 'PM: suspend entry (s2idle)' >/dev/null; do
        if (( $(date +%s) >= deadline )); then
            echo "ERROR: no 'PM: suspend entry (s2idle)' on $CONSOLE_LOG" >&2
            return 1
        fi
        sleep 0.5
    done
    sleep 2

    local dump="$RUN_DIR/s9-mem.elf"
    vm_qmp --timeout 120 dump-memory "$dump" > "$RUN_DIR/s9.dump.json"
    local secret_cnt control_cnt
    secret_cnt=$(scan_file_count "$dump" "$SECRET_SENTINEL")
    control_cnt=$(scan_file_count "$dump" "$CONTROL_SENTINEL")

    vm_qmp powerdown >/dev/null
    wait_for_ssh 60
    wait_probe_pattern "$unit" "EVENT=RESUME_REFILLED cycle=1" 25 || true
    tail -c +"$con_off" "$CONSOLE_LOG" > "$RUN_DIR/s9.console.log"

    fetch_probe_log "$unit" "$RUN_DIR/s9.probe.log"
    fetch_logind_journal "$t0" "$RUN_DIR/s9.logind.json" "$RUN_DIR/s9.logind.txt"
    local inhib_post wake_irq
    inhib_post=$(delay_count "$pid") || inhib_post=-1
    wake_irq=$(vm_ssh "cat /sys/power/pm_wakeup_irq" || echo none)
    wake_irq+=":$(vm_ssh "cat /proc/interrupts" | awk -v i="${wake_irq}:" '$1 == i { print $NF }')"
    python3 "$SCRIPT_DIR/parse_timings.py" "$RUN_DIR/s9.probe.log" "$RUN_DIR/s9.logind.json" > "$RUN_DIR/s9.timings.json"
    stop_probe "$unit"
    vm_ssh "echo deep | sudo tee /sys/power/mem_sleep >/dev/null && sudo dmesg -n $lvl"
    trap - EXIT

    local res all_zero ctrl_ok s2idle_cnt pwrkey_cnt
    res=$(extract_field "$RUN_DIR/s9.probe.log" "RESUME_ENTER" "result")
    all_zero=$(extract_field "$RUN_DIR/s9.probe.log" "RESUME_ENTER" "all_zero")
    ctrl_ok=$(extract_field "$RUN_DIR/s9.probe.log" "RESUME_ENTER" "control_intact")
    s2idle_cnt=$(grep -ac 'PM: suspend entry (s2idle)' "$RUN_DIR/s9.console.log" || true)
    pwrkey_cnt=$(grep -c 'Power key pressed' "$RUN_DIR/s9.logind.txt" || true)
    local details="secret_hits=${secret_cnt} control_hits=${control_cnt} result=${res} all_zero=${all_zero} ctrl_ok=${ctrl_ok} inhib=${inhib_pre}->${inhib_post} s2idle_entries=${s2idle_cnt} wake_irq=${wake_irq} power_key_events=${pwrkey_cnt} dump=${dump} log=$RUN_DIR/s9.probe.log console=$RUN_DIR/s9.console.log"

    if [[ "$secret_cnt" == "0" && "$control_cnt" -gt 0 && "$res" == "OK" && "$all_zero" == "1" && "$ctrl_ok" == "1" && "$inhib_pre" -ge 1 && "$inhib_post" -ge 1 && "$s2idle_cnt" -ge 1 && "$pwrkey_cnt" == "0" ]]; then
        record_result "S9" "PASS" "$details"
    else
        record_result "S9" "FAIL" "$details"
    fi
}

set -E
trap cleanup_guest_overrides ERR
trap 'cleanup_guest_overrides; exit 1' INT TERM HUP

if ! vm_is_running; then
    "$SCRIPT_DIR/vm.sh" start
    wait_for_ssh 120
fi

SCENARIOS=("$@")
if [[ ${#SCENARIOS[@]} -eq 0 ]]; then
    SCENARIOS=(all)
fi

for sc in "${SCENARIOS[@]}"; do
    case "$sc" in
        all)
            run_env_and_polkit
            run_s1
            run_s2
            run_s3
            run_s4
            run_s5
            run_s6
            run_s7
            run_s8
            run_s9
            ;;
        env|polkit) run_env_and_polkit ;;
        s1|S1) run_s1 ;;
        s2|S2) run_s2 ;;
        s3|S3) run_s3 ;;
        s4|S4) run_s4 ;;
        s5|S5) run_s5 ;;
        s6|S6) run_s6 ;;
        s7|S7) run_s7 ;;
        s8|S8) run_s8 ;;
        s9|S9) run_s9 ;;
        *)
            echo "Unknown scenario: $sc (use: all, env, s1..s9)" >&2
            exit 2
            ;;
    esac
done

echo ""
echo "=== SUMMARY ($RUN_DIR) ==="
cat "$RESULTS_FILE"
if (( FAILURES > 0 )); then
    echo "FAILED scenarios: $FAILURES" >&2
    exit 1
fi
