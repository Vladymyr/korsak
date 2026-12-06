#!/usr/bin/env bash
# Archive libkorsak strictly from git HEAD (never the working tree) and copy
# tests/vm/korsak_vmprobe.c into the guest, then build both inside the guest.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=common.sh
source "$SCRIPT_DIR/common.sh"

HEAD_SHA=$(git -C "$KORSAK_REPO" rev-parse HEAD)
HEAD_SHORT=$(git -C "$KORSAK_REPO" rev-parse --short HEAD)
TARBALL="$VM_DIR/korsak-${HEAD_SHORT}.tar.gz"

echo "Archiving Korsak from git HEAD ($HEAD_SHA) -> $TARBALL"
git -C "$KORSAK_REPO" archive --format=tar.gz --prefix=korsak/ HEAD -o "$TARBALL"

echo "Uploading tarball and korsak_vmprobe.c to guest..."
vm_ssh "rm -rf ~/korsak-build && mkdir -p ~/korsak-build"
vm_scp_to "$TARBALL" "~/korsak-build/korsak.tar.gz"
vm_scp_to "$KORSAK_REPO/tests/vm/korsak_vmprobe.c" "~/korsak-build/korsak_vmprobe.c"

echo "Building libkorsak and korsak_vmprobe inside guest..."
vm_ssh "bash -s" <<'BUILD_EOF'
set -euo pipefail
cd ~/korsak-build
tar xzf korsak.tar.gz
cmake -S korsak -B build -DCMAKE_BUILD_TYPE=Release -DKORSAK_BUILD_TESTS=OFF -DKORSAK_BUILD_EXAMPLES=OFF
cmake --build build -j "$(nproc)"
cc -std=c11 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wshadow \
    -I korsak/include \
    korsak_vmprobe.c \
    build/libkorsak.a \
    $(pkg-config --libs libsystemd) -lpthread \
    -o ~/korsak-build/korsak_vmprobe
sudo install -m 0755 ~/korsak-build/korsak_vmprobe /usr/local/bin/korsak_vmprobe
ls -la /usr/local/bin/korsak_vmprobe
BUILD_EOF

echo "Guest build succeeded for Korsak HEAD=$HEAD_SHA."
