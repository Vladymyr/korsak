# Windows power tests

These tests exercise real Windows S3 standby and S4 hibernation transitions
that the [automated Windows suite](DEVELOPMENT.md#windows) cannot cover. QEMU/KVM guests
(Server 2022 and Windows 11) run on a Linux host that scans suspended RAM and
decompressed `hiberfil.sys` for secret and control markers while the probe
checks its own buffers after wake. Physical hardware tests run directly on
Windows to cover real firmware, VBS, MSVC builds and power paths unavailable
under QEMU. For Linux tests, see [Linux power tests](LINUX_TESTING.md).

## Results

The [guest tests](#run-the-guest-tests) ran on 2026-12-23 at commit `ef58813`,
after 1.2.2.
The [hardware tests](#run-the-hardware-tests) ran on 2026-12-06 with 1.0.1.
H1 and H4 passed again on 2026-12-23 at commit `06d6fab`, in one S3 sleep with
58,748 ms `sleep_bias` growth: H1 `OK` with `all_zero=1`, H4 `FAILED` with
`secret_intact=1`. A trace probe in the same sleep logged one `PBT_APMSUSPEND`,
then `PBT_APMRESUMESUSPEND` 18 ms before `PBT_APMRESUMEAUTOMATIC`. Each probe
resumed once.

Shutdown wipes before it unregisters PowrProf. The automated PowrProf wrapper
test covers this interval because the guest cannot time sleep that precisely.

### Guest results

| ID | Guest | Transition | Secret / control hits | Result |
| --- | --- | --- | --- | --- |
| W1 | Server 2022 | S3 | 0 / 2,107 in RAM | `OK`, buffers zero |
| W2 | Server 2022 | S4 via `shutdown /h`, RAM dumped at `KORSAK-WIPED` before power-off | 0 / 2,106 in RAM | Same process resumed `OK`, buffers zero |
| W3 | Server 2022 | Five S3 cycles | 0 / 2,099 in the fifth dump | All five `OK` |
| W4 | Server 2022 | S3 with a 5 s callback | 0 / 2,102 in RAM | Windows waited 5.0 s for the callback despite a 1,950 ms budget. `OK` |
| W5 | Server 2022 | S3, refused quiesce | 34,966 / 2,099 in RAM | `FAILED`, secret intact |
| W6 | Server 2022 | S3 with both notifications withheld by a test wrapper | 34,953 / 2,100 in RAM | `korsak_last_sanitize()` reported `UNKNOWN` after wake |
| C1 | Windows 11 | S3 | 0 / 2,107 in RAM | `OK`, buffers zero |
| C2 | Windows 11 | S4 | 0 / 2,108 in the decoded image | `OK`, buffers zero |
| C3 | Windows 11 | S4, refused quiesce | 34,964 / 2,099 in the decoded image | `FAILED`, secret intact |
| C4 | Windows 11 | One S3 with probes as SYSTEM in Session 0 and a limited desktop user in Session 1 | SYSTEM 0 / 2,099, user 0 / 2,099 in RAM | Both received `PBT_APMSUSPEND` and resumed `OK` |
| C5 | Windows 11 | S3 with a 5 s callback | 0 / 2,100 in RAM | Windows waited 5.0 s for the callback. `OK` |
| C6 | Windows 11 | Five S3 cycles | First run: none. Repeat: 0 / 2,100 in the fifth dump | First run failed: the guest crashed after three `OK` cycles. Repeat: all five `OK` |

| Hibernation image | Raw file, secret / control | Decoded image, secret / control | Within pages, secret / control |
| --- | ---: | ---: | ---: |
| Server 2022, accepted | 0 / 0 | 0 / 2,099 | 0 / 2,099 |
| Server 2022, refused | 1 / 1 | 34,924 / 2,100 | 34,852 / 2,099 |
| Windows 11, accepted | 0 / 0 | 0 / 2,108 | 0 / 2,099 |
| Windows 11, refused | 0 / 0 | 34,964 / 2,099 | 34,852 / 2,099 |

The guests ran Server 2022 Standard Evaluation (Desktop Experience), build
`10.0.20348.587`, and Windows 11 Enterprise 24H2 Evaluation, build
`10.0.26100.1742`, with Secure Boot and TPM 2.0 ready. Each ran the trace probe
linked against the static library, and every Windows unit test executable exited
zero. Notification to quiesce entry took 44 to 77 microseconds and the wipe took
48.6 to 255.0 microseconds. Each process received its callbacks on one thread.

In the first C6 run, Windows crashed after the third wake with stop code `0xD1`
in `netkvm.sys`, the guest's VirtIO network driver, and QEMU exited. The three
completed cycles returned `OK` with zero buffers. Minidumps show the same faulting
instruction for the C6 failures of 2026-12-12 with 1.1.2 and earlier on 2026-12-23
at commit `fc45cf5`. A repeat of the setup, C1, C4, C5 and C6 sequence passed.
Another C6 run timed out because Windows Update restarted the guest.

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
| MSYS2 UCRT64, GCC 16.2.0, CMake 4.5.1, Ninja, Release and Debug | No warnings. 4/4 tests passed: `test_unit_windows`, `test_unit_windows_shared`, `test_power_windows`, `example_session_lock`. The same build passes under Wine. |
| MSVC 19.44.35230 (Visual Studio 2022 17.14.47), Windows SDK 10.0.26100.0, Visual Studio generator, `-A x64` and `-A Win32` | On 2026-12-23 at `06d6fab`: no `/W4` warnings in Debug or Release. 3/3 tests passed in each (`test_power_windows` requires GNU ld `--wrap`). `dumpbin` shows Control Flow Guard in the x64 Release `korsak.dll`. |
| MSVC ARM64 | Not built; the installed Visual Studio lacks the ARM64 tools. |

| ID | Transition | Options | `timeout_ms` | `elapsed_awake_ms` | `sleep_bias` growth | Result |
| --- | --- | --- | ---: | ---: | --- | --- |
| H1 | S3, timer wake | none | 1,950 | 0 | 58,416 ms (62.7 s) | `OK`, `all_zero=1`, `control_intact=1` |
| H4 | S3, timer wake | `--refuse` | 1,950 | 0 | 59,269 ms (63.3 s) | `FAILED`, `all_zero=0`, `secret_intact=1`, `control_intact=1` |
| E5 | `shutdown /h`, timer wake, boot type `0x2` | `--slow-ms 5000` | 1,950 | 5,002 | 93,088 ms (102.2 s) | Same PID resumed. `OK`, `all_zero=1`, `control_intact=1`. Kernel-Power event 42 came 493 ms after `QUIESCE_RETURN`. |

[`sleepwake.c`](../vm/windows/sleepwake.c) armed a resume-capable waitable
timer, entered sleep with `SetSuspendState(FALSE, FALSE, FALSE)` or hibernated
with `shutdown /h`, and sent a zero mouse move 3 s after wake to mark the user
present. Firmware woke on the timer from both S3 and S4, and every Kernel-Power
event 42 logged the sleep reason as `Application API`. Each run used the MinGW
probe with `--poll-ms 1000`, summarized by
[`probe_summary.py`](../vm/windows/probe_summary.py). Parenthesized durations
are Power-Troubleshooter sleep-to-wake spans, which include callback and
transition time. Raw probe logs stay on the test machine.

Every sleep produced one `QUIESCE_ENTER` and one `RESUME_ENTER`, with no
`EVENT=ERROR` or `last_sanitize=UNKNOWN`. Both callbacks ran on the same thread,
the post-wake user-presence event never triggered a second resume, and each
probe shut down with status 0. Windows waited for the 5 s callback before
hibernating.

Not run: S4 without a slow callback (H3), S4 refusal, a 5 s callback before S3
(H5), repeated S3 cycles and the pre-resume hibernation image check (H8), which
needs a live USB. H2 (lid or power button), H6 (Modern Standby) and H7 (hybrid
sleep) do not apply: the desktop has no lid, its power button shuts down, and
`powercfg /a` offers neither state.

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
serial. The Windows 11 guest runs with `hpet=off` because QEMU 8.2's emulated
HPET stopped firing after an S3 wake and froze the guest. Allow about 3 GiB per
RAM dump plus disk space for the guest and hibernation images. Both launchers
require at least 4.5 GiB available host RAM. Server waits for other QEMU guests
to exit; Windows 11 allows one other QEMU process if no Korsak guest is running.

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

Windows compresses saved pages with Xpress, so a raw file scan can miss even
the control marker. [hiberfil_verify.py](../vm/windows/hiberfil_verify.py)
extracts `C:\hiberfil.sys` read-only from the powered-off qcow2 disk before the
next boot changes its signature from `HIBR` to `WAKE`. It decodes the restore
sets and counts markers within each page and across page boundaries. A smaller
image can leave bytes from an earlier one in the unused file tail, so raw hits
need not come from the current image. If a secret occurs only in the raw file, the
result is `INCONCLUSIVE`. Each guest resumes from its original disk
so the probe checks the same allocations.

Install the hibernation decoder on the host for the Server disk-image checks or
the Windows 11 suite:

```sh
python3 -m venv "$HOME/korsak-vms/hiberfil-venv"
py="$HOME/korsak-vms/hiberfil-venv/bin/python"
"$py" -m pip install dissect.hypervisor dissect.volume dissect.ntfs dissect.util xpress-lz77
```

On Server 2022, the verifier shuts down the guest on exit. If W2 misses the
COM1 pause, it tries raw extraction with `sfdisk` and `ntfscat`. A successful
resume without a RAM capture is inconclusive. Use the decoder below to check
compressed pages. W6 requires a NONE baseline, withheld suspend delivery and
a later UNKNOWN poll.

```sh
python3 vm/windows/scenarios.py "$run" setup w1 w3 w4 w5 w6
python3 vm/windows/control.py exec 'C:\Windows\System32\shutdown.exe' /s /t 0
while test -e "$KORSAK_WINDOWS_DIR/qemu.pid"; do sleep 1; done
bash vm/windows/vm.sh boot
python3 vm/windows/scenarios.py "$run" w2
"$py" vm/windows/hiberfil_verify.py run "$run/hiberfil"
```

Windows 11 (scenarios include extraction and decompression):

```sh
"$py" vm/windows11/scenarios.py "$run" setup c1 c4 c5 c6
python3 vm/windows/control.py exec 'C:\Windows\System32\shutdown.exe' /s /t 0
while test -e "$KORSAK_WINDOWS_DIR/qemu.pid"; do sleep 1; done
bash vm/windows11/vm.sh stop-tpm
bash vm/windows11/vm.sh boot
"$py" vm/windows11/scenarios.py "$run" c2 c3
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
| H6 | Modern Standby only: sleep on battery for at least 2 h so adaptive hibernation can occur | `--poll-ms 1000` | `result=OK`, `all_zero=1`, and `QUIESCE_RETURN` before standby entry (event 506). `OK` alone proves nothing if `sleep_bias_ms` did not grow. Check `powercfg /sleepstudy` for a hibernate transition. |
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
page data. Skip the check when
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
