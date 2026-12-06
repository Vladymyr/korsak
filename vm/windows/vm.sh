#!/usr/bin/env bash
set -euo pipefail
umask 077

source_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
state=${KORSAK_WINDOWS_DIR:-"$HOME/korsak-vms/windows"}
images=${KORSAK_WINDOWS_IMAGES:-"$HOME/korsak-vms/images"}
ovmf=${KORSAK_OVMF_DIR:-/usr/share/OVMF}
mode=${1:-}
mkdir -p -- "$state"
state=$(cd -- "$state" && pwd)

prepare() {
    local original="$images/SERVER_EVAL_x64FRE_en-us.iso"
    local virtio="$images/virtio-win.iso"
    local tree="$state/answer-tree"
    local efi_path=efi/microsoft/boot
    local driver
    test -f "$original"
    test -f "$virtio"
    mkdir -p -- "$tree/\$WinPEDriver\$"
    if [[ ! -e "$state/administrator.password" ]]; then
        python3 -c 'import secrets; print("Kk9!" + secrets.token_urlsafe(24))' > "$state/administrator.password"
    fi
    python3 -c 'from pathlib import Path; import sys
template, password = map(Path, sys.argv[1:])
print(template.read_text().replace("@PASSWORD@", password.read_text().strip()), end="")' \
        "$source_dir/autounattend.xml.in" "$state/administrator.password" > "$tree/Autounattend.xml"
    cp -- "$source_dir/korsak-setup.cmd" "$source_dir/korsak-ssh.ps1" "$tree/"
    for driver in vioscsi NetKVM vioserial; do
        7z x -y "-o$tree/\$WinPEDriver\$" "$virtio" "$driver/2k22/amd64/*" > /dev/null
        compgen -G "$tree/\$WinPEDriver\$/$driver/2k22/amd64/*.inf" > /dev/null
    done
    genisoimage -quiet -J -R -V KORSAK_ANSWER -o "$state/answer.iso.tmp" "$tree"
    mv -- "$state/answer.iso.tmp" "$state/answer.iso"

    if [[ ! -f "$state/install-noprompt.iso" ]]; then
        local efi_lba
        efi_lba=$(xorriso -indev "$original" -report_el_torito plain 2>"$state/iso-layout.log" |
            awk '$1 == "El" && $7 == "UEFI" {print $NF}')
        [[ "$efi_lba" =~ ^[0-9]+$ ]]
        7z x -so "$original" "$efi_path/efisys.bin" > "$state/efi-prompt.img"
        7z x -so "$original" "$efi_path/efisys_noprompt.bin" > "$state/efi-noprompt.img"
        local efi_blocks
        efi_blocks=$(($(stat -c %s "$state/efi-prompt.img") / 2048))
        cmp "$state/efi-prompt.img" <(dd if="$original" bs=2048 skip="$efi_lba" count="$efi_blocks" status=none)
        [[ $(stat -c %s "$state/efi-prompt.img") == "$(stat -c %s "$state/efi-noprompt.img")" ]]
        cp --reflink=auto -- "$original" "$state/install-noprompt.iso.tmp"
        dd if="$state/efi-noprompt.img" of="$state/install-noprompt.iso.tmp" \
            bs=2048 seek="$efi_lba" conv=notrunc status=none
        mv -- "$state/install-noprompt.iso.tmp" "$state/install-noprompt.iso"
    fi
    if [[ ! -e "$state/windows.qcow2" ]]; then
        qemu-img create -f qcow2 "$state/windows.qcow2" 48G
    fi
    if [[ ! -e "$state/OVMF_VARS.fd" ]]; then
        cp -- "$ovmf/OVMF_VARS_4M.fd" "$state/OVMF_VARS.fd"
    fi
}

boot() {
    local -a install_media
    local other available vga
    vga=${KORSAK_WINDOWS_VGA:-std}
    # Anchor the QEMU command name so pgrep does not match the caller.
    while :; do
        other=$(pgrep -af '^([^ ]*/)?qemu-(system[^ ]*|kvm)( |$)' || true)
        available=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
        if [[ -z "$other" && "$available" -ge 4718592 ]]; then
            break
        fi
        printf '%s Waiting for other guests to stop and for 4.5 GiB available. MemAvailable=%s KiB\n' \
            "$(date -Is)" "$available"
        sleep 30
    done
    printf '%s Starting Windows %s. MemAvailable=%s KiB and no other QEMU guest.\n' \
        "$(date -Is)" "$mode" "$available"
    if [[ "$mode" == install ]]; then
        test -f "$state/install-noprompt.iso"
        test -f "$state/answer.iso"
        install_media=(
            -drive "if=none,id=installer,format=raw,readonly=on,media=cdrom,file=$state/install-noprompt.iso"
            -device "ide-cd,drive=installer,bus=ide.0,bootindex=2"
            -drive "if=none,id=answer,format=raw,readonly=on,media=cdrom,file=$state/answer.iso"
            -device "ide-cd,drive=answer,bus=ide.2"
        )
    else
        install_media=()
    fi

    qemu-system-x86_64 -name korsak-windows-test -machine q35,accel=kvm \
        -cpu "${KORSAK_WINDOWS_CPU:-host}" -smp 2 -m 3072 \
        -global ICH9-LPC.disable_s3=0 -global ICH9-LPC.disable_s4=0 \
        -drive "if=pflash,format=raw,readonly=on,file=$ovmf/OVMF_CODE_4M.fd" \
        -drive "if=pflash,format=raw,file=$state/OVMF_VARS.fd" \
        -device virtio-scsi-pci,id=scsi0 \
        -drive "if=none,id=disk,format=qcow2,cache=writeback,file=$state/windows.qcow2" \
        -device scsi-hd,bus=scsi0.0,drive=disk,bootindex=1 \
        -drive "if=none,id=virtio,format=raw,readonly=on,media=cdrom,file=$images/virtio-win.iso" \
        -device ide-cd,drive=virtio,bus=ide.1 \
        "${install_media[@]}" \
        -netdev user,id=net0 -device virtio-net-pci,netdev=net0 \
        -device virtio-serial-pci -device virtserialport,chardev=ga,name=org.qemu.guest_agent.0 \
        -chardev "socket,id=ga,path=$state/ga.sock,server=on,wait=off" \
        -chardev "file,id=serial,path=$state/com1.log,append=on" -serial chardev:serial \
        -qmp "unix:$state/qmp.sock,server=on,wait=off" \
        -vga "$vga" -display none -monitor none -pidfile "$state/qemu.pid" -daemonize
}

case "$mode" in
    prepare) prepare ;;
    install|boot) boot ;;
    *) echo "Usage: $0 prepare|install|boot" >&2; exit 2 ;;
esac
