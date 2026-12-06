# Windows power tests

These tests exercise real Windows S3 standby and S4 hibernation transitions
that the [automated Windows suite](DEVELOPMENT.md#windows) cannot cover. QEMU/KVM guests
(Server 2022 and Windows 11) run on a Linux host that scans suspended RAM and
decompressed `hiberfil.sys` for secret and control markers while the probe
checks its own buffers after wake. Physical hardware tests run directly on
Windows to cover real firmware, VBS, MSVC builds and power paths unavailable
under QEMU. For Linux tests, see [Linux power tests](LINUX_TESTING.md).

## Results

The guest results come from pre-1.0 development builds and have not been rerun.
On hardware, S3, S3 refusal and S4 with a 5 s callback were rerun on 1.0.1 and
passed. The other hardware rows come from a pre-1.0 build. In 1.0, a
user-presence resume event reopens allocation only after a suspend Korsak saw and
more than 50 ms of measured sleep, and the sleep clock is read with bounds that
thread preemption cannot inflate. These fixes close races that need out-of-order
event delivery, which none of these runs showed. In 1.0.1, shutdown wipes before
it unregisters PowrProf. A sleep cannot be timed to land in that window on real
hardware, so the PowrProf wrapper test covers it. The MinGW build of 1.0.1 passes
all four Windows tests natively and under Wine.

### Guest results

| Server 2022 scenario | Evidence |
| --- | --- |
| W1, S3 | `SetSuspendState(FALSE, FALSE, FALSE)` entered standby. Suspended RAM contained 0 secret and 2,112 control markers. Probe resumed `OK` with zeroed buffers. |
| W2, S4 | After `shutdown /h`, the host paused QEMU at `KORSAK-WIPED` on COM1. RAM before power-off had 0 secret and 2,099 control markers. Original process resumed `OK`. |
| W3, repeated S3 | All five cycles resumed `OK`. The fifth included a RAM scan. |
| W4, delayed quiesce | Despite a callback budget of up to 1,950 ms, Server waited for a 5 s callback before S3. Wipe finished before sleep and probe reported `OK`. |
| W5, refusal | Both markers were present in suspended RAM. Probe reported `FAILED` with secret buffers intact. |
| W6, withheld notifications | A test wrapper suppressed both notifications during real S3. Both markers survived. After wake, `korsak_last_sanitize()` reported `UNKNOWN`. |

| Windows 11 scenario | Secret / control hits | Resume | Wipe / dispatch (us) |
| --- | --- | --- | ---: |
| C1, S3 RAM | 0 / 2,102 | `OK`, zero buffers, control intact | 62.0 / 160 |
| C2, S4 decoded image | 0 / 2,100 | `OK`, zero buffers, control intact | 68.3 / 210 |
| C3, S4 refusal, decoded image | 34,855 / 2,099 | `FAILED`, secret and control intact | no wipe / 87 |
| C4, same S3 in Session 0 and Session 1 | SYSTEM 0 / 2,107, limited desktop user 0 / 2,099 | Both received `PBT_APMSUSPEND` (event 4) and resumed `OK` with zero buffers | SYSTEM 396.4 / 534, user 131.1 / 1,007 |
| C5, 5 s callback before S3 | 0 / 2,099 | Windows waited, entering standby after 5.832 s. `OK`, zero buffers. | 66.8 / 5,003,751 |
| C6, five S3 cycles | 0 / 2,099 in the fifth dump | All five `OK`, zero buffers, control intact | 60.0 to 64.5 / 153 to 367 |

| Hibernation image | Raw file, secret / control | Decoded image, secret / control | Within pages, secret / control |
| --- | ---: | ---: | ---: |
| Server 2022, accepted | 0 / 0 | 0 / 2,106 | 0 / 2,099 |
| Server 2022, refused | 3 / 0 | 34,967 / 2,099 | 34,852 / 2,099 |
| Windows 11, accepted | 0 / 0 | 0 / 2,100 | 0 / 2,099 |
| Windows 11, refused | 270 / 0 | 34,855 / 2,099 | 34,852 / 2,099 |

Server 2022 Standard Evaluation (Desktop Experience), build `10.0.20348.587`,
ran the trace probe linked against the stock static library. Wrappers
timestamped PowrProf delivery and measured cumulative wipe time: notification
to quiesce entry took 12 to 105 microseconds, and wiping took 69 to 117
microseconds. Callbacks within a process ran on the same thread in these tests
(the API permits different threads).

Windows 11 Enterprise 24H2 Evaluation, build `10.0.26100.1742` (SKU 72), was
tested with a pre-1.0 build from before `korsak_notify`. Secure Boot was active, TPM 2.0
was ready, and all Windows unit test executables exited zero. The timing column
gives cumulative wipe time and total notification dispatch time, in
microseconds.

Windows compresses saved pages with Xpress, so a raw file scan can miss even
the control marker. [hiberfil_verify.py](../vm/windows/hiberfil_verify.py)
extracts `C:\hiberfil.sys` read-only from the powered-off qcow2 disk before the
next boot changes its signature from `HIBR` to `WAKE`. It decodes the restore
sets, counts markers within each page, and scans the reconstructed physical
image including markers spanning adjacent pages. Each guest resumes from its
original disk so the probe checks the same allocations.

Both refusal images contained markers on all 258 managed pages (64 B, 4 KiB and
1 MiB allocations) and all 17 pages spanned by the 64 KiB control buffer. After
an accepted wipe, zero pages contained the secret marker. On Server build
`10.0.20348.587`, the full hiberfile was 3,214,667,776 bytes, and the boot
restore set held 168,578 pages after wiping and 178,639 after refusal
(`KernelPagesProcessed` was zero in both; plain LZ77 with 127 and 110
uncompressed sets, respectively). Volatility 3
(`windows.hibernation.Dump --version 0`, `feature/hibernation-layer`,
`xpress-lz77` 1.0.1) and the independent `dissect.util` decoder agreed. The
verifier detects the `PO_MEMORY_IMAGE` layout: Server 2022 stores
`KernelPagesProcessed` at offset `0x230` (layout `23h2`), while Windows 11
build `26100.1742` stores `NumPagesForLoader` at `0x230` and zero
`KernelPagesProcessed` at `0x238` (layout `24h2-early`).

A smaller Windows hibernation image can leave bytes from an earlier image in
the unused file tail. Killing the probe after it refills secrets on resume
(`taskkill /f` or `TerminateProcess`) skips shutdown; refilled pages survived
into a later hibernation after forced process exit.

### Hardware results

| Item | Value |
| --- | --- |
| Machine | x64 desktop |
| OS | Windows 10 Pro 22H2, build 19045 |
| `powercfg /a` | Standby (S3), Hibernate and Fast Startup available. S0 Low Power Idle not supported by firmware. Hybrid sleep not supported by hypervisor. |
| Virtualization | Hyper-V hypervisor and VBS active (`HypervisorPresent=True`, VBS status 2) |
| Hibernation file | Full |

| Toolchain | Result |
| --- | --- |
| MSYS2 UCRT64, GCC 16.2.0, CMake 4.5.1, Ninja, Release and Debug | 1.0.1: no warnings. 4/4 tests passed: `test_unit_windows`, `test_unit_windows_shared`, `test_power_windows`, `example_session_lock`. The new `test_power_windows` check fails against the 1.0 `core.c`. |
| MSVC 19.43.34809 (Visual Studio 2022 17.13.4), Windows SDK 10.0.22621, Visual Studio generator, `-A x64` | 1.0.1: no `/W4` warnings in Debug or Release. 3/3 tests passed in each (`test_power_windows` requires GNU ld `--wrap`). Pre-1.0 also passed in RelWithDebInfo. |
| MSVC with Ninja, Debug | Pre-1.0: no warnings. 2/2 tests passed. |
| MSVC ARM64 | Not built; the installed Visual Studio lacks the ARM64 tools. |

1.0.1:

| ID | Transition | Options | `timeout_ms` | `elapsed_awake_ms` | `sleep_bias` growth | Result |
| --- | --- | --- | ---: | ---: | --- | --- |
| H1 | S3, timer wake | none | 1,950 | 0 | 58,416 ms (62.7 s) | `OK`, `all_zero=1`, `control_intact=1` |
| H4 | S3, timer wake | `--refuse` | 1,950 | 0 | 59,269 ms (63.3 s) | `FAILED`, `all_zero=0`, `secret_intact=1`, `control_intact=1` |
| E5 | `shutdown /h`, timer wake, boot type `0x2` | `--slow-ms 5000` | 1,950 | 5,002 | 93,088 ms (102.2 s) | Same PID resumed. `OK`, `all_zero=1`, `control_intact=1`. Kernel-Power event 42 came 493 ms after `QUIESCE_RETURN`. |

Pre-1.0:

| ID | Transition | Options | `timeout_ms` | `elapsed_awake_ms` | `sleep_bias` growth | Result |
| --- | --- | --- | ---: | ---: | --- | --- |
| H1 | S3, timer wake | none | 1,950 | 0 | 59,774 ms (64.2 s) | `OK`, `all_zero=1`, `control_intact=1` |
| H4 | S3, timer wake | `--refuse` | 1,950 | 0 | 59,633 ms (63.8 s) | `FAILED`, `all_zero=0`, `secret_intact=1`, `control_intact=1` |
| H5 | S3, timer wake | `--slow-ms 5000` | 1,950 | 5,016 | 60,084 ms (68.8 s) | `OK`, `all_zero=1`, `control_intact=1`. Kernel-Power event 42 came 304 ms after `QUIESCE_RETURN`. |
| E4 | Five S3 cycles | none | 1,950 | 0 | 59,986, 60,378, 56,368, 16,310 and 39,192 ms | All five `OK`, `all_zero=1`, `control_intact=1` |
| H3 | `shutdown /h`, timer wake, boot type `0x2` | `--refuse` | 1,950 | 0 | 96,853 ms (101.0 s) | Same PID resumed. `FAILED`, `all_zero=0`, `secret_intact=1`, `control_intact=1` |
| E5 | `shutdown /h`, timer wake, boot type `0x2` | `--slow-ms 5000` | 1,950 | 5,002 | 92,467 ms (101.2 s) | Same PID resumed. `OK`, `all_zero=1`, `control_intact=1`. Kernel-Power event 42 came 415 ms after `QUIESCE_RETURN`. |

Tested on 2026-12-06 following
[Run the hardware tests](#run-the-hardware-tests). Raw probe logs and helper
outputs remain on the test machine and are not committed to this repository.
MSVC builds place `korsak_static` under `static/` (or `static/<config>/`) to
avoid a `korsak.pdb` collision with `korsak_shared`; see the comment in
[CMakeLists.txt](../CMakeLists.txt). Windows Defender real-time
scanning caused intermittent C1090 and LNK1104 errors in parallel builds,
including CMake's compiler check; every build passed with scanning off or with
`/m:1`.

[`sleepwake.c`](../vm/windows/sleepwake.c) armed a resume-capable waitable
timer, entered sleep with `SetSuspendState(FALSE, FALSE, FALSE)` or hibernated
with `shutdown /h`, and sent a zero mouse move 3 s after wake to mark the user
present. Firmware woke on the timer from both S3 and S4, and every recorded
Kernel-Power event 42 logged the sleep reason as `Application API`. No test
used the Start menu. Each run used the MinGW probe with `--poll-ms 1000`,
summarized by [`probe_summary.py`](../vm/windows/probe_summary.py);
parenthesized durations are Power-Troubleshooter sleep-to-wake spans, which
include callback and transition time.

Every sleep produced one `QUIESCE_ENTER` and one `RESUME_ENTER`, with no
`EVENT=ERROR` or `last_sanitize=UNKNOWN`. Callbacks within each process ran on
the same thread, and the post-wake user-presence event never triggered a second
resume. Windows 10 waited for the 5 s callback before both S3 and S4 (the
Server 2022 and Windows 11 guests tested this only before S3). H2 (lid or power
button) did not apply because the desktop has no lid and its power button shuts
down; H6 (Modern Standby) and H7 (hybrid sleep) did not apply, as `powercfg /a`
shows.

On E4, Power-Troubleshooter recorded timer wakes for cycles 1 to 3; events for
cycles 4 and 5 were lost when the machine reset without a bugcheck about 3 s
after the fifth resume. The probe had logged `OK` until the reset, which cut
off the helper's post-wake write and left the E4 log without a `SHUTDOWN` line.
Windows started booting again 15 s later and logged Kernel-Power 41
(`BugcheckCode=0`, `LongPowerButtonPressDetected=false`). The tester may have
pressed the reset button at that time and could not confirm it, so this is not
recorded as a stability finding. No later transition reset the machine.

No live USB was available, so the pre-resume hibernation image check (H8) could
not run. [`hiberfil_live_copy.py`](../vm/windows/hiberfil_live_copy.py) copied
`hiberfil.sys` read-only through `\\.\C:` after the H3 refusal run resumed. The
copy had the `WAKE` signature, and only its header page was nonzero. The
decoder reported a zeroed boot restore set, and a raw scan found 0 secret and 0 control markers. Windows 10 build 19045 leaves no
page data in `hiberfil.sys` after resume; because a post-resume copy cannot
show the refusal control, H8 requires reading the file from another OS before
resume.

## Run the guest tests

### Prepare a guest

Use a Linux host with KVM access, QEMU and `qemu-img`, OVMF, Python 3, 7-Zip,
`xorriso`, `genisoimage`, Git, CMake and x86-64 MinGW. Windows 11 also needs
`swtpm` and Secure Boot OVMF firmware. Put `virtio-win.iso` and the target
Windows ISO in `~/korsak-vms/images/`, or set `KORSAK_WINDOWS_IMAGES`.

| Guest directory | Installation media | Configuration |
| --- | --- | --- |
| `vm/windows/` | `SERVER_EVAL_x64FRE_en-us.iso`, image 2 | Server 2022 Standard Evaluation, Desktop Experience. Builds the probe from the working tree. |
| `vm/windows11/` | `Win11_Enterprise_Eval_26100.iso`, image 1 | Windows 11 Enterprise 24H2 Evaluation. Builds from `git archive HEAD` by default and records the SHA in `build/COMMIT` under the guest state directory. |

Both guests use q35, 3 GiB RAM, two vCPUs and VirtIO storage, networking and
serial. Allow about 3 GiB per RAM dump plus disk space for the guest and
hibernation images. Both launchers require at least 4.5 GiB available host RAM.
Server waits for other QEMU guests to exit; Windows 11 allows one other QEMU
process if no Korsak guest is running.

Run from the repository root and set `guest=windows11` for Windows 11. Use a
fresh state directory for a new installation: unattended Setup partitions guest
disk 0, and the state directory stores the generated account password, answer
media and guest disk.

```sh
guest=windows
export KORSAK_WINDOWS_DIR="$HOME/korsak-vms/$guest"
export KORSAK_WINDOWS_VGA=std
bash "vm/$guest/build-probe.sh"
bash "vm/$guest/vm.sh" prepare
bash "vm/$guest/vm.sh" install
python3 vm/windows/control.py watch-install
```

Setup installs the VirtIO guest agent at first logon. Once `watch-install`
reports a successful guest ping, shut down and cold-boot headless. Keep the
same VGA setting across hibernation and resume: `-vga std` (Microsoft Basic
Display Adapter) blocked S3 on both guests, while `-vga none` restored S3.

```sh
python3 vm/windows/control.py exec 'C:\Windows\System32\shutdown.exe' /s /t 0
while test -e "$KORSAK_WINDOWS_DIR/qemu.pid"; do sleep 1; done
if test "$guest" = windows11; then bash vm/windows11/vm.sh stop-tpm; fi
export KORSAK_WINDOWS_VGA=none
bash "vm/$guest/vm.sh" boot
run="$KORSAK_WINDOWS_DIR/runs/$(date +%Y%m%d-%H%M%S)"
```

On Windows 11, Setup bypasses the RAM check for the 3 GiB guest and disables
automatic device encryption so the host can read NTFS. Secure Boot and TPM 2.0
remain enabled, and the local `korsak` account logs into interactive Session 1.
After headless boot, `powercfg /a` offered S3, hibernation, hybrid sleep and
Fast Startup; QEMU firmware offered no S0 low-power idle (Modern Standby).

### Run the scenarios

Install the hibernation decoder on the host for the Server disk-image checks or
the Windows 11 suite:

```sh
python3 -m venv "$HOME/korsak-vms/hiberfil-venv"
py="$HOME/korsak-vms/hiberfil-venv/bin/python"
"$py" -m pip install dissect.hypervisor dissect.volume dissect.ntfs dissect.util xpress-lz77
```

Server 2022 (the verifier shuts down the guest on exit; if W2 misses the COM1
pause, its fallback tries raw hiberfile extraction with `sfdisk` and
`ntfscat`):

```sh
python3 vm/windows/scenarios.py "$run" setup w1 w2 w3 w4 w5 w6
"$py" vm/windows/hiberfil_verify.py run "$run/hiberfil"
```

Windows 11 (scenarios include extraction and decompression):

```sh
"$py" vm/windows11/scenarios.py "$run" setup c1 c4 c5 c6 c2 c3
python3 vm/windows/control.py exec 'C:\Windows\System32\shutdown.exe' /s /t 0
while test -e "$KORSAK_WINDOWS_DIR/qemu.pid"; do sleep 1; done
bash vm/windows11/vm.sh stop-tpm
```

Each suite's `setup` stages the DLL and executables, enables a full hiberfile,
records `powercfg /a`, disables hybrid sleep when available to isolate S3, and
runs `test_unit_windows.exe`, `test_unit_windows_shared.exe` and
`test_power_windows.exe`. To repeat a scenario after setup, boot the same guest
and pass its scenario name and existing run directory. Each scenario writes
probe logs and a JSON result.

To independently rescan W1 RAM, re-decode the Server verifier's saved normal
image, or extract `hiberfil.sys` from a powered-off disk that still holds a
hibernated guest:

```sh
python3 vm/windows/control.py scan "$run/w1-1.elf" "$run/w1.probe.log"
"$py" vm/windows/hiberfil_verify.py decode "$run/hiberfil/hiberfil-normal.sys" \
    --probe-log "$run/hiberfil/normal.probe.log" --out-raw "$run/hiberfil/normal-check.raw"
"$py" vm/windows/hiberfil_verify.py extract "$KORSAK_WINDOWS_DIR/windows.qcow2" "$run/extracted.sys"
```

## Run the hardware tests

Run these steps directly on a physical Windows machine to cover Modern Standby,
real firmware, lid and power-button paths, and MSVC builds. Save open work
first because the probe steps sleep or hibernate the machine.

### Record the machine

```powershell
powercfg /a
Get-ComputerInfo -Property OsName, OsVersion, OsBuildNumber, CsSystemType
manage-bde -status C:
```

`powercfg /a` decides which tests apply: `Standby (S3)` is classic sleep and
`Standby (S0 Low Power Idle)` is Modern Standby. If hibernation is unavailable,
enable it from an elevated prompt with `powercfg /hibernate on`.

### Build and unit tests

Build and run the unit tests with both toolchains as in
[DEVELOPMENT.md](DEVELOPMENT.md#windows). Every `/W4` warning is a finding. On
ARM64 use `-A ARM64`; ARM64 has never been built. If Windows Defender real-time
scanning causes intermittent C1090 or LNK1104 errors, build with `-- /m:1`.

Then build the sleep helper in the MSYS2 UCRT64 shell:

```sh
gcc -O2 -o build/sleepwake.exe vm/windows/sleepwake.c -lpowrprof
```

The probe, `build/tests/windows/korsak_winprobe.exe`, is statically linked and
runs outside the MSYS2 shell.

### Probe tests

Create `C:\korsak`, then run each probe from a normal, non-elevated `cmd.exe`
so it runs as a desktop app in the user's session:

```bat
build\tests\windows\korsak_winprobe.exe --poll-ms 1000 > C:\korsak\h1.log 2>&1
```

Follow the log from a second window with `Get-Content C:\korsak\h1.log -Wait`.
Wait for `EVENT=READY` with `caps=0x5` (`KORSAK_CAP_LOCK` and
`KORSAK_CAP_POWER_EVENTS`; see [LIMITATIONS.md](LIMITATIONS.md#power-notifications)
for unsupported Windows capabilities). Trigger the transition, wake the machine
after at least 30 s, then stop the probe with Ctrl+C (`EVENT=SHUTDOWN status=0`).

`build\sleepwake.exe sleep 10 60` enters S3 after a 10 s countdown and wakes
the machine 60 s later on a resume-capable timer; `shutdown-h` in place of
`sleep` hibernates with `shutdown /h`. After wake it sends a zero mouse move so
Windows treats the user as present; `--no-input` skips that. Run one transition
at a time and keep the machine awake until the probe logs its resume.

| ID | Transition | Probe options | Pass |
| --- | --- | --- | --- |
| H1 | Sleep (`sleepwake sleep` or Start -> Power -> Sleep) | `--poll-ms 1000` | `RESUME_ENTER result=OK`, `RESUME_VERIFY all_zero=1 control_intact=1` |
| H2 | Close the lid, or press the power button if it is set to sleep | `--poll-ms 1000` | Same as H1 |
| H3 | `shutdown /h` (`sleepwake shutdown-h`), then wake | `--poll-ms 1000` | Same probe PID still running after resume. Same as H1 |
| H4 | Sleep, as H1 | `--refuse` | `result=FAILED`, `all_zero=0`, `secret_intact=1` |
| H5 | Sleep, as H1 | `--slow-ms 5000` | Any result. Record it and whether sleep began before `QUIESCE_RETURN`. |
| H6 | Modern Standby only: sleep on battery for at least 2 h so adaptive hibernation can occur | `--poll-ms 1000` | `result=OK`, `all_zero=1`. Check `powercfg /sleepstudy` for a hibernate transition. |
| H7 | Hybrid sleep enabled in Power Options: sleep | `--poll-ms 1000` | Same as H1 |

No log may contain `EVENT=ERROR`, and each sleep must produce one
`QUIESCE_ENTER` and one `RESUME_ENTER`. `python vm/windows/probe_summary.py
C:\korsak\h1.log` extracts:

- `timeout_ms` in `QUIESCE_ENTER`, the budget Korsak passed to the callback
- `elapsed_awake_ms` in `QUIESCE_RETURN`
- growth in `sleep_bias_ms` between `QUIESCE_RETURN` and `RESUME_ENTER`, which
  should roughly equal time asleep (near-zero growth after Modern Standby breaks
  missed-sleep detection)
- any `POLL_SANITIZE last_sanitize=UNKNOWN` line

On Modern Standby, a missing `QUIESCE_ENTER` combined with `sleep_bias` growth
means Windows never notified the probe.

Collect matching power events after each test (42 is sleep entry, 107 is
resume, and 506/507 are Modern Standby entry and exit):

```powershell
Get-WinEvent -FilterHashtable @{LogName='System'; ProviderName='Microsoft-Windows-Kernel-Power'; Id=42,107,506,507} -MaxEvents 20 |
    Format-Table TimeCreated, Id, Message -Wrap
```

### Hibernation image check (H8)

This check verifies that the secret is absent from disk. Read `hiberfil.sys`
before Windows resumes: a post-resume copy on Windows 10 build 19045 has zeroed
page data (see [Hardware results](#hardware-results)). Skip the check when
`manage-bde -status C:` reports the volume as encrypted, unless you have the
BitLocker recovery key and `dislocker` on the live system.

1. Start the probe with its log at `C:\korsak\h8.log`. Wait 30 s after
   `EVENT=READY` so the sentinel line reaches the disk.
2. Run `shutdown /h`.
3. Boot a Linux live USB and mount the Windows volume read-only:
   `sudo mkdir -p /mnt/win && sudo ntfs-3g -o ro /dev/<windows-partition> /mnt/win`.
   A read-write mount discards the hibernated session.
4. Copy `/mnt/win/hiberfil.sys` and `/mnt/win/korsak/h8.log` to a second USB
   drive, unmount, remove the live USB and power on. Windows resumes the probe;
   check that the log reports `result=OK` and `all_zero=1`.
5. Decode the copied `hiberfil.sys` from this repository. On Windows (PowerShell):

   ```powershell
   python -m venv C:\korsak\hib-venv
   C:\korsak\hib-venv\Scripts\pip install dissect.util
   C:\korsak\hib-venv\Scripts\python vm\windows\hiberfil_verify.py decode hiberfil.sys --probe-log h8.log --backend dissect
   ```

   On Linux:

   ```sh
   python3 -m venv /tmp/hib && /tmp/hib/bin/pip install dissect.util
   /tmp/hib/bin/python vm/windows/hiberfil_verify.py decode hiberfil.sys --probe-log h8.log --backend dissect
   ```

   Pass: `per_page_counts.secret` is 0 and `per_page_counts.control` is above 0.
6. Repeat with `--refuse`. `per_page_counts.secret` must be about 34,850, from
   the probe's 258 managed pages. A zero here means the check cannot see the
   secret, and step 5 proves nothing.

Record the machine, `ctest` output for each toolchain, one row per test and the
decoder output in [Hardware results](#hardware-results), then update the
Windows row in [LIMITATIONS.md](LIMITATIONS.md#validation-coverage).
