# Linux power tests

The [automated Linux suite](DEVELOPMENT.md#linux) exercises power notifications with mock logind.
QEMU/KVM Ubuntu guests exercise real logind transitions into ACPI deep sleep (S3),
s2idle and hibernation (S4) so the host can scan suspended RAM and uncompressed swap.
Tests on physical Linux hardware exercise the machine's firmware and drivers and check
the probe's buffers after wake. See [Windows power tests](WINDOWS_TESTING.md).

## Results

The [guest tests](#run-the-guest-tests) ran on 2026-12-31 at commit `c2d3ebf`,
after 1.2.4.
The [hardware tests](#run-the-hardware-tests) ran on one physical machine
on 2026-12-31 at commit `31c1cfd`, after 1.2.4.

### Guest results

| Scenario | Secret / control hits | Probe or OS observation |
| --- | --- | --- |
| S1, suspend | 0 / 2,098 in RAM | `OK`, managed buffers zero, control intact, inhibitor reacquired. |
| S2, hibernate | 0 / 2,098 in swap | Same boot ID and probe PID after resume from disk. `OK`, buffers zero, inhibitor reacquired. |
| S3, ten S3 cycles | 0 secret hits in all dumps, at least 2,098 control hits per dump | All ten returned `OK` with zero buffers in the same process. |
| S4, overrun | 34,937 / 2,101 in RAM | With a 2 s limit the probe received 1,950 ms. Quiesce took 4,000 ms on the monotonic clock and 17,543 ms on the boottime clock. The late wipe cleared memory after wake and reported `FAILED`. |
| S5, direct `/sys/power/state` suspend | No image scan | No callbacks. Querying the result after wake changed `NONE -> UNKNOWN` once the clock offset had grown by more than 1 s. |
| S6, refused quiesce | 34,852 / 2,098 in RAM | `FAILED`, secret intact on resume. |
| S7, suspend-then-hibernate | 0 / 2,103 in S3 RAM and 0 / 2,103 in S4 swap | Same boot ID and PID. One quiesce/resume pair, `OK`, buffers zero. |
| S8, application hold across S3 | 0 / 2,098 in RAM | Sleep announcement to inhibitor release took 0.26 ms with a 30 s limit. The inhibitor rearmed on wake. The probe received its only resume callback, with `OK`, after the application released its hold. |
| S9, s2idle | 0 / 2,098 in RAM | `OK`, buffers zero, control intact, inhibitor reacquired. Kernel logged `PM: suspend entry (s2idle)` and `PM: suspend exit`. `CLOCK_BOOTTIME - CLOCK_MONOTONIC` did not grow during about 14 s asleep, so clock checks cannot detect s2idle in this guest. |

| Interval (ms) | S1 | S2 | S3, ten cycles (min / median / max) | S7 | S9 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `PrepareForSleep` send log to quiesce entry | 0.119 | 0.102 | -1.314 / 0.175 / 0.861 | 0.150 | 0.138 |
| Quiesce callback | 0.009 | 0.006 | 0.006 / 0.008 / 0.244 | 0.007 | 0.008 |
| Quiesce return to inhibitor release (includes wipe) | 1.066 | 0.053 | 0.065 / 0.396 / 1.641 | 1.369 | 0.307 |
| Sleep announcement to inhibitor release | 1.387 | 0.986 | 0.350 / 0.907 / 2.420 | 1.698 | 0.654 |
| Wake signal to resume callback (includes inhibitor reacquisition) | 3.857 | 736.689 | 4.064 / 9.703 / 707.669 | 5.334 | 25.048 |

Logind logs the `PrepareForSleep` send after the send returns, so the probe can enter
its callback first. Negative values in the first row come from that ordering.
The intervals use the wall clock. After S2 and two S3 wakes it jumped forward by about
0.7 s, which the last row includes. In those two S3 cycles, the whole time from quiesce
to resume was at most 140 ms on the monotonic clock.

Counts are full marker occurrences in each image. The probe wrote the secret marker
directly into managed buffers of 64 B, 4 KiB and 1 MiB (1,032 KiB after page rounding).
A 64 KiB heap buffer held the control marker. The probe logged each marker's prefix
and random hex suffix separately to avoid putting a full marker in the log.

The Ubuntu 24.04 guest ran kernel `6.8.0-155-generic` and systemd `255.4-1ubuntu8.19`
on QEMU 8.2.2 q35. `/sys/power/state` offered `freeze mem disk` and `mem_sleep`
showed `s2idle [deep]`. Logind reported suspend, hibernate, hybrid sleep and
suspend-then-hibernate available to root.
Polkit granted `org.freedesktop.login1.inhibit-delay-sleep` to non-session user
`korsaktest` (UID 1001). The probe reported `caps=0xf`.

### Hardware results

| Item | Value |
| --- | --- |
| Machine | x64 laptop with the proprietary NVIDIA driver (`nvidia-suspend.service` and `nvidia-resume.service` enabled) |
| OS | Ubuntu 24.04-based, kernel 7.0, systemd 255 |
| Sleep states | `freeze mem disk`, `mem_sleep` `s2idle [deep]`. No resume device, so logind reports hibernation unavailable. |
| Logind delay limit | 5 s |

| Transition | Options | Callback | Asleep | Result |
| --- | --- | --- | ---: | --- |
| `systemctl suspend`, two cycles | none | 4,949 ms budget both times, returned `true` in under 1 ms | 148 s, 62 s | `OK` both times, `all_zero=1`, `control_intact=1`. Inhibitor rearmed after each wake. |
| `systemctl suspend` | `--refuse` | Returned `false` | 148 s | `FAILED`, `all_zero=0`, `secret_intact=1`, `control_intact=1` |
| `systemctl suspend` | `--slow-ms 8000` | Logind logged the delay timeout at 5 s and suspended. The callback returned `true` after wake: 8,271 ms monotonic, 69,890 ms boottime. | 62 s | `FAILED`, `all_zero=1`, `control_intact=1` |

The probes shared two sleeps: the first with `--refuse`, the second with `--slow-ms 8000`,
and the probe without options in both. Each sleep produced one quiesce and one resume per probe.
In the second sleep, the slow probe kept the sleep pending for 5 s. The check for
a cancelled sleep was due in the other probe after 1 s. That probe got its only
`on_resume` after the wake.

An unprivileged desktop user ran the Release probe with `--require-all-caps`. It
reported `caps=0xf` and held the `korsak` delay inhibitor. The managed mapping
showed `Locked: 8 kB` and `VmFlags` with `lo` and `dd`. Asleep is the growth of
`CLOCK_BOOTTIME - CLOCK_MONOTONIC`. The kernel entered deep S3 both
times. Each probe shut down with status 0 and released its inhibitor.

## Run the guest tests

Use a Linux host with read/write access to `/dev/kvm`, Git, QEMU (`qemu-system-x86`
and `qemu-utils`), OVMF, `cloud-image-utils` (`cloud-localds`), Python 3, OpenSSH
client and curl. Provisioning needs network access. Run from the repository root as
a regular user. The scripts issue power commands inside the guest over SSH.

```sh
export KORSAK_REPO="$PWD"
vm/linux/setup.sh
vm/linux/sync_build.sh
vm/linux/run_scenarios.sh all
vm/linux/vm.sh stop
vm/linux/vm.sh status
```

The guest defaults to 1,536 MiB RAM and two vCPUs. `KORSAK_VM_MEM_MB` allows up to
2,048 MiB. The state directory defaults to `~/korsak-vms/linux/` and can be set with
`KORSAK_VM_DIR`. Allow space for a 12 GiB root overlay, a 3 GiB raw swap disk and the
retained RAM dumps (about 1.6 GB each at the default memory size).
`vm/linux/setup.sh --recreate` replaces the guest disks and retains the downloaded
Ubuntu 24.04 base image.

The [guest build](../vm/linux/sync_build.sh) archives the library from Git `HEAD`,
copies the [probe](../tests/vm/korsak_vmprobe.c) from the working tree and installs
it at `/usr/local/bin/korsak_vmprobe` inside the guest.
To select scenarios, pass their names, for example `vm/linux/run_scenarios.sh env s4 s8`.
The [scenario script](../vm/linux/run_scenarios.sh) saves `results.tsv`, probe logs,
logind journals and dumps under `runs/<run-id>/` in the state directory.
The [QMP client](../vm/common/qmp.py) dumps RAM and counts markers. The
[timing parser](../vm/linux/parse_timings.py) matches probe timestamps to logind's debug journal.
S3 writes per-cycle measurements and the minimum, median, maximum and sample
count for each interval to `s3.timings.json`. S2 and S7 require uncompressed
hibernation and at least 2,000 control hits in swap. S3 and S7 check the probe's
delay inhibitor and all four capability bits.

- Use OVMF for repeated S3. With SeaBIOS on QEMU 8.2 q35, the first wake reset
  ICH9's `PMBASE` and `ACPI_CNTL`. Later suspend attempts returned in about 0.2 ms.
  OVMF restored `PMBASE=0x600` on wake.
- Check the guest kernel command line for `resume=/dev/vdb hibernate=nocompress mem_sleep_default=deep`.
  The raw swap scan requires uncompressed hibernation.
- Ubuntu's `unattended-upgrades-logind-maxdelay.conf` set `InhibitDelayMaxSec` to
  30 s. The systemd default is 5 s. S4 installs the later `zz-korsak-test.conf`
  and checks `InhibitDelayMaxUSec=2000000`.
- User processes stay frozen across the intermediate wake in suspend-then-hibernate.
  QEMU's 1 s RTC resolution can wake the guest before the 5 s timer expires.
  S7 temporarily disables RTC wake for `00:04` and issues QMP wake after
  `HibernateDelaySec=5s` so the guest proceeds to S4.
- Under s2idle QEMU stays running, so QMP does not report a suspended state. S9
  switches `/sys/power/mem_sleep` to `s2idle`, raises the console log level with
  `dmesg -n 7` so `PM: suspend entry (s2idle)` reaches the serial console, and
  dumps RAM once that line appears.
- S9 wakes the guest with the ACPI power button (QMP `system_powerdown`) because
  the RTC alarm cannot wake s2idle in QEMU and keyboard wakeup is disabled. The
  scenario checks that logind records no power-key event, then restores `deep`
  and the previous console log level.

## Run the hardware tests

Run on a physical Linux test machine and save open work before starting.
Check that logind is active and the target sleep state is available. Hibernation
requires configured swap and resume. With 4 KiB pages the probe needs 1,032 KiB
of locked memory.

### Start the probe

```sh
systemctl is-active systemd-logind
cat /sys/power/state /sys/power/mem_sleep /sys/power/disk
ulimit -l
busctl get-property org.freedesktop.login1 /org/freedesktop/login1 \
    org.freedesktop.login1.Manager InhibitDelayMaxUSec
```

From the repository root, build and run the probe with the [Linux dependencies](../README.md#install).

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target korsak_static
cc -std=c11 -O2 -Wall -Wextra -Iinclude tests/vm/korsak_vmprobe.c \
    build/libkorsak.a $(pkg-config --libs libsystemd) -pthread -o build/korsak_vmprobe
build/korsak_vmprobe --require-all-caps
```

Wait for `EVENT=READY` with `caps=0xf`. In a second terminal, run
`systemd-inhibit --list`. Match the probe's PID to the `korsak` entry for `sleep`
in `delay` mode with reason `Zeroizing sensitive memory`.

### Inspect the mapping

Set `pid` to the PID in the ready line and `address` to the hex address from
`buf0`, without the trailing `:64`. Read the mapping containing that address.

```sh
python3 - "$pid" "$address" <<'PY'
import re
import sys

pid, address = int(sys.argv[1]), int(sys.argv[2], 16)
found = False
with open(f"/proc/{pid}/smaps") as smaps:
    for line in smaps:
        bounds = re.match(r"^([0-9a-f]+)-([0-9a-f]+) ", line)
        if bounds:
            if found:
                break
            start, end = (int(value, 16) for value in bounds.groups())
            found = start <= address < end
        if found and (bounds or line.startswith(("Locked:", "VmFlags:"))):
            print(line, end="")
if not found:
    sys.exit("Allocation address missing from smaps")
PY
```

`Locked:` should cover at least the allocation rounded up to a page, and
`VmFlags:` should contain `dd`. For an optional core-dump check, run these
commands in a temporary directory under an account permitted to trace the probe.

```sh
gcore -o demo.core "$pid"
readelf -Wl "demo.core.$pid"
```

Check that the managed address falls outside every `LOAD` segment's file-backed
range (`VirtAddr <= address < VirtAddr + FileSiz`).

### Exercise power transitions

Leave the probe running and issue one command at a time in the second terminal.

| Command | Check after wake |
| --- | --- |
| `systemctl suspend` | `EVENT=QUIESCE_RETURN` records `return=true`. At `EVENT=RESUME_ENTER`, expect `result=OK last_sanitize=OK`, `all_zero=1` and `control_intact=1`. Recheck the delay inhibitor. Repeat the cycle to verify rearming. |
| `systemctl hibernate` | Power on and resume from disk. Expect the same probe PID and resume checks. |
| `systemctl hybrid-sleep` | On a machine that supports hybrid sleep, check the same resume fields. |

To test refusal, stop the probe with Ctrl-C and restart it with
`build/korsak_vmprobe --require-all-caps --refuse`. Suspend and wake.
Expect `return=false`, followed by `result=FAILED last_sanitize=FAILED`,
`all_zero=0` and `secret_intact=1`.

For an overrun, restart with `build/korsak_vmprobe --require-all-caps --slow-ms 8000`
for a 5 s logind limit. For a 30 s limit, use `--slow-ms 33000`. Suspend when the
probe is ready and wake after at least 5 s asleep. Check that the callback returns
true and the probe reports `all_zero=1` with `result=FAILED`. Sleep before the wipe
increases `CLOCK_BOOTTIME - CLOCK_MONOTONIC` beyond the 50 ms tolerance.
See [power notification limits](LIMITATIONS.md#power-notifications).

Press Ctrl-C to finish. Expect `EVENT=SHUTDOWN` with `status=0`, exit status zero
and no inhibitor for that PID.

Record the machine and GPU, distribution, kernel and systemd versions, sleep states,
probe commit and logind delay limit. For each transition, save the probe log and note
how the machine woke, time asleep, callback budget, resume result and inhibitor status.
