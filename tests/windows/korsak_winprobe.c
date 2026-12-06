/* Windows guest probe for real suspend/hibernate and memory-image checks.
 * Logs the marker prefixes and hex suffixes separately so searching an image
 * for a complete marker does not match the probe's output or log buffers. */
#include "korsak.h"

#include <windows.h>
#include <bcrypt.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SEED_BYTES = 8, CONTROL_SIZE = 64 * 1024, SECRET_COUNT = 3 };
static const size_t secret_sizes[SECRET_COUNT] = {64, 4096, 1024 * 1024};
static const char secret_prefix[] = "KORSAK-SECRET-";
static const char control_prefix[] = "KORSAK-CONTROL-";
static const char hex_digits[] = "0123456789abcdef";

struct probe {
  SRWLOCK lock;
  unsigned char* secret[SECRET_COUNT];
  unsigned char* control;
  unsigned char secret_seed[SEED_BYTES];
  unsigned char control_seed[SEED_BYTES];
  DWORD slow_ms;
  bool refuse;
  bool ready;
  bool accepted;
  bool verification_failed;
  unsigned quiesce_count;
  unsigned resume_count;
};

static SRWLOCK g_log_lock = SRWLOCK_INIT;
static HANDLE g_stop;

static const char* result_name(korsak_sanitize_result result) {
  switch (result) {
    case KORSAK_SANITIZE_NONE:
      return "NONE";
    case KORSAK_SANITIZE_OK:
      return "OK";
    case KORSAK_SANITIZE_FAILED:
      return "FAILED";
    case KORSAK_SANITIZE_UNKNOWN:
      return "UNKNOWN";
  }
  return "INVALID";
}

static uint64_t awake_100ns(void) {
  ULONGLONG ticks;
  if (!QueryUnbiasedInterruptTime(&ticks)) {
    fputs("QueryUnbiasedInterruptTime failed\n", stderr);
    exit(EXIT_FAILURE);
  }
  return ticks;
}

static void log_event(const char* format, ...) {
  FILETIME now;
  GetSystemTimePreciseAsFileTime(&now);
  uint64_t ticks = ((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime;
  uint64_t unix_usec = (ticks - UINT64_C(116444736000000000)) / 10u;
  uint64_t awake_ms = awake_100ns() / 10000u;
  uint64_t uptime_ms = GetTickCount64();

  AcquireSRWLockExclusive(&g_log_lock);
  printf("%" PRIu64 ".%06" PRIu64 " awake_ms=%" PRIu64 " uptime_ms=%" PRIu64
         " sleep_bias_ms=%" PRId64 " tid=%lu ",
         unix_usec / 1000000u, unix_usec % 1000000u, awake_ms, uptime_ms,
         (int64_t)uptime_ms - (int64_t)awake_ms, GetCurrentThreadId());
  va_list args;
  va_start(args, format);
  vprintf(format, args);
  va_end(args);
  putchar('\n');
  fflush(stdout);
  ReleaseSRWLockExclusive(&g_log_lock);
}

static char hex_char(const unsigned char seed[SEED_BYTES], size_t position) {
  unsigned char byte = seed[position / 2];
  return hex_digits[position % 2 == 0 ? byte >> 4 : byte & 0xFu];
}

static unsigned char marker_byte(const char* prefix, size_t prefix_size,
                                 const unsigned char seed[SEED_BYTES],
                                 size_t index) {
  size_t position = index % (prefix_size + 2 * SEED_BYTES);
  return (unsigned char)(position < prefix_size
                             ? prefix[position]
                             : hex_char(seed, position - prefix_size));
}

static void fill_marker(volatile unsigned char* dst, size_t size,
                        const char* prefix,
                        const unsigned char seed[SEED_BYTES]) {
  size_t prefix_size = strlen(prefix);
  for (size_t i = 0; i < size; ++i) {
    dst[i] = marker_byte(prefix, prefix_size, seed, i);
  }
}

static bool marker_intact(const unsigned char* src, size_t size,
                          const char* prefix,
                          const unsigned char seed[SEED_BYTES]) {
  size_t prefix_size = strlen(prefix);
  for (size_t i = 0; i < size; ++i) {
    if (src[i] != marker_byte(prefix, prefix_size, seed, i)) {
      return false;
    }
  }
  return true;
}

static bool all_zero(const unsigned char* src, size_t size) {
  for (size_t i = 0; i < size; ++i) {
    if (src[i] != 0) {
      return false;
    }
  }
  return true;
}

static void fill_secrets(struct probe* probe) {
  for (size_t i = 0; i < SECRET_COUNT; ++i) {
    fill_marker(probe->secret[i], secret_sizes[i], secret_prefix,
                probe->secret_seed);
  }
}

static bool on_quiesce(void* user, uint32_t timeout_ms) {
  struct probe* probe = user;
  uint64_t start = awake_100ns();
  AcquireSRWLockExclusive(&probe->lock);
  unsigned cycle = ++probe->quiesce_count;
  bool accepted = !probe->refuse;
  probe->accepted = accepted;
  ReleaseSRWLockExclusive(&probe->lock);

  log_event("EVENT=QUIESCE_ENTER cycle=%u timeout_ms=%" PRIu32
            " caps=0x%" PRIx32,
            cycle, timeout_ms, korsak_capabilities());
  if (probe->slow_ms) {
    Sleep(probe->slow_ms);
  }
  log_event("EVENT=QUIESCE_RETURN cycle=%u return=%s elapsed_awake_ms=%" PRIu64,
            cycle, accepted ? "true" : "false",
            (awake_100ns() - start) / 10000u);
  return accepted;
}

static void on_resume(void* user, korsak_sanitize_result result) {
  struct probe* probe = user;
  AcquireSRWLockExclusive(&probe->lock);
  unsigned cycle = ++probe->resume_count;
  log_event(
      "EVENT=RESUME_ENTER cycle=%u result=%s last_sanitize=%s caps=0x%" PRIx32
      " ready=%d",
      cycle, result_name(result), result_name(korsak_last_sanitize()),
      korsak_capabilities(), probe->ready);
  if (probe->ready) {
    bool zero[SECRET_COUNT];
    bool secret_intact = true;
    for (size_t i = 0; i < SECRET_COUNT; ++i) {
      zero[i] = all_zero(probe->secret[i], secret_sizes[i]);
      secret_intact = marker_intact(probe->secret[i], secret_sizes[i],
                                    secret_prefix, probe->secret_seed) &&
                      secret_intact;
    }
    bool wiped = zero[0] && zero[1] && zero[2];
    bool control_intact = marker_intact(probe->control, CONTROL_SIZE,
                                        control_prefix, probe->control_seed);
    log_event(
        "EVENT=RESUME_VERIFY cycle=%u buf0_zero=%d buf1_zero=%d buf2_zero=%d"
        " all_zero=%d secret_intact=%d control_intact=%d",
        cycle, zero[0], zero[1], zero[2], wiped, secret_intact, control_intact);
    bool expected_wipe = result == KORSAK_SANITIZE_OK || probe->accepted;
    bool expected_intact = result == KORSAK_SANITIZE_FAILED && !probe->accepted;
    if (!control_intact || (expected_wipe && !wiped) ||
        (expected_intact && !secret_intact)) {
      probe->verification_failed = true;
      log_event("EVENT=ERROR cycle=%u msg=resume_verification_failed", cycle);
    }
    if (wiped && expected_wipe) {
      fill_secrets(probe);
      log_event("EVENT=RESUME_REFILLED cycle=%u", cycle);
    }
  }
  probe->accepted = false;
  ReleaseSRWLockExclusive(&probe->lock);
  log_event("EVENT=RESUME_RETURN cycle=%u", cycle);
}

static BOOL WINAPI on_console_control(DWORD event) {
  if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) {
    return FALSE;
  }
  return SetEvent(g_stop);
}

static bool raise_probe_working_set(void) {
  /* The probe itself needs just over 1 MiB locked, which may exceed the
   * default minimum working set. Adjust only this process, on lock failure. */
  const SIZE_T headroom = 2u * 1024u * 1024u;
  HANDLE process = GetCurrentProcess();
  SIZE_T minimum, maximum;
  if (!GetProcessWorkingSetSize(process, &minimum, &maximum)) {
    log_event("EVENT=WORKING_SET_FAILED winerror=%lu", GetLastError());
    return false;
  }
  if (minimum > SIZE_MAX - 2 * headroom) {
    return false;
  }
  SIZE_T new_minimum = minimum + headroom;
  SIZE_T new_maximum =
      maximum >= new_minimum + headroom ? maximum : new_minimum + headroom;
  if (!SetProcessWorkingSetSize(process, new_minimum, new_maximum)) {
    log_event("EVENT=WORKING_SET_FAILED winerror=%lu", GetLastError());
    return false;
  }
  log_event("EVENT=WORKING_SET minimum=%zu maximum=%zu", new_minimum,
            new_maximum);
  return true;
}

static bool populate(struct probe* probe) {
  bool quota_retry = false;
  for (size_t i = 0; i < SECRET_COUNT; ++i) {
    void* block;
    korsak_status status = korsak_alloc(secret_sizes[i], &block);
    if (status == KORSAK_ERR_LOCK && !quota_retry) {
      quota_retry = true;
      if (raise_probe_working_set()) {
        status = korsak_alloc(secret_sizes[i], &block);
      }
    }
    if (status != KORSAK_OK) {
      log_event("EVENT=ALLOC_FAILED idx=%zu size=%zu status=%d msg=%s", i,
                secret_sizes[i], (int)status, korsak_strerror(status));
      return false;
    }
    probe->secret[i] = block;
  }
  fill_secrets(probe);
  fill_marker(probe->control, CONTROL_SIZE, control_prefix,
              probe->control_seed);
  probe->ready = true;
  return true;
}

static void usage(const char* program) {
  printf(
      "Usage: %s [--slow-ms N] [--refuse] [--poll-ms N] [--run-for-seconds N]\n"
      "  --slow-ms N          Wait N ms inside on_quiesce\n"
      "  --refuse             Return false from on_quiesce\n"
      "  --poll-ms N          Log korsak_last_sanitize every N ms; 0 disables "
      "logging\n"
      "  --run-for-seconds N  Exit after N awake seconds; 0 waits for Ctrl+C\n",
      program);
}

static bool parse_number(const char* text, DWORD* number) {
  char* end;
  errno = 0;
  unsigned long value = strtoul(text, &end, 10);
  if (text[0] < '0' || text[0] > '9' || *end != '\0' || errno == ERANGE ||
      value >= INFINITE) {
    return false;
  }
  *number = value;
  return true;
}

static bool run(DWORD poll_ms, DWORD seconds) {
  uint64_t remaining_ms = (uint64_t)seconds * 1000u;
  uint64_t deadline = awake_100ns() / 10000u + remaining_ms;
  for (;;) {
    DWORD wait = poll_ms == 0 ? INFINITE : poll_ms;
    if (seconds && remaining_ms < wait) {
      wait = (DWORD)remaining_ms;
    }
    DWORD reason = WaitForSingleObject(g_stop, wait);
    if (reason == WAIT_OBJECT_0) {
      return true;
    }
    if (reason != WAIT_TIMEOUT) {
      log_event("EVENT=WAIT_FAILED winerror=%lu", GetLastError());
      return false;
    }
    if (poll_ms && wait == poll_ms) {
      log_event("EVENT=POLL_SANITIZE last_sanitize=%s caps=0x%" PRIx32,
                result_name(korsak_last_sanitize()), korsak_capabilities());
    }
    if (seconds) {
      uint64_t now = awake_100ns() / 10000u;
      if (now >= deadline) {
        return true;
      }
      remaining_ms = deadline - now;
    }
  }
}

int main(int argc, char** argv) {
  struct probe probe = {0};
  InitializeSRWLock(&probe.lock);
  DWORD poll_ms = 0;
  DWORD seconds = 0;
  for (int i = 1; i < argc; ++i) {
    const char* option = argv[i];
    if (strcmp(option, "--help") == 0 || strcmp(option, "-h") == 0) {
      usage(argv[0]);
      return EXIT_SUCCESS;
    }
    if (strcmp(option, "--refuse") == 0) {
      probe.refuse = true;
      continue;
    }
    DWORD* value = NULL;
    if (strcmp(option, "--slow-ms") == 0) {
      value = &probe.slow_ms;
    } else if (strcmp(option, "--poll-ms") == 0) {
      value = &poll_ms;
    } else if (strcmp(option, "--run-for-seconds") == 0) {
      value = &seconds;
    }
    if (!value || i + 1 == argc || !parse_number(argv[++i], value)) {
      fprintf(stderr, "Invalid option or value for %s\n", option);
      usage(argv[0]);
      return 2;
    }
  }

  if (BCryptGenRandom(NULL, probe.secret_seed, SEED_BYTES,
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0 ||
      BCryptGenRandom(NULL, probe.control_seed, SEED_BYTES,
                      BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    fputs("BCryptGenRandom failed\n", stderr);
    return EXIT_FAILURE;
  }
  g_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!g_stop || !SetConsoleCtrlHandler(on_console_control, TRUE)) {
    log_event("EVENT=STOP_HANDLER_FAILED winerror=%lu", GetLastError());
    return EXIT_FAILURE;
  }
  /* The console handler can be in flight as main returns. Windows releases
   * its event handle at process exit. */
  probe.control = malloc(CONTROL_SIZE);
  if (!probe.control) {
    fputs("Control allocation failed\n", stderr);
    return EXIT_FAILURE;
  }

  korsak_config config = {
      .on_quiesce = on_quiesce, .on_resume = on_resume, .user = &probe};
  AcquireSRWLockExclusive(&probe.lock);
  korsak_status status = korsak_init(&config);
  if (status != KORSAK_OK) {
    ReleaseSRWLockExclusive(&probe.lock);
    log_event("EVENT=INIT_FAILED status=%d msg=%s", (int)status,
              korsak_strerror(status));
    free(probe.control);
    return EXIT_FAILURE;
  }
  bool ready = populate(&probe);
  if (ready) {
    char secret_hex[2 * SEED_BYTES + 1] = {0};
    char control_hex[2 * SEED_BYTES + 1] = {0};
    for (size_t i = 0; i < 2 * SEED_BYTES; ++i) {
      secret_hex[i] = hex_char(probe.secret_seed, i);
      control_hex[i] = hex_char(probe.control_seed, i);
    }
    log_event(
        "EVENT=SENTINELS secret_prefix=%s secret_hex=%s control_prefix=%s "
        "control_hex=%s",
        secret_prefix, secret_hex, control_prefix, control_hex);
    log_event("EVENT=READY pid=%lu caps=0x%" PRIx32
              " last_sanitize=%s"
              " slow_ms=%lu refuse=%d poll_ms=%lu run_for_seconds=%lu"
              " buf0=%p:%zu buf1=%p:%zu buf2=%p:%zu ctrl=%p:%u",
              GetCurrentProcessId(), korsak_capabilities(),
              result_name(korsak_last_sanitize()), probe.slow_ms, probe.refuse,
              poll_ms, seconds, (void*)probe.secret[0], secret_sizes[0],
              (void*)probe.secret[1], secret_sizes[1], (void*)probe.secret[2],
              secret_sizes[2], (void*)probe.control, (unsigned)CONTROL_SIZE);
  }
  ReleaseSRWLockExclusive(&probe.lock);

  bool ran = ready && run(poll_ms, seconds);
  status = korsak_shutdown();
  free(probe.control);
  log_event("EVENT=SHUTDOWN status=%d msg=%s quiesce_count=%u resume_count=%u",
            (int)status, korsak_strerror(status), probe.quiesce_count,
            probe.resume_count);
  return ran && status == KORSAK_OK && !probe.verification_failed
             ? EXIT_SUCCESS
             : EXIT_FAILURE;
}
