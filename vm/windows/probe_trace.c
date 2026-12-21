/* Linked only into the VM probe. Measure the live PowrProf callback and the
 * real zeroing calls while leaving the production library uninstrumented. */
#include "internal.h"
#include "platform.h"

#include <inttypes.h>
#include <powerbase.h>
#include <stdio.h>
#include <string.h>

struct subscription {
  ULONG(CALLBACK* callback)(void*, ULONG, void*);
  void* context;
};

struct wipe_trace {
  unsigned blocks;
  uint64_t wipe_ticks;
};

struct wake_sample {
  ULONGLONG sleep, wake, interrupt, unbiased;
  uint32_t sleep_status, wake_status;
  BOOL unbiased_valid;
};

static struct subscription original;
static HANDLE serial = INVALID_HANDLE_VALUE;
static bool omit_power_delivery;
static LARGE_INTEGER counter_frequency;
static void(WINAPI* query_interrupt_time)(PULONGLONG);
static volatile LONG notification_seq;
static KORSAK_THREAD_LOCAL struct wipe_trace* active_trace;

static DWORD(WINAPI* real_register)(DWORD, HANDLE, PHPOWERNOTIFY);
extern FARPROC(WINAPI* __real___imp_GetProcAddress)(HMODULE, LPCSTR);
extern void __real_korsak_mem_zero(const struct korsak_block*);

static uint64_t unix_usec(void) {
  FILETIME time;
  GetSystemTimePreciseAsFileTime(&time);
  uint64_t ticks = ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime;
  return (ticks - UINT64_C(116444736000000000)) / 10u;
}

static void sample_wake_times(struct wake_sample* sample) {
  if (query_interrupt_time) {
    query_interrupt_time(&sample->interrupt);
  } else {
    sample->interrupt = GetTickCount64() * 10000u;
  }
  sample->unbiased_valid = QueryUnbiasedInterruptTime(&sample->unbiased);
  sample->wake_status = (uint32_t)CallNtPowerInformation(
      LastWakeTime, NULL, 0, &sample->wake, sizeof(sample->wake));
  sample->sleep_status = (uint32_t)CallNtPowerInformation(
      LastSleepTime, NULL, 0, &sample->sleep, sizeof(sample->sleep));
}

static void format_time(char* field, size_t size, const char* name,
                        uint64_t ticks, uint32_t status) {
  if (status) {
    snprintf(field, size, "%s_status=0x%08" PRIx32, name, status);
  } else {
    snprintf(field, size, "%s_100ns=%" PRIu64, name, ticks);
  }
}

static void format_wake_times(char* fields, size_t size,
                              const struct wake_sample* sample) {
  char sleep[40], wake[40], unbiased[40] = "unbiased_status=unavailable";
  format_time(sleep, sizeof(sleep), "last_sleep", sample->sleep,
              sample->sleep_status);
  format_time(wake, sizeof(wake), "last_wake", sample->wake,
              sample->wake_status);
  if (sample->unbiased_valid) {
    snprintf(unbiased, sizeof(unbiased), "unbiased_100ns=%" PRIu64,
             (uint64_t)sample->unbiased);
  }
  snprintf(fields, size,
           "%s %s interrupt_100ns=%" PRIu64 " %s interrupt_source=%s", sleep,
           wake, (uint64_t)sample->interrupt, unbiased,
           query_interrupt_time ? "QueryInterruptTime" : "GetTickCount64");
}

void __wrap_korsak_mem_zero(const struct korsak_block* block) {
  struct wipe_trace* trace = active_trace;
  LARGE_INTEGER start, end;
  if (!trace) {
    __real_korsak_mem_zero(block);
    return;
  }
  QueryPerformanceCounter(&start);
  __real_korsak_mem_zero(block);
  QueryPerformanceCounter(&end);
  trace->wipe_ticks += (uint64_t)(end.QuadPart - start.QuadPart);
  ++trace->blocks;
}

static ULONG CALLBACK trace_notification(void* context, ULONG event,
                                         void* setting) {
  const struct subscription* subscription = context;
  uint64_t entry = unix_usec();
  struct wipe_trace trace = {0};
  bool suspend = event == PBT_APMSUSPEND;
  bool power_event = suspend || event == PBT_APMRESUMEAUTOMATIC ||
                     event == PBT_APMRESUMESUSPEND;
  struct wake_sample wake = {0};
  LONG seq = 0;
  if (power_event) {
    seq = InterlockedIncrement(&notification_seq);
    sample_wake_times(&wake);
  }
  bool delivered = !omit_power_delivery || !power_event;
  ULONG status = ERROR_SUCCESS;
  if (delivered) {
    active_trace = suspend ? &trace : NULL;
    status = subscription->callback(subscription->context, event, setting);
    active_trace = NULL;
  }
  if (power_event) {
    uint64_t returned = unix_usec();
    if (trace.blocks && serial != INVALID_HANDLE_VALUE) {
      static const char message[] = "KORSAK-WIPED\r\n";
      DWORD written;
      WriteFile(serial, message, sizeof(message) - 1, &written, NULL);
    }
    uint64_t wipe_100ns =
        10000000u * trace.wipe_ticks / (uint64_t)counter_frequency.QuadPart;
    char fields[192];
    format_wake_times(fields, sizeof(fields), &wake);
    extern SRWLOCK g_log_lock;
    AcquireSRWLockExclusive(&g_log_lock);
    printf("EVENT=OS_NOTIFY event=%lu tid=%lu entry_unix_us=%" PRIu64
           " return_unix_us=%" PRIu64
           " delivered=%d blocks=%u wipe_100ns=%" PRIu64 " seq=%ld %s\n",
           event, GetCurrentThreadId(), entry, returned, delivered,
           trace.blocks, wipe_100ns, seq, fields);
    fflush(stdout);
    ReleaseSRWLockExclusive(&g_log_lock);
  }
  return status;
}

static void open_serial(void) {
  serial = CreateFileW(L"\\\\.\\COM1", GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0,
                       NULL);
  if (serial != INVALID_HANDLE_VALUE) {
    DCB config = {.DCBlength = sizeof(config)};
    if (GetCommState(serial, &config)) {
      config.BaudRate = CBR_115200;
      config.ByteSize = 8;
      config.Parity = NOPARITY;
      config.StopBits = ONESTOPBIT;
      SetCommState(serial, &config);
    }
  } else {
    printf("EVENT=SERIAL_OPEN_FAILED winerror=%lu\n", GetLastError());
    fflush(stdout);
  }
}

static DWORD WINAPI trace_register(DWORD flags, HANDLE recipient,
                                   PHPOWERNOTIFY registration) {
  QueryPerformanceFrequency(&counter_frequency);
  omit_power_delivery =
      GetEnvironmentVariableW(L"KORSAK_TRACE_DROP", NULL, 0) != 0;
  if (GetEnvironmentVariableW(L"KORSAK_TRACE_COM1", NULL, 0) != 0) {
    open_serial();
  }
  /* Some MinGW import libraries lack QueryInterruptTime. */
  FARPROC proc =
      GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "QueryInterruptTime");
  if (!proc) {
    HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
    if (kernelbase) {
      proc = GetProcAddress(kernelbase, "QueryInterruptTime");
    }
  }
  memcpy(&query_interrupt_time, &proc, sizeof(query_interrupt_time));
  struct wake_sample wake = {0};
  char fields[192];
  sample_wake_times(&wake);
  format_wake_times(fields, sizeof(fields), &wake);
  printf("EVENT=WAKE_BASE %s\n", fields);
  fflush(stdout);
  memcpy(&original, recipient, sizeof(original));
  struct subscription trace = {.callback = trace_notification,
                               .context = &original};
  return real_register(flags, &trace, registration);
}

static FARPROC WINAPI trace_resolve(HMODULE module, LPCSTR name) {
  FARPROC proc = __real___imp_GetProcAddress(module, name);
  if (proc && strcmp(name, "PowerRegisterSuspendResumeNotification") == 0) {
    memcpy(&real_register, &proc, sizeof(real_register));
    return (FARPROC)(void (*)(void))trace_register;
  }
  return proc;
}
FARPROC(WINAPI* __wrap___imp_GetProcAddress)(HMODULE, LPCSTR) = trace_resolve;
