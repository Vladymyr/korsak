#include "internal.h"
#include "platform.h"

#include <powrprof.h>

/* Older MinGW headers declare the functions but omit the callback ABI. */
#ifndef DEVICE_NOTIFY_CALLBACK
#define DEVICE_NOTIFY_CALLBACK 2
typedef struct {
  ULONG(CALLBACK* Callback)(void*, ULONG, void*);
  void* Context;
} DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS;
#endif

/* Sleep-bias growth above this counts as time asleep. Below it, two resume
 * events belong to the same wake and are coalesced. */
enum { SLEEP_BIAS_THRESHOLD_USEC = 50000 };

/* The callback must finish the suspend transaction before returning to
 * Windows. Serialize OS callbacks here without holding either core lock.
 * The core rejects callback calls to init/shutdown before either can block
 * on this lock. The registration handle itself belongs to init/shutdown. */
static korsak_mutex g_dispatch = KORSAK_MUTEX_INIT;
static HPOWERNOTIFY g_registration;
static DWORD(WINAPI* g_register)(DWORD, HANDLE, PHPOWERNOTIFY);
static DWORD(WINAPI* g_unregister)(HPOWERNOTIFY);
static uintptr_t g_next_cookie = 1;
static uintptr_t g_active_cookie;
static ULONG g_resume_event;
static int64_t g_fallback_bias;
static int64_t g_suspend_bias;
static bool g_suspend_bias_valid;
static bool g_suspend_seen; /* PBT_APMSUSPEND delivered, resume not yet */

/* Bound the time spent asleep so far (biased - unbiased clock). The unbiased
 * clock is read on both sides of the biased one: biased minus the first read
 * is an upper bound and biased minus the second read is a lower bound, however
 * long the thread was preempted between reads. Retries only tighten the
 * bracket. Callers compare a lower bound with an earlier upper bound to avoid
 * overstating sleep, or the reverse to avoid understating it. A single
 * one-sided sample could fake sleep: preemption after the biased read at
 * suspend would lower the baseline and look like sleep at the next read. */
static bool sleep_bias(bool upper, int64_t* bias) {
  for (int attempt = 0; attempt < 4; ++attempt) {
    uint64_t a, biased, c;
    if (!korsak_clock_usec(false, &a) || !korsak_clock_usec(true, &biased) ||
        !korsak_clock_usec(false, &c)) {
      return false;
    }
    if (c - a <= 1000u || attempt == 3) {
      *bias = (int64_t)biased - (int64_t)(upper ? a : c);
      return true;
    }
  }
  return false;
}

static ULONG CALLBACK power_callback(void* context, ULONG event,
                                     void* setting) {
  (void)setting;
  uint64_t received_at = 0;
  bool timed =
      event == PBT_APMSUSPEND && korsak_clock_usec(false, &received_at);

  korsak_mutex_lock(&g_dispatch);
  if (g_active_cookie != 0 && (uintptr_t)context == g_active_cookie) {
    switch (event) {
      case PBT_APMSUSPEND:
        g_resume_event = 0;
        g_suspend_seen = true;
        /* Upper bound: the fallback below must not overstate sleep. */
        g_suspend_bias_valid = sleep_bias(true, &g_suspend_bias);
        korsak_power_prepare(timed ? 2000000 : 0, received_at, false);
        break;
      case PBT_APMRESUMEAUTOMATIC:
        /* Windows usually sends AUTOMATIC first. If the user-resume callback
         * got here ahead of it, coalesce the pair unless another sleep
         * intervened. Normally every AUTOMATIC denotes a new wake,
         * including a wake for which no suspend event was delivered. */
        {
          /* Fail open: if the clock cannot be read, do not coalesce
           * (an extra UNKNOWN resume is safe, a lost one is not).
           * An upper bound now against the fallback's lower bound
           * can only overstate sleep, which also errs toward not
           * coalescing. */
          int64_t bias;
          if (g_resume_event == PBT_APMRESUMESUSPEND &&
              sleep_bias(true, &bias) &&
              bias - g_fallback_bias <= SLEEP_BIAS_THRESHOLD_USEC) {
            g_resume_event = event;
          } else if (korsak_power_resume()) {
            g_resume_event = event;
          }
          g_suspend_seen = false;
          g_suspend_bias_valid = false;
        }
        break;
      case PBT_APMRESUMESUSPEND:
        /* User interaction can follow an unattended wake much later,
         * even one that predates korsak_init or arrives after the next
         * suspend. Use this event only as the fallback for a suspend we
         * saw whose AUTOMATIC resume has not arrived yet, and only once
         * sleep time has actually elapsed since that suspend. A lower
         * bound now against the suspend's upper bound can only understate
         * sleep. Fail closed on clock error; AUTOMATIC will still resume. */
        if (g_resume_event == 0 && g_suspend_seen && g_suspend_bias_valid) {
          int64_t bias = 0;
          if (sleep_bias(false, &bias) &&
              bias - g_suspend_bias > SLEEP_BIAS_THRESHOLD_USEC &&
              korsak_power_resume()) {
            g_fallback_bias = bias;
            g_resume_event = event;
            g_suspend_seen = false;
            g_suspend_bias_valid = false;
          }
        }
        break;
    }
  }
  korsak_mutex_unlock(&g_dispatch);
  return ERROR_SUCCESS;
}

/* PowrProf can be absent from KnownDLLs. A normal import would then load a copy
 * planted beside the executable. Keep the library loaded: callbacks can still
 * be returning through it after unregistration. */
static bool load_powrprof(void) {
  if (g_register) {
    return true;
  }
  HMODULE library =
      LoadLibraryExW(L"powrprof.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!library) {
    return false;
  }
  FARPROC register_proc =
      GetProcAddress(library, "PowerRegisterSuspendResumeNotification");
  FARPROC unregister_proc =
      GetProcAddress(library, "PowerUnregisterSuspendResumeNotification");
  if (!register_proc || !unregister_proc) {
    FreeLibrary(library);
    return false;
  }
  /* The void (*)(void) step avoids GCC's -Wcast-function-type. */
  g_unregister = (DWORD(WINAPI*)(HPOWERNOTIFY))(void (*)(void))unregister_proc;
  g_register = (DWORD(WINAPI*)(DWORD, HANDLE, PHPOWERNOTIFY))(
      void (*)(void))register_proc;
  return true;
}

static bool unregister_notification(void) {
  if (g_registration && g_unregister(g_registration) != ERROR_SUCCESS) {
    return false;
  }
  g_registration = NULL;
  return true;
}

bool korsak_power_start(void) {
  /* Match ELF NODELETE on Windows. The OS may have entered a callback
   * thunk that has not acquired g_dispatch yet, even if its registration
   * no longer admits application callbacks. */
  HMODULE module;
  if (!load_powrprof() || !unregister_notification() ||
      !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_PIN,
                          (LPCSTR)&g_dispatch, &module)) {
    return true; /* Memory services can operate without notifications. */
  }

  /* Tokens are opaque pointer-sized values. Odd values stay nonzero. */
  g_next_cookie += 2;
  korsak_mutex_lock(&g_dispatch);
  g_resume_event = 0;
  g_suspend_seen = false;
  g_suspend_bias = 0;
  g_suspend_bias_valid = false;
  g_active_cookie = g_next_cookie;
  korsak_mutex_unlock(&g_dispatch);

  DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS subscription = {
      .Callback = power_callback, .Context = (void*)g_next_cookie};
  HPOWERNOTIFY registration;
  if (g_register(DEVICE_NOTIFY_CALLBACK, &subscription, &registration) ==
      ERROR_SUCCESS) {
    g_registration = registration;
    korsak_power_set_events(true);
  } else {
    korsak_mutex_lock(&g_dispatch);
    g_active_cookie = 0;
    korsak_mutex_unlock(&g_dispatch);
  }
  return true;
}

bool korsak_power_stop(void) {
  /* Taking the dispatch lock drains any application callback already
   * admitted. Core state is STOPPING and its lock has been released.
   * Do not hold the dispatch lock while PowrProf unregisters. */
  korsak_mutex_lock(&g_dispatch);
  g_active_cookie = 0;
  korsak_mutex_unlock(&g_dispatch);

  bool stopped = unregister_notification();
  korsak_power_set_events(false);
  return stopped;
}
