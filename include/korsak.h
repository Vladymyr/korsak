/*
 * Korsak locks secret memory and wipes it on free, shutdown and supported
 * pre-suspend events when the application quiesces. On Linux it also
 * excludes allocations from process core dumps. See docs/DESIGN.md for
 * the security guarantee and docs/LIMITATIONS.md for its limits.
 */
#ifndef KORSAK_INCLUDE_KORSAK_H_
#define KORSAK_INCLUDE_KORSAK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
/* Windows DLL consumers define KORSAK_SHARED. The shared CMake target sets it.
 */
#if defined(KORSAK_BUILDING) && defined(KORSAK_SHARED)
#define KORSAK_API __declspec(dllexport)
#elif defined(KORSAK_SHARED)
#define KORSAK_API __declspec(dllimport)
#else
#define KORSAK_API
#endif
#elif defined(KORSAK_BUILDING_STATIC)
#define KORSAK_API
#elif defined(__GNUC__) || defined(__clang__)
#define KORSAK_API __attribute__((visibility("default")))
#else
#define KORSAK_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Status values are fixed by the ABI. */
typedef enum korsak_status {
  KORSAK_OK = 0,
  KORSAK_ERR_INVALID = 1,     /* bad argument, zero size, unknown pointer */
  KORSAK_ERR_NOMEM = 2,       /* memory or address space exhausted */
  KORSAK_ERR_STATE = 3,       /* unavailable in the current lifecycle state,
                                 in this callback or after fork (see init) */
  KORSAK_ERR_SUSPENDING = 4,  /* allocation paused during a transition */
  KORSAK_ERR_LOCK = 5,        /* memory locking failed (e.g. RLIMIT_MEMLOCK) */
  KORSAK_ERR_NODUMP = 6,      /* core-dump exclusion failed */
  KORSAK_ERR_BACKEND = 7,     /* OS setup or resource release failure */
  KORSAK_ERR_UNSUPPORTED = 8, /* a required capability is unavailable */
  KORSAK_ERR_QUIESCE_REFUSED = 9 /* on_quiesce refused an application event */
} korsak_status;

typedef enum korsak_event {
  KORSAK_EVENT_SUSPEND = 1,
  KORSAK_EVENT_RESUME = 2
} korsak_event;

/* Sanitization results. */
typedef enum korsak_sanitize_result {
  KORSAK_SANITIZE_NONE = 0,   /* no sanitization event observed since init */
  KORSAK_SANITIZE_OK = 1,     /* all managed memory was zeroized and the
                                 clock check measured at most 50 ms of sleep
                                 between init or the last resume and the end
                                 of the wipe. The clocks might not show
                                 Windows Modern Standby. */
  KORSAK_SANITIZE_FAILED = 2, /* quiesce refused, sleep interrupted the wipe,
                                 or the clock check failed */
  KORSAK_SANITIZE_UNKNOWN = 3 /* a transition happened that Korsak could not
                                 handle (missed pre-suspend signal, backend
                                 lost mid-cycle). Never treat as OK. */
} korsak_sanitize_result;

/* Capabilities (bitmask) from korsak_capabilities(). Init sets the LOCK and
 * NODUMP bits from a one-page probe. They do not change later, so they do not
 * show a new limit or a lock that other code removed. Each allocation applies
 * its own protections or fails. On Linux, the other bits can change after
 * init. POWER_EVENTS does not promise an event for every sleep. For example, a
 * Windows service in session 0 gets none when Modern Standby starts, and a
 * Linux container does not see its host sleep. */
#define KORSAK_CAP_LOCK (1u << 0)         /* init could lock memory */
#define KORSAK_CAP_NODUMP (1u << 1)       /* init could exclude it from dumps */
#define KORSAK_CAP_POWER_EVENTS (1u << 2) /* power monitoring is active */
#define KORSAK_CAP_SUSPEND_DELAY (1u << 3) /* OS suspend delay held now */

/*
 * Callback contract
 *
 * Supply on_quiesce and on_resume. Korsak serializes all callbacks.
 * OS events use the Linux event thread or a Windows notification thread.
 * on_caps_change uses the Linux event thread, or the thread whose
 * korsak_notify ends the last hold. korsak_notify calls callbacks
 * synchronously on its caller's thread. If that is an event-loop thread, pause
 * directly in the callback. Work dispatched to the same loop cannot run until
 * the callback returns. on_quiesce and on_resume can run on different threads.
 * Use a gate flag with a mutex and condition variable across the pair. Do not
 * post a semaphore in on_resume. It can run without an accepted on_quiesce, and
 * the extra post would let a worker run during a later wipe.
 * Never hold a thread-owned lock across callbacks (including pthread_mutex,
 * pthread_rwlock, SRWLOCK or std::mutex). Never wait for a thread entering
 * korsak_notify or korsak_shutdown. Return normally from each callback.
 * Exceptions, Rust panics and longjmp across a callback are unsupported.
 * The Linux event thread blocks every signal except synchronous faults such as
 * SIGSEGV. Threads and processes created in its callbacks inherit that mask.
 * Do not call Korsak from a signal handler. Do not cancel a thread inside a
 * Korsak call (pthread_cancel). It can keep an internal lock, and later calls
 * then deadlock.
 *
 * Any callback may call korsak_free, korsak_capabilities,
 * korsak_last_sanitize and korsak_strerror. on_resume and on_caps_change may
 * allocate. korsak_alloc in on_quiesce returns KORSAK_ERR_SUSPENDING.
 * korsak_init, korsak_notify and korsak_shutdown in any callback return
 * KORSAK_ERR_STATE.
 *
 * on_quiesce(user, timeout_ms) runs before a suspend, hibernation or
 * application-requested wipe. Stop new sensitive operations and wait for
 * outstanding accesses to finish. Synchronize with the workers so every
 * completed access happens-before the callback returns. Keep managed memory
 * untouched until on_resume or final shutdown. While quiescing or holding a
 * transition, korsak_alloc returns KORSAK_ERR_SUSPENDING. korsak_free works.
 *
 * timeout_ms may be zero. In that case, quiesce immediately or refuse.
 * On Linux, Korsak reserves 50 ms for wiping. It estimates the remaining
 * time from signal dispatch, using logind's delay limit or 5 s if the property
 * is unavailable. A transport failure stops setup.
 * Windows estimates two seconds for the whole OS notification and
 * reserves time to wipe before returning. A late return risks
 * KORSAK_SANITIZE_FAILED. Return true to wipe every managed allocation, even if
 * suspension has already occurred. To refuse, undo any partial pause before
 * returning false. Korsak then leaves memory untouched and records
 * KORSAK_SANITIZE_FAILED. An application refusal may have no matching resume.
 * After an OS refusal, a Linux wake can overlap the next sleep. If managed
 * allocations are still unwiped, Korsak then calls on_quiesce again without
 * on_resume between the calls. timeout_ms is 0 unless Korsak already took a new
 * delay inhibitor before that sleep. The result of that retry is
 * KORSAK_SANITIZE_UNKNOWN, also if the application refuses again.
 * Another suspend event can also follow an OS refusal without a resume event,
 * for example after a cancelled sleep. Korsak then also calls on_quiesce again
 * if allocations are unwiped, with the usual result. timeout_ms is the usual
 * one on Windows and 0 on Linux.
 *
 * on_resume(user, result) runs when the last hold ends, including after an
 * OS refusal. Losing the backend during an OS hold sets the result to
 * KORSAK_SANITIZE_UNKNOWN even if an application hold delays the callback.
 * An unmatched OS wake also gives UNKNOWN when no hold exists or the next
 * prepare overlaps the wake.
 * Without an accepted quiesce, memory can still hold the secrets and workers
 * can still be using them. Synchronize with the workers before changing it.
 * Managed memory may be accessed again at the same addresses. After an accepted
 * quiesce, reconstruct secrets in the zeroed buffers only when safe. Backend
 * loss can trigger on_resume before sleep. In that case, independently verify
 * that it is safe to restore secrets. For any result other than
 * KORSAK_SANITIZE_OK, assume secrets may have been exposed or persisted.
 * on_resume can run without a user present, for example after a timer wake. If
 * restoring secrets requires the user, wait for reauthentication.
 *
 * on_caps_change(user, caps) is optional. It reports changes from the
 * capabilities at successful init or the last report. It runs only with
 * no holds, after on_resume if a transition just ended. A temporary drop
 * in SUSPEND_DELAY during a sleep cycle does not trigger a report. On Linux,
 * a lost system bus clears the power bits and is retried with backoff.
 * Windows capabilities do not change after init.
 */
typedef bool (*korsak_quiesce_fn)(void* user, uint32_t timeout_ms);
typedef void (*korsak_resume_fn)(void* user, korsak_sanitize_result result);
typedef void (*korsak_caps_fn)(void* user, uint32_t caps);

typedef struct korsak_config {
  korsak_quiesce_fn on_quiesce;  /* required */
  korsak_resume_fn on_resume;    /* required */
  korsak_caps_fn on_caps_change; /* optional, may be NULL */
  /* Callback context. Initialize it before init. It and the callback code must
   * stay valid until shutdown returns. */
  void* user;
  /* Checked only at init. Missing bits give KORSAK_ERR_UNSUPPORTED.
   * Unknown bits give KORSAK_ERR_INVALID. Capabilities may change later. */
  uint32_t required_caps;
  uint32_t flags; /* reserved, must be 0 */
} korsak_config;

/* API */

/* Start the instance and its power monitor. Thread-safe.
 * Each loaded copy of Korsak has one instance and its own application hold.
 * Use the same copy for all related calls. Give each copy one owner, which
 * calls init, korsak_notify and korsak_shutdown. If init fails, do not call
 * korsak_shutdown: it could stop the instance of another component. Components
 * that share an instance must all pause in its on_quiesce.
 * Callbacks can run before init returns.
 * KORSAK_OK can start inside a sleep transition. Allocation then returns
 * KORSAK_ERR_SUSPENDING, last_sanitize is UNKNOWN and on_resume can run
 * without a preceding on_quiesce. last_sanitize stays UNKNOWN after that
 * on_resume. Wait for resume before loading secrets (see korsak_alloc).
 * KORSAK_ERR_INVALID means NULL config, missing mandatory callbacks,
 * nonzero flags or unknown capability bits. Correct the configuration.
 * KORSAK_ERR_UNSUPPORTED means a required capability is missing. Do not
 * weaken requirements automatically. KORSAK_ERR_NOMEM means heap allocation
 * failed. KORSAK_ERR_BACKEND means OS setup or probe cleanup failed.
 * Failed startup leaves the instance off. Retry after fixing the cause.
 * Concurrent or repeated init returns KORSAK_ERR_STATE without changing
 * the existing instance. Reinitialize after
 * shutdown. Init can succeed with any capability missing unless required_caps
 * demands it. Without KORSAK_CAP_LOCK, or KORSAK_CAP_NODUMP on Linux,
 * allocations fail until the OS allows that protection.
 * On Windows, setting up monitoring loads PowrProf.dll from System32 and
 * pins the containing module until exit. Do not call init from DllMain.
 * On Linux, a child forked during an active instance or its startup or
 * teardown cannot use that instance or initialize a new one. It inherits
 * no delay hold. A child forked while Korsak is fully shut down may init.
 * After fork(), managed memory reads as zeros in the child. Never use it as a
 * key there. Fork or daemonize before init. Fork handlers of the application
 * must not use managed memory or call Korsak. If a pthread_atfork prepare
 * handler takes a lock that other threads hold while they call Korsak, register
 * it after the first successful init. Otherwise fork() can deadlock. */
KORSAK_API korsak_status korsak_init(const korsak_config* config);

/* Allocate size bytes of zero-filled, page-aligned, locked memory.
 * Do not change the protection, locking or mapping of the pages. Each wipe
 * writes to them, so a read-only page crashes the process before Korsak wipes
 * the remaining blocks. On Linux, munlockall() in any part of the process
 * unlocks every managed page, and Korsak cannot detect it.
 * Linux requires process core-dump exclusion. Windows has no per-region
 * equivalent and never advertises KORSAK_CAP_NODUMP. Failure to apply a
 * required protection fails the allocation. A Windows working-set quota
 * failure returns KORSAK_ERR_LOCK. The application owns the quota.
 * KORSAK_OK transfers the block to the caller. KORSAK_ERR_INVALID means
 * zero size or NULL out. KORSAK_ERR_STATE means no usable instance or an
 * instance change during allocation. On KORSAK_ERR_SUSPENDING, wait for resume
 * and retry. Count on_resume calls, read the count before korsak_alloc and wait
 * until it changes. Otherwise a resume just after the failed call is missed.
 * Use a timeout and then retry. A refused application SUSPEND reopens
 * allocation without on_resume if no other hold remains. Windows might send no
 * wake event after an aborted suspend.
 * KORSAK_ERR_NOMEM includes size overflow and mapping failure. Check page
 * size or OS configuration on KORSAK_ERR_BACKEND. On KORSAK_ERR_LOCK or
 * KORSAK_ERR_NODUMP, restore the required protection before retrying.
 * On failure no block is registered and *out is NULL if supplied. Thread-safe.
 */
KORSAK_API korsak_status korsak_alloc(size_t size, void** out);

/* Wipe and release ptr. The caller must first stop other accesses to it.
 * Korsak wipes the block under the registry lock and releases the block
 * after it unlocks the registry.
 * NULL returns KORSAK_OK in every state. Other pointers return
 * KORSAK_ERR_STATE when Korsak is not initialized or in a fork child. An
 * unknown or already freed pointer returns KORSAK_ERR_INVALID and is not
 * dereferenced. These errors leave the registry unchanged.
 * KORSAK_OK releases the allocation. KORSAK_ERR_BACKEND means the OS failed
 * to release an already wiped, deregistered mapping. Discard the pointer
 * in both cases. A retry in the same instance returns KORSAK_ERR_INVALID
 * unless the address has been reused. Thread-safe. */
KORSAK_API korsak_status korsak_free(void* ptr);

/* Forward an application power or session event even if KORSAK_CAP_POWER_EVENTS
 * is clear. Calls are thread-safe and serialized with OS events.
 *
 * SUSPEND acquires the single application hold. It reuses a completed wipe
 * under an existing hold or calls on_quiesce with budget_ms and wipes on
 * acceptance before returning. KORSAK_OK means the application holds the
 * transition. Query korsak_last_sanitize() to check whether the wipe was
 * timely. KORSAK_ERR_QUIESCE_REFUSED leaves memory untouched and adds no hold.
 * If the OS requests sleep during this on_quiesce, Korsak waits for it and
 * cannot shorten budget_ms. The OS can then sleep before the wipe. Keep the
 * pause short. The OS delay can be zero, and is about 2 s on Windows and 5 s by
 * default on Linux.
 *
 * RESUME ignores budget_ms and releases the application hold. It calls
 * on_resume only when no OS hold remains. An OS suspend that is already
 * waiting takes its hold first, so RESUME can return KORSAK_OK with on_resume
 * still to come after the OS wake. Do not wait for on_resume indefinitely:
 * Windows might send no wake event after an aborted suspend. For a one-shot
 * wipe, send RESUME after a successful SUSPEND. Duplicate SUSPEND and unmatched
 * RESUME return KORSAK_ERR_STATE. An unknown event returns KORSAK_ERR_INVALID.
 * Neither changes the holds. KORSAK_OK on RESUME releases the application hold.
 * KORSAK_ERR_STATE also covers an unavailable instance or shutdown canceling
 * either event. Shutdown discards holds and can wipe after a refusal.
 * Only pair RESUME with a successful SUSPEND. */
KORSAK_API korsak_status korsak_notify(korsak_event event, uint32_t budget_ms);

/* Stop new events, discard outstanding holds and wait for callbacks already
 * admitted. An admitted on_resume or on_caps_change may still allocate until
 * it returns.
 * Wipe remaining allocations before releasing the OS suspend delay, then
 * stop monitoring and release the allocations. The caller must ensure other
 * threads have stopped accessing managed memory. Shutdown does not wait for
 * korsak_free() calls on other threads to return. If release must complete
 * before shutdown, wait for those calls to return before calling
 * korsak_shutdown(). KORSAK_ERR_STATE means there is no active instance,
 * another lifecycle call is in progress or this caller cannot shut down.
 * That call changes nothing. KORSAK_OK and KORSAK_ERR_BACKEND both leave
 * the instance off and all pointers invalid. The latter reports failed
 * OS cleanup. Investigate it before reinitializing.
 * On Windows, do not call shutdown from DllMain or a static destructor of a
 * DLL. It can deadlock, or fail without a wipe. Call it before main returns and
 * before you unload a DLL that contains the callbacks. */
KORSAK_API korsak_status korsak_shutdown(void);

/* Return the KORSAK_CAP_* bitmask without locking. Returns 0 before
 * init, after shutdown or in a child forked from an active instance.
 * Windows never advertises KORSAK_CAP_SUSPEND_DELAY. */
KORSAK_API uint32_t korsak_capabilities(void);

/* Return the latest sanitization result, or KORSAK_SANITIZE_NONE if none
 * since init, after shutdown or in a child forked from an active instance.
 * While active, a clock check reports KORSAK_SANITIZE_UNKNOWN once sleep
 * that bypassed notification (such as a direct /sys/power/state write) adds
 * up to more than 1 s since init or the last resume, or if the clock cannot
 * be read. Shorter bypassing sleep leaves the previous result.
 * The query preserves memory and the awake clock baseline. Thread-safe and
 * callable from callbacks. */
KORSAK_API korsak_sanitize_result korsak_last_sanitize(void);

/* Static, human-readable description of a status code. Never NULL. */
KORSAK_API const char* korsak_strerror(korsak_status status);

#ifdef __cplusplus
}
#endif

#endif  // KORSAK_INCLUDE_KORSAK_H_
