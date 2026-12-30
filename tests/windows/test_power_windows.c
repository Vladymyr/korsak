/* Drive the production callback with synthetic PowrProf notifications. */
#include "korsak.h"

#include <windows.h>
#include <powerbase.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                     \
  do {                                                                  \
    if (!(expr)) {                                                      \
      fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
      exit(EXIT_FAILURE);                                               \
    }                                                                   \
  } while (0)

enum { BLOCK_SIZE = 64, WAIT_MS = 5000, APP_BUDGET = 321 };
static const DWORD callback_flag = 2;

struct notification {
  ULONG(CALLBACK* callback)(void*, ULONG, void*);
  void* context;
};

static struct notification g_notification;
static bool g_suspend_on_register;
static bool g_resume_on_register;
static bool g_registration_fails;
static bool fail_unregister, fail_pin, fail_lock, fail_load;
static bool registered;
static unsigned pins;
static SIZE_T g_locked_size;
extern BOOL(WINAPI* __real___imp_VirtualLock)(LPVOID, SIZE_T);
static BOOL WINAPI lock_pages(LPVOID addr, SIZE_T size) {
  g_locked_size = size;
  return !fail_lock && __real___imp_VirtualLock(addr, size);
}
BOOL(WINAPI* __wrap___imp_VirtualLock)(LPVOID, SIZE_T) = lock_pages;
extern BOOL(WINAPI* __real___imp_GetModuleHandleExA)(DWORD, LPCSTR, HMODULE*);
static BOOL WINAPI pin(DWORD flags, LPCSTR name, HMODULE* module) {
  CHECK(flags == (GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                  GET_MODULE_HANDLE_EX_FLAG_PIN));
  pins++;
  return !fail_pin && __real___imp_GetModuleHandleExA(flags, name, module);
}
BOOL(WINAPI* __wrap___imp_GetModuleHandleExA)(DWORD, LPCSTR, HMODULE*) = pin;
static ULONGLONG g_added_sleep_ms;
/* Shutdown must wipe this before it stops the backend. */
static const volatile unsigned char* g_wiped_before_unregister;
static HANDLE inspected;

static void send_event(struct notification notification, ULONG event) {
  CHECK(notification.callback(notification.context, event, NULL) ==
        ERROR_SUCCESS);
}

static DWORD WINAPI register_notification(DWORD flags, HANDLE recipient,
                                          PHPOWERNOTIFY registration) {
  CHECK(flags == callback_flag);
  CHECK(!registered); /* Init first retries a failed unregistration. */
  if (g_registration_fails) {
    return ERROR_ACCESS_DENIED;
  }
  memcpy(&g_notification, recipient, sizeof(g_notification));
  *registration = &g_notification;
  registered = true;
  if (g_suspend_on_register) {
    send_event(g_notification, PBT_APMSUSPEND);
  }
  if (g_resume_on_register) {
    send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  }
  return ERROR_SUCCESS;
}

static DWORD WINAPI unregister_notification(HPOWERNOTIFY registration) {
  CHECK(registration == &g_notification);
  if (fail_unregister) return ERROR_ACCESS_DENIED;
  if (inspected)
    CHECK(WaitForSingleObject(inspected, WAIT_MS) == WAIT_OBJECT_0);
  for (size_t i = 0; g_wiped_before_unregister && i < BLOCK_SIZE; ++i) {
    CHECK(g_wiped_before_unregister[i] == 0);
  }
  registered = false;
  /* Model a notification racing unregistration. */
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  return ERROR_SUCCESS;
}

/* PowrProf must come from System32, never from the executable's directory. */
extern HMODULE(WINAPI* __real___imp_LoadLibraryExW)(LPCWSTR, HANDLE, DWORD);
static HMODULE WINAPI load_library(LPCWSTR name, HANDLE file, DWORD flags) {
  CHECK(flags == LOAD_LIBRARY_SEARCH_SYSTEM32);
  return fail_load ? NULL : __real___imp_LoadLibraryExW(name, file, flags);
}
HMODULE(WINAPI* __wrap___imp_LoadLibraryExW)
(LPCWSTR, HANDLE, DWORD) = load_library;

extern FARPROC(WINAPI* __real___imp_GetProcAddress)(HMODULE, LPCSTR);
static FARPROC WINAPI resolve(HMODULE module, LPCSTR name) {
  FARPROC proc = __real___imp_GetProcAddress(module, name);
  if (strcmp(name, "PowerRegisterSuspendResumeNotification") == 0) {
    CHECK(proc);
    return (FARPROC)(void (*)(void))register_notification;
  }
  if (strcmp(name, "PowerUnregisterSuspendResumeNotification") == 0) {
    CHECK(proc);
    return (FARPROC)(void (*)(void))unregister_notification;
  }
  return proc;
}
FARPROC(WINAPI* __wrap___imp_GetProcAddress)(HMODULE, LPCSTR) = resolve;

/* Simulated awake time advances both clocks. g_preempt_reads makes that many
 * following biased reads each lose PREEMPT_MS to preemption right after the
 * read, before the next unbiased read. */
enum { PREEMPT_MS = 64 };
static ULONGLONG g_added_awake_ms;
static unsigned g_preempt_reads;
/* The same number of losses, but between the first unbiased read and the
 * biased read. */
static unsigned g_preempt_before_reads;
static bool g_awake_clock_fails;

extern ULONGLONG(WINAPI* __real___imp_GetTickCount64)(void);
extern BOOL(WINAPI* __real___imp_QueryUnbiasedInterruptTime)(PULONGLONG);

/* Send an OS suspend while this thread holds the core lock after its wipe.
 * The clock check there makes the first biased read of an application SUSPEND.
 * Continue only when the OS thread is about to wait for that lock. */
static DWORD g_wiping_thread;
static PSRWLOCK g_core_lock;
static HANDLE g_late_suspend, g_lock_wait;
static unsigned WINAPI suspend_worker(void* arg);
/* MinGW-w64 headers can declare this function without dllimport, so wrap both
 * the direct call and the import. */
extern void(WINAPI* __real___imp_AcquireSRWLockExclusive)(PSRWLOCK);
VOID WINAPI __wrap_AcquireSRWLockExclusive(PSRWLOCK lock);
VOID WINAPI __wrap_AcquireSRWLockExclusive(PSRWLOCK lock) {
  if (g_wiping_thread == GetCurrentThreadId()) {
    if (!g_late_suspend) g_core_lock = lock;
  } else if (g_core_lock && lock == g_core_lock) {
    CHECK(SetEvent(g_lock_wait));
  }
  __real___imp_AcquireSRWLockExclusive(lock);
}
void(WINAPI* __wrap___imp_AcquireSRWLockExclusive)(PSRWLOCK) =
    __wrap_AcquireSRWLockExclusive;

static void send_late_suspend(void) {
  if (g_wiping_thread != GetCurrentThreadId() || g_late_suspend) return;
  g_late_suspend =
      (HANDLE)_beginthreadex(NULL, 0, suspend_worker, NULL, 0, NULL);
  CHECK(g_late_suspend &&
        WaitForSingleObject(g_lock_wait, WAIT_MS) == WAIT_OBJECT_0);
}

static ULONGLONG WINAPI uptime_with_simulated_sleep(void) {
  send_late_suspend();
  if (g_preempt_before_reads > 0) {
    --g_preempt_before_reads;
    g_added_awake_ms += PREEMPT_MS;
  }
  ULONGLONG now =
      __real___imp_GetTickCount64() + g_added_awake_ms + g_added_sleep_ms;
  if (g_preempt_reads > 0) {
    --g_preempt_reads;
    g_added_awake_ms += PREEMPT_MS;
  }
  return now;
}

static BOOL WINAPI awake_time_with_simulated_preemption(PULONGLONG ticks) {
  if (g_awake_clock_fails || !__real___imp_QueryUnbiasedInterruptTime(ticks)) {
    return FALSE;
  }
  *ticks += g_added_awake_ms * 10000u; /* 100 ns units */
  return TRUE;
}

ULONGLONG(WINAPI* __wrap___imp_GetTickCount64)
(void) = uptime_with_simulated_sleep;
BOOL(WINAPI* __wrap___imp_QueryUnbiasedInterruptTime)
(PULONGLONG) = awake_time_with_simulated_preemption;

/* Signaled when a thread is about to wait for another event in the core. The
 * caller still holds the core lock, which the wait releases atomically. */
static HANDLE g_core_wait;
extern BOOL(WINAPI* __real___imp_SleepConditionVariableSRW)(PCONDITION_VARIABLE,
                                                            PSRWLOCK, DWORD,
                                                            ULONG);
static BOOL WINAPI observe_core_wait(PCONDITION_VARIABLE cond, PSRWLOCK lock,
                                     DWORD timeout, ULONG flags) {
  if (g_core_wait) CHECK(SetEvent(g_core_wait));
  return __real___imp_SleepConditionVariableSRW(cond, lock, timeout, flags);
}
BOOL(WINAPI* __wrap___imp_SleepConditionVariableSRW)
(PCONDITION_VARIABLE, PSRWLOCK, DWORD, ULONG) = observe_core_wait;

struct callbacks {
  unsigned quiesces;
  unsigned resumes;
  korsak_sanitize_result result;
  bool accept;
  bool app_quiesce;
  DWORD quiesce_thread;
  DWORD resume_thread;
  ULONGLONG sleep_in_quiesce_ms;
  HANDLE quiesce_entered;
  HANDLE quiesce_continue;
};

static bool on_quiesce(void* user, uint32_t timeout_ms) {
  struct callbacks* state = user;
  ++state->quiesces;
  state->quiesce_thread = GetCurrentThreadId();
  if (state->app_quiesce) {
    CHECK(timeout_ms == APP_BUDGET);
  } else {
    CHECK(timeout_ms > 0 && timeout_ms <= 1950);
  }
  CHECK(korsak_init(NULL) == KORSAK_ERR_STATE);
  CHECK(korsak_shutdown() == KORSAK_ERR_STATE);
  CHECK(korsak_notify(KORSAK_EVENT_RESUME, 0) == KORSAK_ERR_STATE);
  void* out;
  CHECK(korsak_alloc(1, &out) == KORSAK_ERR_SUSPENDING);
  if (state->quiesce_entered) {
    CHECK(SetEvent(state->quiesce_entered));
    CHECK(WaitForSingleObject(state->quiesce_continue, WAIT_MS) ==
          WAIT_OBJECT_0);
  }
  if (state->sleep_in_quiesce_ms) {
    g_added_sleep_ms += state->sleep_in_quiesce_ms;
  }
  return state->accept;
}

static void on_resume(void* user, korsak_sanitize_result result) {
  struct callbacks* state = user;
  ++state->resumes;
  state->resume_thread = GetCurrentThreadId();
  state->result = result;
  CHECK(korsak_shutdown() == KORSAK_ERR_STATE);
  CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, 0) == KORSAK_ERR_STATE);
  void* block;
  CHECK(korsak_alloc(1, &block) == KORSAK_OK);
  CHECK(korsak_free(block) == KORSAK_OK);
}

static unsigned WINAPI suspend_worker(void* arg) {
  (void)arg;
  send_event(g_notification, PBT_APMSUSPEND);
  if (inspected) {
    for (size_t i = 0; i < BLOCK_SIZE; i++)
      CHECK(g_wiped_before_unregister[i] == 0);
    CHECK(SetEvent(inspected));
  }
  return 0;
}

static unsigned WINAPI app_suspend_worker(void* arg) {
  korsak_status expected = *(korsak_status*)arg;
  CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, APP_BUDGET) == expected);
  return 0;
}

static unsigned WINAPI app_one_shot_worker(void* arg) {
  (void)arg;
  CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, APP_BUDGET) == KORSAK_OK);
  CHECK(korsak_notify(KORSAK_EVENT_RESUME, 0) == KORSAK_OK);
  return 0;
}

static unsigned WINAPI shutdown_worker(void* arg) {
  (void)arg;
  CHECK(korsak_shutdown() == KORSAK_OK);
  return 0;
}

static void verify_shutdown_during_quiesce(struct callbacks* state) {
  state->quiesce_entered = CreateEventW(NULL, TRUE, FALSE, NULL);
  state->quiesce_continue = CreateEventW(NULL, TRUE, FALSE, NULL);
  CHECK(state->quiesce_entered && state->quiesce_continue);
  korsak_status expected = KORSAK_ERR_STATE;
  HANDLE suspend = (HANDLE)_beginthreadex(
      NULL, 0, state->app_quiesce ? app_suspend_worker : suspend_worker,
      &expected, 0, NULL);
  CHECK(suspend &&
        WaitForSingleObject(state->quiesce_entered, WAIT_MS) == WAIT_OBJECT_0);
  HANDLE os = NULL;
  if (state->app_quiesce && (korsak_capabilities() & KORSAK_CAP_POWER_EVENTS)) {
    os = (HANDLE)_beginthreadex(NULL, 0, suspend_worker, NULL, 0, NULL);
    CHECK(os && WaitForSingleObject(os, 25) == WAIT_TIMEOUT);
  }
  HANDLE stop = (HANDLE)_beginthreadex(NULL, 0, shutdown_worker, NULL, 0, NULL);
  CHECK(stop);

  ULONGLONG deadline = GetTickCount64() + WAIT_MS;
  for (;;) {
    void* out;
    korsak_status status = korsak_alloc(1, &out);
    if (status == KORSAK_ERR_STATE) {
      break;
    }
    CHECK(status == KORSAK_ERR_SUSPENDING && GetTickCount64() < deadline);
    Sleep(1);
  }
  CHECK(WaitForSingleObject(stop, 0) == WAIT_TIMEOUT);
  if (os) {
    CHECK(WaitForSingleObject(os, 0) == WAIT_TIMEOUT);
  }
  CHECK(SetEvent(state->quiesce_continue));
  CHECK(WaitForSingleObject(suspend, WAIT_MS) == WAIT_OBJECT_0);
  if (os) {
    CHECK(WaitForSingleObject(os, WAIT_MS) == WAIT_OBJECT_0 && CloseHandle(os));
  }
  CHECK(WaitForSingleObject(stop, WAIT_MS) == WAIT_OBJECT_0);
  CHECK(CloseHandle(suspend) && CloseHandle(stop));
  CHECK(CloseHandle(state->quiesce_entered) &&
        CloseHandle(state->quiesce_continue));
  state->quiesce_entered = NULL;
  state->quiesce_continue = NULL;
}

static void verify_application_events(void) {
  struct callbacks state = {.app_quiesce = true};
  korsak_config config = {.on_quiesce = on_quiesce,
                          .on_resume = on_resume,
                          .user = &state,
                          .required_caps = KORSAK_CAP_LOCK};
  g_registration_fails = true;
  CHECK(korsak_init(&config) == KORSAK_OK);
  CHECK(!(korsak_capabilities() & KORSAK_CAP_POWER_EVENTS));
  CHECK(korsak_notify((korsak_event)0, 0) == KORSAK_ERR_INVALID);
  CHECK(korsak_notify(KORSAK_EVENT_RESUME, 0) == KORSAK_ERR_STATE);
  unsigned char zero[BLOCK_SIZE] = {0};
  void* block;
  CHECK(korsak_alloc(BLOCK_SIZE, &block) == KORSAK_OK);
  memset(block, 0xa5, BLOCK_SIZE);
  CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, APP_BUDGET) ==
        KORSAK_ERR_QUIESCE_REFUSED);
  CHECK(korsak_last_sanitize() == KORSAK_SANITIZE_FAILED);
  CHECK(((unsigned char*)block)[0] == 0xa5);
  CHECK(korsak_notify(KORSAK_EVENT_RESUME, 0) == KORSAK_ERR_STATE);

  state.accept = true;
  CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, APP_BUDGET) == KORSAK_OK);
  CHECK(memcmp(block, zero, sizeof(zero)) == 0);
  CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, APP_BUDGET) == KORSAK_ERR_STATE);
  void* out;
  CHECK(korsak_alloc(1, &out) == KORSAK_ERR_SUSPENDING);
  CHECK(korsak_notify(KORSAK_EVENT_RESUME, UINT32_MAX) == KORSAK_OK);
  CHECK(state.quiesces == 2 && state.resumes == 1 &&
        state.result == KORSAK_SANITIZE_OK);
  CHECK(state.quiesce_thread == GetCurrentThreadId() &&
        state.resume_thread == GetCurrentThreadId());

  verify_shutdown_during_quiesce(&state);
  CHECK(state.quiesces == 3 && state.resumes == 1);
  CHECK(korsak_init(&config) == KORSAK_OK);
  CHECK(korsak_notify(KORSAK_EVENT_RESUME, 0) == KORSAK_ERR_STATE);
  CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, APP_BUDGET) == KORSAK_OK);
  CHECK(korsak_shutdown() == KORSAK_OK);
  CHECK(state.quiesces == 4 && state.resumes == 1);
  g_registration_fails = false;
}

static void verify_shared_holds(void) {
  struct callbacks state = {.accept = true, .app_quiesce = true};
  korsak_config config = {.on_quiesce = on_quiesce,
                          .on_resume = on_resume,
                          .user = &state,
                          .required_caps = KORSAK_CAP_POWER_EVENTS};
  CHECK(korsak_init(&config) == KORSAK_OK);
  {
    /* User presence after an unattended wake that predates init is not
     * a new wake: no on_resume, result stays NONE. */
    unsigned resumes_before = state.resumes;
    send_event(g_notification, PBT_APMRESUMESUSPEND);
    CHECK(state.resumes == resumes_before);
    CHECK(korsak_last_sanitize() == KORSAK_SANITIZE_NONE);
  }
  unsigned char zero[BLOCK_SIZE] = {0};
  void *block, *out;
  CHECK(korsak_alloc(BLOCK_SIZE, &block) == KORSAK_OK);
  memset(block, 0xa5, BLOCK_SIZE);
  CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, APP_BUDGET) == KORSAK_OK);
  CHECK(memcmp(block, zero, sizeof(zero)) == 0);
  g_added_sleep_ms += 1500;
  send_event(g_notification, PBT_APMSUSPEND);
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  send_event(g_notification, PBT_APMRESUMESUSPEND);
  CHECK(state.quiesces == 1 && state.resumes == 0);
  CHECK(korsak_last_sanitize() == KORSAK_SANITIZE_OK);
  CHECK(korsak_alloc(1, &out) == KORSAK_ERR_SUSPENDING);
  CHECK(korsak_notify(KORSAK_EVENT_RESUME, 0) == KORSAK_OK);
  CHECK(state.resumes == 1 && state.result == KORSAK_SANITIZE_OK);

  state.app_quiesce = false;
  state.accept = false;
  memset(block, 0xa5, BLOCK_SIZE);
  send_event(g_notification, PBT_APMSUSPEND);
  CHECK(korsak_last_sanitize() == KORSAK_SANITIZE_FAILED);
  state.app_quiesce = true;
  CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, APP_BUDGET) ==
        KORSAK_ERR_QUIESCE_REFUSED);
  CHECK(((unsigned char*)block)[0] == 0xa5);
  CHECK(korsak_alloc(1, &out) == KORSAK_ERR_SUSPENDING);
  state.accept = true;
  CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, APP_BUDGET) == KORSAK_OK);
  CHECK(memcmp(block, zero, sizeof(zero)) == 0);
  CHECK(korsak_notify(KORSAK_EVENT_RESUME, 0) == KORSAK_OK);
  CHECK(state.quiesces == 4 && state.resumes == 1);
  CHECK(korsak_alloc(1, &out) == KORSAK_ERR_SUSPENDING);
  g_added_sleep_ms += 1500;
  send_event(g_notification, PBT_APMRESUMESUSPEND);
  CHECK(state.resumes == 2 && state.result == KORSAK_SANITIZE_OK);
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  CHECK(state.resumes == 2 && state.result == KORSAK_SANITIZE_OK);

  state.quiesce_entered = CreateEventW(NULL, TRUE, FALSE, NULL);
  state.quiesce_continue = CreateEventW(NULL, TRUE, FALSE, NULL);
  CHECK(state.quiesce_entered && state.quiesce_continue);
  korsak_status expected = KORSAK_OK;
  HANDLE app =
      (HANDLE)_beginthreadex(NULL, 0, app_suspend_worker, &expected, 0, NULL);
  CHECK(app &&
        WaitForSingleObject(state.quiesce_entered, WAIT_MS) == WAIT_OBJECT_0);
  HANDLE os = (HANDLE)_beginthreadex(NULL, 0, suspend_worker, NULL, 0, NULL);
  CHECK(os && WaitForSingleObject(os, 25) == WAIT_TIMEOUT);
  CHECK(SetEvent(state.quiesce_continue));
  CHECK(WaitForSingleObject(app, WAIT_MS) == WAIT_OBJECT_0);
  CHECK(WaitForSingleObject(os, WAIT_MS) == WAIT_OBJECT_0);
  CHECK(CloseHandle(app) && CloseHandle(os));
  CHECK(CloseHandle(state.quiesce_entered) &&
        CloseHandle(state.quiesce_continue));
  state.quiesce_entered = NULL;
  state.quiesce_continue = NULL;
  CHECK(state.quiesces == 5 && state.resumes == 2);
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  CHECK(state.resumes == 2);
  CHECK(korsak_notify(KORSAK_EVENT_RESUME, 0) == KORSAK_OK);
  CHECK(state.resumes == 3 && state.result == KORSAK_SANITIZE_OK);
  verify_shutdown_during_quiesce(&state);
  CHECK(state.quiesces == 6 && state.resumes == 3);
}

/* An application RESUME must not overtake an OS suspend that already waits.
 * Otherwise on_resume could rebuild secrets just before sleep. The order of the
 * two threads after quiesce is a race, so repeat it. */
static void verify_waiting_os_suspend_goes_first(void) {
  enum { ROUNDS = 20 };
  struct callbacks state = {.accept = true, .app_quiesce = true};
  korsak_config config = {.on_quiesce = on_quiesce,
                          .on_resume = on_resume,
                          .user = &state,
                          .required_caps = KORSAK_CAP_POWER_EVENTS};
  CHECK(korsak_init(&config) == KORSAK_OK);
  unsigned char zero[BLOCK_SIZE] = {0};
  void *block, *out;
  CHECK(korsak_alloc(BLOCK_SIZE, &block) == KORSAK_OK);
  state.quiesce_entered = CreateEventW(NULL, FALSE, FALSE, NULL);
  state.quiesce_continue = CreateEventW(NULL, FALSE, FALSE, NULL);
  HANDLE core_wait = CreateEventW(NULL, FALSE, FALSE, NULL);
  CHECK(state.quiesce_entered && state.quiesce_continue && core_wait);
  for (unsigned round = 1; round <= ROUNDS; ++round) {
    memset(block, 0xa5, BLOCK_SIZE);
    HANDLE app =
        (HANDLE)_beginthreadex(NULL, 0, app_one_shot_worker, NULL, 0, NULL);
    CHECK(app &&
          WaitForSingleObject(state.quiesce_entered, WAIT_MS) == WAIT_OBJECT_0);
    CHECK(ResetEvent(core_wait));
    g_core_wait = core_wait;
    HANDLE os = (HANDLE)_beginthreadex(NULL, 0, suspend_worker, NULL, 0, NULL);
    CHECK(os && WaitForSingleObject(core_wait, WAIT_MS) == WAIT_OBJECT_0);
    CHECK(SetEvent(state.quiesce_continue));
    CHECK(WaitForSingleObject(app, WAIT_MS) == WAIT_OBJECT_0);
    CHECK(WaitForSingleObject(os, WAIT_MS) == WAIT_OBJECT_0);
    CHECK(CloseHandle(app) && CloseHandle(os));
    g_core_wait = NULL;
    CHECK(state.quiesces == round && state.resumes == round - 1);
    CHECK(memcmp(block, zero, sizeof(zero)) == 0);
    CHECK(korsak_alloc(1, &out) == KORSAK_ERR_SUSPENDING);
    send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
    CHECK(state.resumes == round && state.result == KORSAK_SANITIZE_OK);
  }
  CHECK(CloseHandle(core_wait) && CloseHandle(state.quiesce_entered) &&
        CloseHandle(state.quiesce_continue));
  CHECK(korsak_shutdown() == KORSAK_OK);
}

/* The same rule applies when the OS suspend arrives during the application's
 * wipe and waits for the core lock instead of the event. */
static void verify_os_suspend_during_wipe_goes_first(void) {
  enum { ROUNDS = 20 };
  struct callbacks state = {.accept = true, .app_quiesce = true};
  korsak_config config = {.on_quiesce = on_quiesce,
                          .on_resume = on_resume,
                          .user = &state,
                          .required_caps = KORSAK_CAP_POWER_EVENTS};
  CHECK(korsak_init(&config) == KORSAK_OK);
  unsigned char zero[BLOCK_SIZE] = {0};
  void* block;
  CHECK(korsak_alloc(BLOCK_SIZE, &block) == KORSAK_OK);
  g_lock_wait = CreateEventW(NULL, FALSE, FALSE, NULL);
  CHECK(g_lock_wait);
  for (unsigned round = 1; round <= ROUNDS; ++round) {
    memset(block, 0xa5, BLOCK_SIZE);
    g_wiping_thread = GetCurrentThreadId();
    CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, APP_BUDGET) == KORSAK_OK);
    CHECK(korsak_notify(KORSAK_EVENT_RESUME, 0) == KORSAK_OK);
    g_wiping_thread = 0;
    CHECK(g_late_suspend &&
          WaitForSingleObject(g_late_suspend, WAIT_MS) == WAIT_OBJECT_0);
    CHECK(state.quiesces == round && state.resumes == round - 1);
    CHECK(memcmp(block, zero, sizeof(zero)) == 0);
    CHECK(CloseHandle(g_late_suspend));
    g_late_suspend = NULL;
    g_core_lock = NULL;
    send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
    CHECK(state.resumes == round && state.result == KORSAK_SANITIZE_OK);
  }
  CHECK(CloseHandle(g_lock_wait));
  CHECK(korsak_shutdown() == KORSAK_OK);
}

static void verify_stale_user_resume(void) {
  struct callbacks state = {.accept = true};
  korsak_config config = {
      .on_quiesce = on_quiesce,
      .on_resume = on_resume,
      .user = &state,
      .required_caps = KORSAK_CAP_LOCK | KORSAK_CAP_POWER_EVENTS};
  CHECK(korsak_init(&config) == KORSAK_OK);
  unsigned char zero[BLOCK_SIZE] = {0};
  void *block, *out;
  CHECK(korsak_alloc(BLOCK_SIZE, &block) == KORSAK_OK);
  memset(block, 0xa5, BLOCK_SIZE);

  send_event(g_notification, PBT_APMSUSPEND);
  CHECK(state.quiesces == 1 && state.resumes == 0);
  CHECK(memcmp(block, zero, sizeof(zero)) == 0);

  /* A stale user-presence event from an earlier wake arrives before this
   * suspend has actually slept: keep secrets wiped and stay in transition. */
  send_event(g_notification, PBT_APMRESUMESUSPEND);
  CHECK(state.resumes == 0);
  CHECK(korsak_alloc(1, &out) == KORSAK_ERR_SUSPENDING);

  g_added_sleep_ms += 5000;
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  CHECK(state.resumes == 1 && state.result == KORSAK_SANITIZE_OK);

  /* Preemption right after each biased read of the suspend sample must not
   * lower its baseline and make the same stale event look like sleep. The
   * backend's suspend sample makes the first four biased reads. */
  memset(block, 0xa5, BLOCK_SIZE);
  g_preempt_reads = 4;
  send_event(g_notification, PBT_APMSUSPEND);
  g_preempt_reads = 0;
  CHECK(state.quiesces == 2 && state.resumes == 1);
  CHECK(memcmp(block, zero, sizeof(zero)) == 0);
  send_event(g_notification, PBT_APMRESUMESUSPEND);
  CHECK(state.resumes == 1);
  CHECK(korsak_alloc(1, &out) == KORSAK_ERR_SUSPENDING);

  /* Nor may preemption before each biased read of the resume sample. */
  g_preempt_before_reads = 4;
  send_event(g_notification, PBT_APMRESUMESUSPEND);
  CHECK(g_preempt_before_reads == 0);
  CHECK(state.resumes == 1);
  CHECK(korsak_alloc(1, &out) == KORSAK_ERR_SUSPENDING);

  g_added_sleep_ms += 5000;
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  CHECK(state.resumes == 2);
  send_event(g_notification, PBT_APMSUSPEND);
  g_added_sleep_ms += 1500;
  send_event(g_notification, PBT_APMRESUMESUSPEND);
  CHECK(state.resumes == 3);
  g_added_sleep_ms += 1500;
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  CHECK(state.resumes == 4 && state.result == KORSAK_SANITIZE_UNKNOWN);

  /* Without a clock, a user resume proves no sleep and is ignored. */
  send_event(g_notification, PBT_APMSUSPEND);
  g_added_sleep_ms += 1500;
  g_awake_clock_fails = true;
  send_event(g_notification, PBT_APMRESUMESUSPEND);
  CHECK(state.resumes == 4);
  g_awake_clock_fails = false;
  send_event(g_notification, PBT_APMRESUMESUSPEND);
  CHECK(state.resumes == 5);
  /* An automatic resume is never dropped as a duplicate of the user resume. */
  g_awake_clock_fails = true;
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  g_awake_clock_fails = false;
  CHECK(state.resumes == 6 && state.result == KORSAK_SANITIZE_UNKNOWN);
  CHECK(korsak_shutdown() == KORSAK_OK);
}

/* Windows may send no resume event after an aborted suspend. If the application
 * refused that suspend, the next one must ask again. */
static void verify_suspend_after_aborted_refusal(void) {
  struct callbacks state = {.accept = false};
  korsak_config config = {.on_quiesce = on_quiesce,
                          .on_resume = on_resume,
                          .user = &state,
                          .required_caps = KORSAK_CAP_POWER_EVENTS};
  CHECK(korsak_init(&config) == KORSAK_OK);
  unsigned char dirty[BLOCK_SIZE], zero[BLOCK_SIZE] = {0};
  memset(dirty, 0xa5, sizeof(dirty));
  void* block;
  CHECK(korsak_alloc(BLOCK_SIZE, &block) == KORSAK_OK);
  memcpy(block, dirty, sizeof(dirty));

  for (unsigned refusals = 1; refusals <= 2; ++refusals) {
    send_event(g_notification, PBT_APMSUSPEND);
    CHECK(state.quiesces == refusals && state.resumes == 0);
    CHECK(memcmp(block, dirty, sizeof(dirty)) == 0);
    CHECK(korsak_last_sanitize() == KORSAK_SANITIZE_FAILED);
  }
  state.accept = true;
  send_event(g_notification, PBT_APMSUSPEND);
  CHECK(state.quiesces == 3 && state.resumes == 0);
  CHECK(memcmp(block, zero, sizeof(zero)) == 0);
  /* A duplicate after an accepted quiesce stays ignored. */
  send_event(g_notification, PBT_APMSUSPEND);
  CHECK(state.quiesces == 3);

  g_added_sleep_ms += 1500;
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  CHECK(state.resumes == 1 && state.result == KORSAK_SANITIZE_OK);

  /* If the system slept after the refusal, the later wipe came too late. */
  memcpy(block, dirty, sizeof(dirty));
  state.accept = false;
  send_event(g_notification, PBT_APMSUSPEND);
  g_added_sleep_ms += 1500;
  state.accept = true;
  send_event(g_notification, PBT_APMSUSPEND);
  CHECK(state.quiesces == 5 && memcmp(block, zero, sizeof(zero)) == 0);
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  CHECK(state.resumes == 2 && state.result == KORSAK_SANITIZE_FAILED);
  CHECK(korsak_shutdown() == KORSAK_OK);
}

int main(void) {
  struct callbacks state = {.accept = true};
  korsak_config config = {
      .on_quiesce = on_quiesce,
      .on_resume = on_resume,
      .user = &state,
      .required_caps = KORSAK_CAP_LOCK | KORSAK_CAP_POWER_EVENTS};
  fail_lock = true;
  CHECK(korsak_init(&config) == KORSAK_ERR_UNSUPPORTED && pins == 0);
  fail_lock = false;
  fail_load = true;
  CHECK(korsak_init(&config) == KORSAK_ERR_UNSUPPORTED && pins == 0);
  fail_load = false;
  fail_pin = true;
  CHECK(korsak_init(&config) == KORSAK_ERR_UNSUPPORTED && pins == 1);
  fail_pin = false;
  CHECK(korsak_init(&config) == KORSAK_OK);
  fail_unregister = true;
  CHECK(korsak_shutdown() == KORSAK_ERR_BACKEND);
  CHECK(korsak_capabilities() == 0);
  fail_unregister = false;
  g_registration_fails = true;
  CHECK(korsak_init(&config) == KORSAK_ERR_UNSUPPORTED);
  g_registration_fails = false;
  void* block;
  g_suspend_on_register = true;
  /* A complete sleep cycle during init leaves no OS hold behind. */
  g_resume_on_register = true;
  CHECK(korsak_init(&config) == KORSAK_OK);
  g_resume_on_register = false;
  CHECK(korsak_last_sanitize() == KORSAK_SANITIZE_NONE);
  CHECK(korsak_alloc(BLOCK_SIZE, &block) == KORSAK_OK);
  CHECK(state.quiesces == 0 && state.resumes == 0);
  CHECK(korsak_shutdown() == KORSAK_OK);
  CHECK(korsak_init(&config) == KORSAK_OK);
  g_suspend_on_register = false;
  CHECK(korsak_capabilities() == (KORSAK_CAP_LOCK | KORSAK_CAP_POWER_EVENTS));
  CHECK(korsak_alloc(BLOCK_SIZE, &block) == KORSAK_ERR_SUSPENDING);
  CHECK(state.quiesces == 0);
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  CHECK(state.resumes == 1 && state.result == KORSAK_SANITIZE_UNKNOWN);

  SYSTEM_INFO system;
  GetSystemInfo(&system);
  CHECK(korsak_alloc(2 * (size_t)system.dwPageSize + 1, &block) == KORSAK_OK);
  CHECK(g_locked_size == 3 * (SIZE_T)system.dwPageSize);
  CHECK(korsak_free(block) == KORSAK_OK);
  fail_lock = true;
  CHECK(korsak_alloc(BLOCK_SIZE, &block) == KORSAK_ERR_LOCK && !block);
  fail_lock = false;

  CHECK(korsak_alloc(BLOCK_SIZE, &block) == KORSAK_OK);
  unsigned char dirty[BLOCK_SIZE], zero[BLOCK_SIZE] = {0};
  memset(dirty, 0xA5, sizeof(dirty));
  memcpy(block, dirty, sizeof(dirty));
  send_event(g_notification, PBT_APMSUSPEND);
  CHECK(memcmp(block, zero, sizeof(zero)) == 0);
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  send_event(g_notification, PBT_APMRESUMESUSPEND);
  CHECK(state.quiesces == 1 && state.resumes == 2 &&
        state.result == KORSAK_SANITIZE_OK);

  state.accept = false;
  memcpy(block, dirty, sizeof(dirty));
  send_event(g_notification, PBT_APMSUSPEND);
  CHECK(memcmp(block, dirty, sizeof(dirty)) == 0);
  g_added_sleep_ms += 1500;
  send_event(g_notification, PBT_APMRESUMESUSPEND);
  CHECK(state.resumes == 3 && state.result == KORSAK_SANITIZE_FAILED);
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  CHECK(state.quiesces == 2 && state.resumes == 3 &&
        state.result == KORSAK_SANITIZE_FAILED);
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  CHECK(state.resumes == 4 && state.result == KORSAK_SANITIZE_UNKNOWN);

  state.accept = true;
  state.sleep_in_quiesce_ms = 1500;
  send_event(g_notification, PBT_APMSUSPEND);
  CHECK(memcmp(block, zero, sizeof(zero)) == 0);
  send_event(g_notification, PBT_APMRESUMEAUTOMATIC);
  CHECK(state.quiesces == 3 && state.resumes == 5 &&
        state.result == KORSAK_SANITIZE_FAILED);
  state.sleep_in_quiesce_ms = 0;
  memcpy(block, dirty, sizeof(dirty));
  g_added_sleep_ms += 1500;
  CHECK(korsak_last_sanitize() == KORSAK_SANITIZE_UNKNOWN);
  CHECK(memcmp(block, dirty, sizeof(dirty)) == 0);

  struct notification stale = g_notification;
  state.accept = false; /* the refused wipe falls to shutdown */
  inspected = CreateEventW(NULL, TRUE, FALSE, NULL);
  CHECK(inspected);
  g_wiped_before_unregister = block;
  verify_shutdown_during_quiesce(&state);
  g_wiped_before_unregister = NULL;
  CHECK(CloseHandle(inspected));
  inspected = NULL;
  state.accept = true;
  CHECK(state.quiesces == 4 && state.resumes == 5);
  send_event(stale, PBT_APMRESUMEAUTOMATIC);
  CHECK(korsak_init(&config) == KORSAK_OK);
  send_event(stale, PBT_APMSUSPEND);
  CHECK(state.quiesces == 4 && state.resumes == 5);
  CHECK(korsak_shutdown() == KORSAK_OK);
  verify_application_events();
  verify_shared_holds();
  verify_waiting_os_suspend_goes_first();
  verify_os_suspend_during_wipe_goes_first();
  verify_stale_user_resume();
  verify_suspend_after_aborted_refusal();
  puts("Windows power callback tests passed");
  return EXIT_SUCCESS;
}
