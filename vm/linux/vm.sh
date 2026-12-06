#!/usr/bin/env bash
# Lifecycle manager for the Korsak Linux QEMU/KVM guest.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "$SCRIPT_DIR/common.sh"

start_vm() {
    if vm_is_running; then
        echo "VM already running (pid $(cat "$PID_FILE"))"
        return 0
    fi
    if [[ ! -f "$ROOT_DISK" || ! -f "$SWAP_DISK" ]]; then
        echo "ERROR: Disks not found under $VM_DIR. Run vm/linux/setup.sh first." >&2
        exit 1
    fi
    rm -f "$QMP_SOCK" "$PID_FILE"

    local cdrom_args=()
    if [[ -f "$SEED_ISO" ]]; then
        cdrom_args=(-drive "file=$SEED_ISO,media=cdrom,readonly=on")
    fi

    local fw_args=()
    if [[ "${KORSAK_VM_FIRMWARE:-ovmf}" == "ovmf" && -f "$OVMF_CODE" ]]; then
        if [[ ! -f "$OVMF_VARS" ]]; then
            cp "$OVMF_VARS_TEMPLATE" "$OVMF_VARS"
        fi
        fw_args=(
            -drive "if=pflash,format=raw,readonly=on,file=$OVMF_CODE"
            -drive "if=pflash,format=raw,file=$OVMF_VARS"
        )
    fi

    # Append a boot marker to console log so restarts are easy to inspect.
    printf '\n===== QEMU BOOT %s =====\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" >> "$CONSOLE_LOG"

    qemu-system-x86_64 \
        -name korsak-linux-test \
        -machine q35,accel=kvm \
        -cpu host \
        -smp "$VM_CPUS" \
        -m "$VM_MEM_MB" \
        -global ICH9-LPC.disable_s3=0 \
        -global ICH9-LPC.disable_s4=0 \
        "${fw_args[@]}" \
        -drive "file=$ROOT_DISK,format=qcow2,if=virtio,cache=writeback" \
        -drive "file=$SWAP_DISK,format=raw,if=virtio,cache=writeback" \
        "${cdrom_args[@]}" \
        -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:${VM_SSH_PORT}-:22" \
        -device virtio-net-pci,netdev=net0 \
        -object rng-random,id=rng0,filename=/dev/urandom \
        -device virtio-rng-pci,rng=rng0 \
        -qmp "unix:$QMP_SOCK,server=on,wait=off" \
        -display none \
        -monitor none \
        -chardev "file,id=ser0,path=$CONSOLE_LOG,append=on" \
        -serial chardev:ser0 \
        -pidfile "$PID_FILE" \
        -daemonize

    # Wait briefly for QMP socket
    for _ in $(seq 1 50); do
        if [[ -S "$QMP_SOCK" ]]; then
            break
        fi
        sleep 0.1
    done
    echo "Started Korsak Linux VM (pid $(cat "$PID_FILE"), mem=${VM_MEM_MB}M, cpus=${VM_CPUS}, ssh=127.0.0.1:${VM_SSH_PORT})"
}

stop_vm() {
    if ! vm_is_running; then
        echo "VM is not running"
        rm -f "$PID_FILE" "$QMP_SOCK"
        return 0
    fi
    echo "Shutting down VM gracefully..."
    if vm_ssh "sudo poweroff" >/dev/null 2>&1; then
        if wait_for_vm_exit 45; then
            rm -f "$PID_FILE" "$QMP_SOCK"
            echo "VM powered off cleanly"
            return 0
        fi
    fi
    if [[ -S "$QMP_SOCK" ]]; then
        vm_qmp powerdown >/dev/null 2>&1 || true
        if wait_for_vm_exit 30; then
            rm -f "$PID_FILE" "$QMP_SOCK"
            echo "VM powered off via ACPI"
            return 0
        fi
        vm_qmp quit >/dev/null 2>&1 || true
        sleep 1
    fi
    force_stop_vm
}

force_stop_vm() {
    if vm_is_running; then
        local pid
        pid=$(cat "$PID_FILE")
        kill "$pid" 2>/dev/null || true
        sleep 1
        kill -9 "$pid" 2>/dev/null || true
    fi
    rm -f "$PID_FILE" "$QMP_SOCK"
    echo "VM stopped"
}

cmd="${1:-status}"
shift || true

case "$cmd" in
    start)
        start_vm
        ;;
    stop)
        stop_vm
        ;;
    force-stop)
        force_stop_vm
        ;;
    status)
        if vm_is_running; then
            qmp_st=$(vm_qmp status 2>/dev/null || echo "qmp-unavailable")
            echo "running (pid=$(cat "$PID_FILE"), qmp=$qmp_st)"
        else
            echo "stopped"
        fi
        ;;
    ssh)
        vm_ssh "$@"
        ;;
    qmp)
        vm_qmp "$@"
        ;;
    wait-ssh)
        wait_for_ssh "${1:-120}"
        ;;
    *)
        echo "Usage: $0 {start|stop|force-stop|status|ssh [cmd...]|qmp <args...>|wait-ssh [timeout]}" >&2
        exit 2
        ;;
esac
