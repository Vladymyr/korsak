# Security limits

A successful wipe covers only registered allocations. Korsak supplements full-disk
encryption and the application's own handling of secrets. [Exact security guarantee](DESIGN.md#security-guarantee)

## Memory exposure

| Exposure | Limit |
| --- | --- |
| Copies | A single copy can disclose the secret after a successful wipe. Use secrets in place. CPU registers, stack spills, ordinary heap objects, formatted output and crypto-library state remain outside the registry. Managed allocations have no guard pages. A write past the end can leave secret bytes in ordinary memory that Korsak never wipes, and a read can reach another allocation. Even `explicit_bzero` or `SecureZeroMemory` may cause a register spill. |
| Linux page merging | Korsak marks managed pages unmergeable at allocation. Turning `PR_SET_MEMORY_MERGE` off and back on makes existing blocks eligible for KSM again. |
| Linux page migration | `mlock` prevents swapping, but the kernel can still move a locked page, for example during compaction. The old physical page can keep a copy until it is reused, and a wipe reaches only the new page. The kernel parameter `init_on_free=1` clears freed pages. The sysctl `vm.compact_unevictable_allowed=0` stops compaction of locked pages, but not other migration. |
| Swap and hibernation | `mlock` and `VirtualLock` keep pages resident. Other code in the process can remove these locks, and Linux `munlockall()` removes all of them. Korsak cannot detect this or erase a copy that is already in swap. Both OSes can still write locked pages to a hibernation image. Only a timely pre-suspend wipe covers that image. Linux `memfd_secret` would prevent hibernation machine-wide while secret pages exist. Korsak does not use it. |
| Dumps and inspection | On Linux, `MADV_DONTDUMP` excludes managed pages from process core dumps, while kernel crash dumps (kdump), debuggers and `/proc/<pid>/mem` can still read them. Windows lacks per-region dump exclusion (process dumps, kernel dumps, debuggers and `ReadProcessMemory` can still read managed pages) and never sets `KORSAK_CAP_NODUMP`. On Windows 10 build 19045, `WerRegisterExcludedMemoryBlock` did not remove blocks from `MiniDumpWriteDump` output or from full and private-memory Windows Error Reporting `LocalDumps`. macOS also lacks an equivalent. |
| Physical and privileged access | Kernel, root or administrator access, DMA, hypervisor snapshots, live forensics and cold boot are outside the threat model. Other memory stays in DRAM during suspend-to-RAM. |
| Process death | A crash, forced termination (`SIGKILL` on Linux, `TerminateProcess` on Windows) or exit without `korsak_shutdown()` leaves the kernel to reclaim pages without a Korsak wipe. |

## Power notifications

Linux requires libsystemd 246 or later at link time and system-bus access for native power
events. Flatpak, Snap, containers or local polkit rules can deny the bus or
delay inhibitor. Windows requires Windows 10+ or Server 2016+ and PowrProf
(`PowerRegisterSuspendResumeNotification`); it has no suspend-delay inhibitor
and never sets `KORSAK_CAP_SUSPEND_DELAY`. Check the live
`KORSAK_CAP_POWER_EVENTS` and `KORSAK_CAP_SUSPEND_DELAY` bits separately.
On Linux, these bits describe the logind on the connected system bus. A container
or VM with its own logind can have both bits set and still get no notice when its
host sleeps. The secrets can then reach the host's hibernation image. In that
case, let a hook on the host send the events, deliver them through
`korsak_notify` and wait for the wipe before the host sleeps.

Flatpak also needs an `xdg-dbus-proxy` that supports sd-bus. Upstream added this
in 0.1.6. With 0.1.5, Korsak got no power events although the sandbox allowed
access to logind.

Korsak defers `on_caps_change` until all holds end, so reports can arrive
late or miss short-lived changes. Korsak checks `required_caps` only at init.

Other local processes can exhaust logind's `InhibitorsMax` limit. If Korsak
cannot acquire a required delay at init, init fails. Otherwise a failed
acquisition leaves `KORSAK_CAP_SUSPEND_DELAY` clear, and Korsak retries after
1 s, doubling to 60 s. If the system sleeps before a retry succeeds,
`on_quiesce` gets a zero budget. If you restore secrets in `on_resume`, check
this bit with `korsak_capabilities()` there.
`on_caps_change` runs only after `on_resume` returns, so it can guide
restoration only if you wait.

If the system bus is missing at init or disconnects later, Linux
clears both power bits and retries after 1 s, doubling to 60 s. Power events
sent while disconnected are missed. A sleep already under way at reconnect
cannot be delayed, so `on_quiesce` gets a zero budget. A logind restart on a
live bus reconnects at once. An
application can forward its own events (for example from Linux acpid or zzz, or
a Windows service's `SERVICE_CONTROL_POWEREVENT` handler) through
`korsak_notify` even without native notifications.

If the bus or logind disappears during preparation, Korsak can call
`on_resume` with `KORSAK_SANITIZE_UNKNOWN` before the system sleeps. Wait
until you independently confirm it is safe to restore secrets.

Korsak loads `PowrProf.dll` only from System32, so a copy planted beside the
executable is not used. Other DLLs that the program imports, such as
`VCRUNTIME140.dll` in an MSVC build, keep the standard Windows search order.
Install the program in a directory users cannot write to.

On Windows, PowrProf events carry no wake identifier. If a resume event from one
wake arrives after the next suspend notice, it can reopen allocation and let
`on_resume` repopulate secrets before that sleep. This ordering has not been
observed. See [power backends](DESIGN.md#power-backends).

An application `RESUME` can run `on_resume` after the OS announces a suspend but
before Korsak's OS thread handles it. The suspend then calls `on_quiesce` again.
If the application refuses, the new secrets stay in memory during that sleep.

Emergency or critical-battery suspend, abrupt power loss, Linux autosleep and
direct writes to `/sys/power/state` can bypass advance notice. An application
cannot wipe in response to a notification it never receives. This also applies to
a sleep unit that starts directly, for example with
`systemctl start suspend.target`. Depending on the systemd version,
`systemctl suspend` can use this path after a logind error or with `--force`.
While active, `korsak_last_sanitize()` checks for missed sleep only when queried.
It can report `UNKNOWN` after secrets have already been persisted. Its threshold is
more than 1 s of clock-offset growth. Short sleeps can go undetected. The clock
thresholds lack calibration for NTP slew, VM pause and migration. In the QEMU
guest, s2idle did not advance `CLOCK_BOOTTIME` over `CLOCK_MONOTONIC`, so the
clock checks cannot detect s2idle sleep there; physical s2idle is untested.

On Linux, logind waits up to `InhibitDelayMaxSec` (5 s by default, 30 s on the
tested stock Ubuntu 24.04 guest). Korsak estimates the quiesce budget by
subtracting time since signal dispatch and a 50 ms wipe reserve from that
limit. Korsak reads the limit when it takes the inhibitor. If logind then reloads
a shorter limit, the next budget is too long. If the delay property read fails,
Korsak assumes 5 s. Time spent waiting for dispatch can leave less time than
estimated.

If `SIGSTOP` or the cgroup freezer stops the process before sleep, the
inhibitor can expire before Korsak runs. A short sleep or one invisible to
the clock check can still yield `KORSAK_SANITIZE_OK`.

Windows documents about 2 s. If sleep
interrupts quiescence or wiping, secrets may already be exposed. A detected
overrun reports `KORSAK_SANITIZE_FAILED` even if the buffer is zero after wake.
The tested Windows 10 desktop waited for a 5 s callback before hibernating.
Modern Standby has a shared Desktop Activity Moderator (DAM) budget and can
later enter adaptive hibernation. DAM does not deliver Modern Standby
notifications to Session 0 services, although `KORSAK_CAP_POWER_EVENTS` is set
there. If both Windows clocks advance during Modern Standby, a late wipe can
report `KORSAK_SANITIZE_OK`, and `korsak_last_sanitize()` does not show a standby
without an event. No Windows test exercised Modern Standby.

## Application and allocation limits

- The application must exclude new accesses and synchronize with every worker
  before returning true from `on_quiesce`. Concurrent access during the wipe is
  a C11 data race with undefined behavior. Raw pointers have no enforcement
  mechanism. A handle API would still allow a caller to retain a pointer.
- Each loaded copy of Korsak has one instance and its own application hold.
  A static library and a DLL or .so in the same process have independent
  instances. On Linux, static symbols stay hidden even with `-rdynamic`, so a
  host and each statically linked plugin have separate instances. Use the same copy for all related calls. Forward
  application-owned events in process, supply their deadlines, and coordinate
  overlapping sources so only the first acquires and the last releases the hold.
- Each allocation consumes at least one locked page. On a 4 KiB page system,
  a 32-byte key uses about 0.8% of its page. On Linux, a common `RLIMIT_MEMLOCK`
  of 8 MiB allows at most 2,048 such allocations (one tested development host
  allowed about 963 MiB). On Windows, the default minimum working set can allow
  only a few dozen locked pages. Quota exhaustion on either platform returns
  `KORSAK_ERR_LOCK`. Korsak leaves `RLIMIT_MEMLOCK` and working-set limits to
  the application. A Windows application can raise its minimum working set with
  `SetProcessWorkingSetSize`.
- Reconstructing erased secrets belongs to the application and may require
  reauthentication. Keep workers paused until their keys are ready.
- Callbacks must return normally. Shutdown stops new callbacks, waits for
  admitted callbacks and discards outstanding holds. A resume or capability callback already
  admitted can finish allocating while shutdown waits.
- On Linux, a child forked from an initialized process cannot use Korsak or
  retain the parent's inhibitor. The child sees zero-filled managed pages via
  `MADV_WIPEONFORK` or the `pthread_atfork` fallback. This guarantee excludes
  calls that skip the handlers, including glibc `_Fork()`, `syscall(SYS_fork)`,
  raw `clone` and `vfork`.
- Korsak registers its `pthread_atfork` handlers at the first init. Prepare
  handlers run in reverse order. If the application registered a handler earlier
  and it takes a lock that another thread holds while it calls Korsak, `fork()`
  can deadlock.
- A Linux plugin linking the static archive must arrange its own
  `-Wl,-z,nodelete,-z,now` or equivalent lifetime and binding guarantees.
  Unloading a running plugin can unmap the power thread's code and state.
  Resolve calls from fork handlers before a fork.
- On Windows, setup pins the containing module before notification registration.
  It stays pinned until process exit even if registration subsequently fails
  and init returns an error. Unsupported memory or platform requirements
  fail before this step. The pin does not cover another DLL that contains the
  callbacks. Shut down before you unload that DLL.
- On Windows, process exit ends all other threads before DLL static destructors
  run. `korsak_shutdown()` in such a destructor can wait forever for a callback
  that no longer runs. In a MinGW DLL with the static library, it can also return
  `KORSAK_ERR_STATE` without a wipe.

## Validation coverage

| Platform | Recorded tests | Gaps |
| --- | --- | --- |
| Linux | Ubuntu 24.04 guest, kernel 6.8 and systemd 255, using deep sleep and s2idle. Suspended RAM (S3 and s2idle) and uncompressed hibernation images were scanned. Tests covered suspend-then-hibernate, overrun, refusal, logind bypass and an application hold across S3. A physical machine on kernel 7.0 passed two deep-sleep cycles, a refused quiesce and an overrun. [Guest results](LINUX_TESTING.md#guest-results), [hardware results](LINUX_TESTING.md#hardware-results) | Physical s2idle, other distributions, containers and elogind. Hibernation and logind bypass on physical hardware. |
| Windows | Server 2022 and Windows 11 Enterprise 24H2 guests completed S3, S4, refusal, 5 s callbacks and five consecutive S3 cycles. RAM dumps and decoded hibernation images held zero secret markers after wiping and markers on all 258 managed pages after refusal. A Server probe detected withheld notifications. Windows 11 delivered S3 notifications to SYSTEM in Session 0 and a limited desktop process in Session 1. A physical Windows 10 22H2 desktop with VBS active completed S3, S3 with a refused quiesce, and S4 via `shutdown /h` with a 5 s callback. MinGW and MSVC x64 build with no warnings and pass their unit tests. [Guest results](WINDOWS_TESTING.md#guest-results), [hardware results](WINDOWS_TESTING.md#hardware-results) | S4 refusal and repeated cycles on physical hardware, Modern Standby and its DAM budget, hybrid sleep, lid and power-button paths, a hibernation image read before resume on physical hardware (Windows 10 zeroes page data on resume), ARM64 and application-supplied events in guests and on physical hardware. |
| macOS | No backend. | Validation requires Apple hardware or a macOS CI runner. Apple's license restricts macOS virtualization to Apple hardware. |

Linux assurance work includes unit and mock-logind integration tests,
ASan/UBSan, TSan, Valgrind, cppcheck and LTO wipe verification. A manual
check covered 13 mutations.
Windows assurance work includes static and DLL unit tests (MinGW and
MSVC) and MinGW PowrProf wrapper tests. The wrapper tests simulate
application-supplied events. Fuzzing, an external security audit and benchmarks
across multiple machines remain open.
[Development tests](DEVELOPMENT.md)

## Outside the project's scope

Korsak excludes kernel drivers, a general-purpose allocator, polling while no
sleep is pending, in-memory encryption, anti-debugging and automatic secret
reconstruction. It leaves process-wide hardening (such as Linux `PR_SET_DUMPABLE` and `RLIMIT_CORE=0`, or
Windows crash-dump and process-ACL policies) to the application. Its power
backends neither block indefinitely nor veto sleep.
