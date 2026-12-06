#!/usr/bin/env bash
# Shared configuration and helpers for Korsak Linux QEMU/KVM harness.

set -euo pipefail

# Default to the repository containing this script (vm/linux/ -> root).
KORSAK_REPO="${KORSAK_REPO:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
VM_DIR="${KORSAK_VM_DIR:-$HOME/korsak-vms/linux}"
BASE_IMG="$VM_DIR/noble-server-cloudimg-amd64.img"
BASE_IMG_URL="https://cloud-images.ubuntu.com/noble/current/noble-server-cloudimg-amd64.img"
ROOT_DISK="$VM_DIR/root.qcow2"
SWAP_DISK="$VM_DIR/swap.raw"
SEED_ISO="$VM_DIR/seed.iso"
SSH_KEY="$VM_DIR/id_ed25519"
QMP_SOCK="$VM_DIR/qmp.sock"
PID_FILE="$VM_DIR/qemu.pid"
CONSOLE_LOG="$VM_DIR/console.log"
OVMF_CODE="/usr/share/OVMF/OVMF_CODE_4M.fd"
OVMF_VARS="$VM_DIR/OVMF_VARS_4M.fd"
OVMF_VARS_TEMPLATE="/usr/share/OVMF/OVMF_VARS_4M.fd"

VM_MEM_MB="${KORSAK_VM_MEM_MB:-1536}"
VM_CPUS="${KORSAK_VM_CPUS:-2}"
VM_SSH_PORT="${KORSAK_VM_SSH_PORT:-22222}"
VM_USER="${KORSAK_VM_USER:-ubuntu}"
SWAP_SIZE_GB="${KORSAK_VM_SWAP_GB:-3}"

QMP_PY="$KORSAK_REPO/vm/common/qmp.py"

if (( VM_MEM_MB > 2048 )); then
    echo "ERROR: KORSAK_VM_MEM_MB=$VM_MEM_MB exceeds 2048 MB host safety cap." >&2
    exit 1
fi

SSH_OPTS=(
    -i "$SSH_KEY"
    -p "$VM_SSH_PORT"
    -o StrictHostKeyChecking=no
    -o UserKnownHostsFile=/dev/null
    -o LogLevel=ERROR
    -o ConnectTimeout=5
    -o BatchMode=yes
)

vm_is_running() {
    if [[ -f "$PID_FILE" ]]; then
        local pid
        pid=$(cat "$PID_FILE" 2>/dev/null || true)
        if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
            return 0
        fi
    fi
    return 1
}

vm_ssh() {
    ssh "${SSH_OPTS[@]}" "$VM_USER@127.0.0.1" "$@"
}

vm_scp_to() {
    local src="$1"
    local dst="$2"
    scp -i "$SSH_KEY" -P "$VM_SSH_PORT" \
        -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -o LogLevel=ERROR -o BatchMode=yes \
        "$src" "$VM_USER@127.0.0.1:$dst"
}

vm_qmp() {
    python3 "$QMP_PY" --socket "$QMP_SOCK" "$@"
}

wait_for_ssh() {
    local timeout="${1:-120}"
    local deadline=$(( $(date +%s) + timeout ))
    while (( $(date +%s) < deadline )); do
        if vm_ssh true >/dev/null 2>&1; then
            return 0
        fi
        sleep 1
    done
    echo "ERROR: Timed out waiting for SSH on 127.0.0.1:$VM_SSH_PORT" >&2
    return 1
}

wait_for_vm_exit() {
    local timeout="${1:-90}"
    local deadline=$(( $(date +%s) + timeout ))
    while (( $(date +%s) < deadline )); do
        if ! vm_is_running; then
            return 0
        fi
        sleep 0.5
    done
    echo "ERROR: Timed out waiting for QEMU process to exit" >&2
    return 1
}
