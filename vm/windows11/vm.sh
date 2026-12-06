#!/usr/bin/env bash
set -euo pipefail
umask 077

source_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
state=${KORSAK_WINDOWS_DIR:-"$HOME/korsak-vms/windows11"}
images=${KORSAK_WINDOWS_IMAGES:-"$HOME/korsak-vms/images"}
ovmf=${KORSAK_OVMF_DIR:-/usr/share/OVMF}
mode=${1:-}
mkdir -p -- "$state"
state=$(cd -- "$state" && pwd)

stop_tpm() {
    if [[ -f "$state/swtpm.pid" ]]; then
        local pid
        pid=$(cat "$state/swtpm.pid" 2>/dev/null || true)
        if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
            kill "$pid" 2>/dev/null || true
            for _ in 1 2 3 4 5; do
                kill -0 "$pid" 2>/dev/null || break
                sleep 0.2
            done
            kill -9 "$pid" 2>/dev/null || true
        fi
        rm -f -- "$state/swtpm.pid"
    fi
    rm -f -- "$state/swtpm.sock"
}

prepare() {
    local original="$images/Win11_Enterprise_Eval_26100.iso"
    local virtio="$images/virtio-win.iso"
    local tree="$state/answer-tree"
    local efi_path=efi/microsoft/boot
    local driver
    test -f "$original"
    test -f "$virtio"
    rm -rf -- "$tree"
    mkdir -p -- "$tree/\$WinPEDriver\$" "$state/tpm"
    if [[ ! -e "$state/korsak.password" ]]; then
        python3 -c 'import secrets; print("Kk9!" + secrets.token_urlsafe(24))' > "$state/korsak.password"
    fi
    python3 -c 'from pathlib import Path; import sys
template, password = map(Path, sys.argv[1:])
print(template.read_text().replace("@PASSWORD@", password.read_text().strip()), end="")' \
        "$source_dir/autounattend.xml.in" "$state/korsak.password" > "$tree/Autounattend.xml"
    cp -- "$source_dir/korsak-setup.cmd" "$tree/"
    for driver in vioscsi NetKVM vioserial; do
        7z x -y "-o$tree/\$WinPEDriver\$" "$virtio" "$driver/w11/amd64/*" > /dev/null
        compgen -G "$tree/\$WinPEDriver\$/$driver/w11/amd64/*.inf" > /dev/null
    done
    genisoimage -quiet -J -R -V KORSAK_WIN11_ANS -o "$state/answer.iso.tmp" "$tree"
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
        cp -- "$ovmf/OVMF_VARS_4M.ms.fd" "$state/OVMF_VARS.fd"
    fi
}

wait_resources() {
    local qemu_count korsak_running available
    while :; do
        korsak_running=$(pgrep -af '^([^ ]*/)?qemu-(system[^ ]*|kvm).*korsak-' || true)
        qemu_count=$(pgrep -fc '^([^ ]*/)?qemu-(system[^ ]*|kvm)( |$)' || true)
        available=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
        # Strict limits: no Korsak guest already running, at most 1 other qemu-system, MemAvailable >= 4.5 GiB (4718592 KiB).
        if [[ -z "$korsak_running" && "$qemu_count" -le 1 && "$available" -ge 4718592 ]]; then
            printf '%s Starting Windows 11 %s. MemAvailable=%s KiB, other_qemu=%s.\n' \
                "$(date -Is)" "$mode" "$available" "$qemu_count"
            return 0
        fi
        printf '%s Waiting for resources (need MemAvailable>=4718592 KiB, other_qemu<=1, no Korsak VM). MemAvailable=%s KiB, qemu=%s\n' \
            "$(date -Is)" "$available" "$qemu_count"
        sleep 60
    done
}

boot() {
    local -a install_media
    local vga
    vga=${KORSAK_WINDOWS_VGA:-std}
    wait_resources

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

    stop_tpm
    mkdir -p -- "$state/tpm"
    swtpm socket --tpmstate "dir=$state/tpm" \
        --ctrl "type=unixio,path=$state/swtpm.sock" \
        --tpm2 --daemon --pid "file=$state/swtpm.pid" \
        --log "file=$state/swtpm.log"
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        [[ -S "$state/swtpm.sock" ]] && break
        sleep 0.1
    done
    test -S "$state/swtpm.sock"

    if ! nice -n 10 qemu-system-x86_64 -name korsak-win11-test \
        -machine q35,smm=on,accel=kvm,hpet=off \
        -global driver=cfi.pflash01,property=secure,value=on \
        -overcommit mem-lock=off \
        -cpu "${KORSAK_WINDOWS_CPU:-host}" -smp 2 -m 3072 \
        -global ICH9-LPC.disable_s3=0 -global ICH9-LPC.disable_s4=0 \
        -drive "if=pflash,format=raw,readonly=on,file=$ovmf/OVMF_CODE_4M.ms.fd" \
        -drive "if=pflash,format=raw,file=$state/OVMF_VARS.fd" \
        -chardev "socket,id=chrtpm,path=$state/swtpm.sock" \
        -tpmdev emulator,id=tpm0,chardev=chrtpm \
        -device tpm-crb,tpmdev=tpm0 \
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
        -vga "$vga" -display none -monitor none -pidfile "$state/qemu.pid" -daemonize; then
        stop_tpm
        exit 1
    fi
}

case "$mode" in
    prepare) prepare ;;
    install|boot) boot ;;
    stop-tpm) stop_tpm ;;
    *) echo "Usage: $0 prepare|install|boot|stop-tpm" >&2; exit 2 ;;
esac
