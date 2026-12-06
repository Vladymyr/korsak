#!/usr/bin/env bash
# Provision the Ubuntu 24.04 QEMU/KVM guest for Korsak suspend/hibernate tests.
# Large artifacts go strictly under ~/korsak-vms/linux/.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "$SCRIPT_DIR/common.sh"

RECREATE=0
if [[ "${1:-}" == "--recreate" ]]; then
    RECREATE=1
fi

mkdir -p "$VM_DIR"

if (( RECREATE )); then
    "$SCRIPT_DIR/vm.sh" force-stop >/dev/null 2>&1 || true
    rm -f "$ROOT_DISK" "$SWAP_DISK" "$SEED_ISO" "$CONSOLE_LOG"
fi

if [[ ! -f "$BASE_IMG" ]]; then
    echo "Downloading Ubuntu 24.04 cloud image to $BASE_IMG..."
    curl -fSL --retry 3 -o "$BASE_IMG.part" "$BASE_IMG_URL"
    mv "$BASE_IMG.part" "$BASE_IMG"
fi

if [[ ! -f "$SSH_KEY" ]]; then
    echo "Generating SSH keypair at $SSH_KEY..."
    ssh-keygen -t ed25519 -N "" -C "korsak-vm-test" -f "$SSH_KEY" >/dev/null
    chmod 600 "$SSH_KEY"
fi
SSH_PUB=$(cat "$SSH_KEY.pub")

if [[ ! -f "$ROOT_DISK" ]]; then
    echo "Creating qcow2 overlay $ROOT_DISK (12G)..."
    qemu-img create -f qcow2 -F qcow2 -b "$BASE_IMG" "$ROOT_DISK" 12G >/dev/null
fi

if [[ ! -f "$SWAP_DISK" ]]; then
    echo "Creating raw swap/hibernation disk $SWAP_DISK (${SWAP_SIZE_GB}G)..."
    truncate -s "${SWAP_SIZE_GB}G" "$SWAP_DISK"
fi

if [[ ! -f "$SEED_ISO" ]]; then
    echo "Generating cloud-init seed ISO at $SEED_ISO..."
    USER_DATA="$VM_DIR/user-data"
    META_DATA="$VM_DIR/meta-data"

    cat > "$META_DATA" <<EOF
instance-id: korsak-linux-vm-1
local-hostname: korsak-vm
EOF

    cat > "$USER_DATA" <<EOF
#cloud-config
users:
  - name: ${VM_USER}
    sudo: ALL=(ALL) NOPASSWD:ALL
    groups: users, admin, sudo
    shell: /bin/bash
    lock_passwd: true
    ssh_authorized_keys:
      - ${SSH_PUB}
  - name: korsaktest
    groups: users
    shell: /bin/bash
    lock_passwd: true
package_update: true
packages:
  - build-essential
  - cmake
  - pkg-config
  - libsystemd-dev
EOF
    cloud-localds "$SEED_ISO" "$USER_DATA" "$META_DATA"
fi

"$SCRIPT_DIR/vm.sh" start
echo "Waiting for SSH..."
wait_for_ssh 180

echo "Waiting for cloud-init to finish package installation..."
vm_ssh "cloud-init status --wait" || true
vm_ssh "cloud-init status"

echo "Configuring swap (/dev/vdb), hibernation resume, and GRUB inside guest..."
vm_ssh "sudo bash -s" <<'GUEST_EOF'
set -euo pipefail

# Verify /dev/vdb exists
lsblk -o NAME,SIZE,TYPE,MOUNTPOINT

# Format and activate raw swap disk if not already formatted
if ! blkid /dev/vdb 2>/dev/null | grep -q 'TYPE="swap"'; then
    swapoff /dev/vdb 2>/dev/null || true
    mkswap -L korsak-swap /dev/vdb
fi
if ! swapon --show=NAME --noheadings | grep -qx '/dev/vdb'; then
    swapon /dev/vdb
fi

if ! grep -q '^/dev/vdb ' /etc/fstab; then
    echo '/dev/vdb none swap sw 0 0' >> /etc/fstab
fi

# Configure initramfs resume device so initramfs resumes from /dev/vdb on boot
mkdir -p /etc/initramfs-tools/conf.d
echo 'RESUME=/dev/vdb' > /etc/initramfs-tools/conf.d/resume

# Prefer deep S3 if offered by kernel/ACPI
EXTRA_SLEEP=""
if grep -qw deep /sys/power/mem_sleep 2>/dev/null; then
    EXTRA_SLEEP="mem_sleep_default=deep"
fi

mkdir -p /etc/default/grub.d
cat > /etc/default/grub.d/90-korsak-hibernate.cfg <<GRUB_CFG
GRUB_CMDLINE_LINUX_DEFAULT="\$GRUB_CMDLINE_LINUX_DEFAULT resume=/dev/vdb hibernate=nocompress ${EXTRA_SLEEP}"
GRUB_TIMEOUT=1
GRUB_RECORDFAIL_TIMEOUT=1
GRUB_CFG

# Ensure journald keeps logs persistent so we can inspect logind across hibernate/reboot
mkdir -p /var/log/journal
systemd-tmpfiles --create --prefix /var/log/journal || true
systemctl restart systemd-journald || true

update-initramfs -u
update-grub
sync
GUEST_EOF

echo "Rebooting guest to apply resume=/dev/vdb hibernate=nocompress kernel cmdline..."
vm_ssh "sudo reboot" || true
sleep 5
wait_for_ssh 180

echo "Verifying guest kernel command line and sleep states..."
vm_ssh "bash -s" <<'CHECK_EOF'
set -euo pipefail
echo "KERNEL: $(uname -a)"
echo "CMDLINE: $(cat /proc/cmdline)"
echo "SYS_POWER_STATE: $(cat /sys/power/state 2>/dev/null || echo N/A)"
echo "SYS_POWER_MEM_SLEEP: $(cat /sys/power/mem_sleep 2>/dev/null || echo N/A)"
echo "SYS_POWER_DISK: $(cat /sys/power/disk 2>/dev/null || echo N/A)"
echo "SWAP:"
swapon --show
echo "SYSTEMD: $(systemctl --version | head -n 1)"
CHECK_EOF

echo "Guest setup complete."
