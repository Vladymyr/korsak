# Design and source map

## Security guarantee

> For a managed allocation that was successfully registered, if the operating system delivers
> a supported pre-suspend event (directly or through the application's `korsak_notify`), the
> application quiesces (`on_quiesce` returns `true`),
> Korsak finishes its non-elidable wipe before suspension begins, and the application does not
> write to the allocation between that wipe and suspension, then that allocation contains
> only zeroes at the point of suspension. `on_resume` / `korsak_last_sanitize()` report
> `KORSAK_SANITIZE_OK` only when the wipe finished and the clock check measured at most
> 50 ms of sleep since init or the last resume (D7). A shorter sleep before the wipe
> ends can go undetected.

In rare cases, `on_resume` runs before the system sleeps. An application that
restores secrets there can lose the guarantee. See the
[notification limits](LIMITATIONS.md#power-notifications).

The application owns all accesses through a Korsak pointer. Worker synchronization
and callback permissions are part of the [public API](../include/korsak.h).
For exposure through other mappings, dumps or physical access, see the
[security limits](LIMITATIONS.md).

## Design decisions

| ID | Decision and reason |
| --- | --- |
| D1 | `on_quiesce(user, timeout_ms)` returns a synchronous yes or no. `on_resume(user, result)` reopens access. This avoids stale acknowledgement tokens. An event-loop application can dispatch work to its loop and wait on a condition variable within the budget. If the loop thread itself calls `korsak_notify`, the callback runs on that thread and must pause directly. |
| D2 | Once the application quiesces, wipe every registered allocation even if the wipe finishes late. The application can rely on zero contents. The result records whether the clock check found sleep before the wipe ended. |
| D3 | Fail allocation during quiescence or a hold with `KORSAK_ERR_SUSPENDING`. Blocking could deadlock a worker the application is trying to drain. Keep free available so destructors can release secrets. |
| D4 | Give each allocation its own page-rounded mapping. Apply the required protections before publishing its pointer. Separate mappings need no custom allocator. Guard pages and canaries address overflows outside the threat model. |
| D5 | Store the base and mapping length in a heap-allocated linked list outside managed pages. This saves locked memory and separates registry metadata from secret buffers. Free looks up a pointer by equality without dereferencing it. |
| D6 | Use one pthread for Linux logind, PowrProf notification threads on Windows and the caller's thread for application events. Each backend dispatches events through the same callback API. |
| D7 | For an OS event, subtract elapsed dispatch time and a 50 ms wipe margin from the delay budget (`InhibitDelayMaxUSec` on Linux, estimated 2 s on Windows). Pass zero if the budget is exhausted, the awake clock fails or Linux holds no inhibitor. At init and just before each final resume callback, record a lower bound on sleep-inclusive time minus awake time. After wiping, require a valid upper-bound sample within 50 ms of that baseline for `OK`. Measuring from when secrets could be populated also covers sleep while a notification waited behind another callback. |
| D8 | On Linux, attempt to reacquire the logind delay inhibitor on `PrepareForSleep(false)` before dispatching resume, so the application can check `KORSAK_CAP_SUSPEND_DELAY` before rebuilding secrets. Windows keeps one PowrProf registration across cycles and has no per-cycle delay inhibitor. |
| D9 | Distinguish `KORSAK_ERR_LOCK` from `KORSAK_ERR_NODUMP` (Linux only). Report the capabilities and the last sanitization result so callers can act on the failed protection. |
| D10 | On Linux, install a `pthread_atfork` handler so a child forked from an active instance closes its copy of the inhibitor and marks Korsak unusable; it cannot safely share sd-bus objects or delay the parent's suspend. Mark file descriptors close-on-exec, and link the shared library with `-z nodelete` so the handler stays valid after `dlclose`, and with `-z now` so the child never enters the lazy symbol resolver. On Windows, pin the containing module during power registration so queued OS callbacks stay valid after shutdown or DLL unload. |
| D11 | A thread-local flag rejects init, notify and shutdown inside callbacks with `KORSAK_ERR_STATE`. Allocation inside quiesce returns `KORSAK_ERR_SUSPENDING`. A callback cannot wait for itself. |
| D12 | Skip `atexit` handlers to avoid races with C++ or Rust teardown. On exit without shutdown the kernel reclaims the resources without a Korsak wipe. |
| D13 | On Linux, accept sleep signals only from the current unique D-Bus owner of `org.freedesktop.login1`. Resolve it with `GetNameOwner` and track `NameOwnerChanged`. Directed signals can bypass match rules and otherwise trigger an unwanted wipe. |
| D14 | While active, `korsak_last_sanitize()` reports `UNKNOWN` if the clock offset grew by more than 1 s or its current sample fails. Querying costs nothing while idle and preserves memory and the baseline used for D7. |
| D15 | On Linux 4.14+, request `MADV_WIPEONFORK` so a fork child sees zero-filled pages when supported. For mappings without this protection, the child handler discards pages with `MADV_DONTNEED` then tries a fixed anonymous remap before falling back to volatile stores. |
| D16 | Keep raw pointers and callbacks. Borrowed handles would add an atomic operation per access and roughly triple the API. C callers could still keep a pointer beyond its borrow. Add explicit acquire and release operations only if integrations show a concrete gain in correctness, integration or usability. Do not offer both models without a clear reason. |
| D17 | Track one application hold separately from the OS hold. A suspend request reuses a completed wipe while access is closed, or requests quiescence again if the OS attempt was refused. An application refusal adds no hold. On Linux, a wake can overlap the next sleep preparation. If managed allocations are still unwiped after an OS refusal, request quiescence again and report `UNKNOWN`. Its budget is zero unless Korsak took a new inhibitor before that sleep started. Logind refuses an inhibitor while it prepares a sleep, so it waits for one that it granted. Otherwise the secrets would stay in memory for that sleep. For the same reason, request quiescence again when a suspend event follows a refusal without a resume event, with the normal result. The budget is normal on Windows and zero on Linux, which holds no inhibitor then. A duplicate event looks the same, but one extra request is safer than unwiped secrets. An OS prepare that waits for a running callback or wipe goes before application events. Otherwise an application `RESUME` could rebuild secrets just before sleep. This supports session locks and host power hooks while allowing the OS to rearm on wake. |
| D18 | On Linux, retry a missing or lost system bus after 1 s, doubling to 60 s and resetting on reconnect. Retry a failed inhibitor call on a live bus on the same schedule while awake. During an OS hold, use the schedule to detect a sleep that ended without a wake signal. Report capability changes through the optional `on_caps_change` callback only when no hold is active. This avoids polling while monitoring works and no sleep is pending, bounds the wakeups otherwise and skips the routine `KORSAK_CAP_SUSPEND_DELAY` drop during each sleep. |

## Event lifecycle

`STARTING` and `STOPPING` reserve the lifecycle. `g_mu` protects the registry, state,
holds and clock baseline. The core drops it for user callbacks and serializes
event callers with a condition variable. Capabilities are atomic. On Linux the
lock order is `g_inhibit -> g_mu`. Neither spans callbacks or thread joins. The fork handler waits on
`g_inhibit` during the blocking inhibitor call and fd handoff (2 s call timeout).
On Windows the lock order is `g_dispatch -> g_mu`. `g_dispatch`
serializes PowrProf callbacks, and shutdown drops it before calling
`PowerUnregisterSuspendResumeNotification`.

| State | Behavior |
| --- | --- |
| `OFF` | Init validates the configuration and enters `STARTING`. A Linux child forked while fully shut down may initialize normally. |
| `STARTING` | Probe memory protections on one page and start monitoring. Missing required capabilities return `KORSAK_ERR_UNSUPPORTED` and restore `OFF`. A pending OS prepare at activation starts an OS hold with result `UNKNOWN`. |
| `ACTIVE` | Admit allocation. Before publishing a mapping, recheck admission and instance generation under the registry lock. |
| `TRANSITION` | The first suspend closes allocation. On acceptance, wipe under the registry lock and record completion independently of timing. OS refusal records `FAILED` and retains the OS hold. Application refusal alone reopens allocation. Repeated OS prepares keep the existing hold and repeat only a refused quiesce (D17). |
| Final resume | Release only the event source's hold. When the last hold ends, reset the baseline, reopen allocation and dispatch one resume callback. Backend loss during an OS hold or an unmatched OS wake with no hold or overlapping a new prepare sets `UNKNOWN`. An application hold keeps access closed. |
| `STOPPING` | Close event admission and drain callbacks and waiting event callers. An admitted resume or capability callback may finish allocating. Wipe allocations before any path releases the OS delay, including a prepare that arrives during the drain or a quiesce the app refused. Then discard holds, stop the backend, release allocations, clear capabilities and the result, and return to `OFF`. |

`on_caps_change` reports a capability change once no hold remains: from the
event thread after a bus loss, reconnect or event, or at the end of a final
resume. A reconnect reports once with the final bits. Shutdown never delivers it.

On free, unlink the block and wipe the full mapping under the registry lock,
then release it outside the lock. A failed unmap returns `KORSAK_ERR_BACKEND`.
Korsak retains ownership for another release attempt at shutdown.

## Power backends

Linux uses sd-bus on the system bus. Authentication, Hello and both match
registrations share a 2 s deadline. Shutdown interrupts the setup wait.
Each subsequent method call has its own 2 s timeout. The event thread checks `PreparingForSleep`
before taking the inhibitor. If the read shows sleep preparation, it skips the
inhibitor. Otherwise it checks again after taking it. A failed read at startup
prevents backend activation. Init fails if either power capability is required.
Otherwise the thread retries. Before activation, the final property snapshot
supersedes queued sleep signals. A queued owner change invalidates that snapshot.

To acquire the inhibitor, the thread reads `InhibitDelayMaxUSec` and calls
`Inhibit("sleep", "korsak", "Zeroizing sensitive memory", "delay")`, duplicating the
returned fd with `F_DUPFD_CLOEXEC`. `PrepareForSleep(true)` releases the inhibitor
after the wipe attempt, or immediately if an application hold already covers it.

The event thread blocks all signals except synchronous faults, so application
signals reach application threads. It owns all sd-bus objects and waits in
`ppoll` on the bus fd and a shutdown eventfd. When the login1 owner changes, it drops the old inhibitor
and connects to the new owner if present. A bus disconnect clears both power
capabilities, and loss during a transition ends the OS hold with `UNKNOWN`.
On `PrepareForSleep(false)`, the thread rechecks `PreparingForSleep` and keeps
the OS hold if the next sleep is already in preparation. A failed wake read
counts as backend loss and ends the OS hold with `UNKNOWN`.

Logind can cancel a pending sleep without that signal, for example after
`shutdown -c` with systemd 257 or later. During an OS hold, the thread therefore
reads `PreparingForSleep` again after 1 s, doubling to 60 s. If the property is
false and the receive queue is empty, the sleep was cancelled. Logind sends the
wake signal before it clears the property, so after a normal wake that signal is
in the queue. The thread then continues as after a wake: it reads the property,
tries to take a new inhibitor and reads the property again. If a property read
fails on a live bus, the thread keeps the hold and repeats the check later,
because the next sleep can have begun. If only the inhibitor call fails, access
reopens and the thread retries that call while awake.

After a disconnect or a failed check at activation, wake or owner change, the
thread retries after 1 s, doubling to 60 s and resetting on success. Shutdown
interrupts the wait. If sleep preparation is underway at reconnect, Korsak takes the OS hold
and quiesces with a zero budget.

Windows registers a PowrProf callback with `PowerRegisterSuspendResumeNotification`.
It wipes inside `PBT_APMSUSPEND` with an estimated 2 s budget. It handles
`PBT_APMRESUMEAUTOMATIC` and accepts `PBT_APMRESUMESUSPEND` as a fallback for
an observed suspend only after the clock shows more than 50 ms asleep since that
suspend. It compares a lower bound of sleep time now with an upper bound taken
at suspend, so preemption between clock reads cannot fake sleep. A stale
user-presence event from an earlier wake therefore cannot end the next suspend
unless the clocks show real sleep. Init loads `PowrProf.dll` from System32 at run
time because the DLL can be absent from KnownDLLs. If the load fails,
`KORSAK_CAP_POWER_EVENTS` stays clear. Registration pins the containing module with
`GetModuleHandleExA` (`GET_MODULE_HANDLE_EX_FLAG_PIN`) (D10). An aborted suspend
with no wake notification could leave allocation closed until the next resume
event. Automated tests cover a second suspend after such an abort, but no real
aborted suspend has been tested. Windows capabilities do not change after init, so `on_caps_change`
never fires there.

PowrProf events carry no wake identifier, so the 50 ms clock test separates
wakes only by sleep time. If the fallback ended a wake's hold
and that wake's `AUTOMATIC` arrives only after the next `PBT_APMSUSPEND`, it
ends the new hold before sleep. A wake shorter than 50 ms resumes only on
`AUTOMATIC`, as in the guest runs. The late `AUTOMATIC` has not been observed. In the hardware runs every
callback ran on one thread. In one of them, `RESUMESUSPEND` arrived 18 ms before
`AUTOMATIC`: the fallback resumed the probe and Korsak coalesced the pair. `CallNtPowerInformation(LastWakeTime)` may
identify wakes but is unvalidated across S3 and S4.

Linux compares `CLOCK_BOOTTIME` with `CLOCK_MONOTONIC`. Windows compares
`GetTickCount64` with `QueryUnbiasedInterruptTime`. The D7 and D14 thresholds
still need calibration under NTP slew, VM pause and live migration.

## Source map

| Responsibility | Source |
| --- | --- |
| Public types and API | [korsak.h](../include/korsak.h) |
| State, registry, callbacks and Linux fork handling | [core.c](../src/core.c) |
| Mutexes, atomics and clocks | [platform.h](../src/platform.h) |
| Page mapping, locking and wiping | [memory_posix.c](../src/memory_posix.c), [memory_windows.c](../src/memory_windows.c) |
| OS power notifications | [power_logind.c](../src/power_logind.c), [power_windows.c](../src/power_windows.c) |

Linux maps pages with `mmap`, excludes them from core dumps with `madvise`
(`MADV_DONTDUMP`, plus best-effort `MADV_WIPEONFORK`, `MADV_UNMERGEABLE`
and `MADV_NOHUGEPAGE`), locks them with `mlock`,
wipes them with `explicit_bzero` (falling back to `memset` followed by a
compiler barrier with the mapping pointer as input and a memory clobber) and
releases them with `munmap`. Windows allocates and commits pages with
`VirtualAlloc`, locks them with `VirtualLock`, wipes them with
`SecureZeroMemory` and releases the reservation with `VirtualFree`.
