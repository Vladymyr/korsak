/*
 * korsak_vmprobe.c — Guest probe binary for QEMU/KVM suspend & hibernate tests.
 *
 * Allocates three Korsak-managed secret buffers (64 B, 4 KiB, 1 MiB) filled
 * with a runtime-random ASCII sentinel ("KORSAK-SECRET-<16hex>" repeated) and
 * one plain malloc'd control buffer (64 KiB) filled with
 * ("KORSAK-CONTROL-<16hex>" repeated).
 *
 * Important detail for whole-RAM / hibernation-image scanning:
 *   The probe prints the sentinels as space-separated prefix and hex suffix
 *   (e.g. "SECRET_SENTINEL_PARTS=KORSAK-SECRET- <16hex>") and never
 * materializes the concatenated literal string outside the target buffers. This
 * ensures that neither journald, kernel page cache, stdio buffers, nor .rodata
 * retain an extraneous copy of the sentinel that would cause false-positive
 * grep hits in guest RAM dumps or raw swap images.
 */
#define _GNU_SOURCE

#include "korsak.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#define NUM_SECRET_BUFS 3
#define CONTROL_BUF_SIZE (64u * 1024u)
#define SENTINEL_HEX_BYTES 8
#define SENTINEL_HEX_CHARS (SENTINEL_HEX_BYTES * 2)

/* XOR-obfuscated prefixes (key 0x5A) so the literal strings do not sit next to
 * anything unexpected, though we also keep the hex separated on stdout. */
static const uint8_t SECRET_PREFIX_XOR[14] = {
    'K' ^ 0x5A, 'O' ^ 0x5A, 'R' ^ 0x5A, 'S' ^ 0x5A, 'A' ^ 0x5A,
    'K' ^ 0x5A, '-' ^ 0x5A, 'S' ^ 0x5A, 'E' ^ 0x5A, 'C' ^ 0x5A,
    'R' ^ 0x5A, 'E' ^ 0x5A, 'T' ^ 0x5A, '-' ^ 0x5A};

static const uint8_t CONTROL_PREFIX_XOR[15] = {
    'K' ^ 0x5A, 'O' ^ 0x5A, 'R' ^ 0x5A, 'S' ^ 0x5A, 'A' ^ 0x5A,
    'K' ^ 0x5A, '-' ^ 0x5A, 'C' ^ 0x5A, 'O' ^ 0x5A, 'N' ^ 0x5A,
    'T' ^ 0x5A, 'R' ^ 0x5A, 'O' ^ 0x5A, 'L' ^ 0x5A, '-' ^ 0x5A};

static const size_t SECRET_SIZES[NUM_SECRET_BUFS] = {64u, 4096u, 1024u * 1024u};

struct probe_state {
  pthread_mutex_t mu;
  uint8_t* secret_bufs[NUM_SECRET_BUFS];
  uint8_t* control_buf;
  uint8_t secret_seed[SENTINEL_HEX_BYTES];
  uint8_t control_seed[SENTINEL_HEX_BYTES];
  unsigned slow_quiesce_ms;
  bool refuse_quiesce;
  bool last_quiesce_returned_true;
  uint64_t quiesce_count;
  uint64_t resume_count;
};

static const char* result_str(korsak_sanitize_result r) {
  switch (r) {
    case KORSAK_SANITIZE_NONE:
      return "NONE";
    case KORSAK_SANITIZE_OK:
      return "OK";
    case KORSAK_SANITIZE_FAILED:
      return "FAILED";
    case KORSAK_SANITIZE_UNKNOWN:
      return "UNKNOWN";
    default:
      return "INVALID";
  }
}

static uint64_t ts_to_us(struct timespec ts) {
  return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static void get_clocks(struct timespec* rt, struct timespec* mono,
                       struct timespec* boot) {
  clock_gettime(CLOCK_REALTIME, rt);
  clock_gettime(CLOCK_MONOTONIC, mono);
  clock_gettime(CLOCK_BOOTTIME, boot);
}

static int64_t boot_minus_mono_ms(struct timespec mono, struct timespec boot) {
  int64_t b = (int64_t)ts_to_us(boot);
  int64_t m = (int64_t)ts_to_us(mono);
  return (b - m) / 1000;
}

static char hex_nibble(uint8_t v) {
  static const char HEX[] = "0123456789abcdef";
  return HEX[v & 0x0Fu];
}

static void fill_pattern_direct(uint8_t* dst, size_t dst_len,
                                const uint8_t* prefix_xor, size_t prefix_len,
                                const uint8_t seed[SENTINEL_HEX_BYTES]) {
  size_t pat_len = prefix_len + SENTINEL_HEX_CHARS;
  volatile uint8_t* v = (volatile uint8_t*)dst;
  for (size_t i = 0; i < dst_len; i++) {
    size_t pos = i % pat_len;
    if (pos < prefix_len) {
      v[i] = (uint8_t)(prefix_xor[pos] ^ 0x5Au);
    } else {
      size_t h = pos - prefix_len;
      uint8_t byte = seed[h / 2];
      uint8_t nib =
          (h % 2 == 0) ? (uint8_t)(byte >> 4) : (uint8_t)(byte & 0x0Fu);
      v[i] = (uint8_t)hex_nibble(nib);
    }
  }
}

static bool verify_pattern_direct(const uint8_t* src, size_t src_len,
                                  const uint8_t* prefix_xor, size_t prefix_len,
                                  const uint8_t seed[SENTINEL_HEX_BYTES]) {
  size_t pat_len = prefix_len + SENTINEL_HEX_CHARS;
  const volatile uint8_t* v = (const volatile uint8_t*)src;
  for (size_t i = 0; i < src_len; i++) {
    size_t pos = i % pat_len;
    uint8_t expected;
    if (pos < prefix_len) {
      expected = (uint8_t)(prefix_xor[pos] ^ 0x5Au);
    } else {
      size_t h = pos - prefix_len;
      uint8_t byte = seed[h / 2];
      uint8_t nib =
          (h % 2 == 0) ? (uint8_t)(byte >> 4) : (uint8_t)(byte & 0x0Fu);
      expected = (uint8_t)hex_nibble(nib);
    }
    if (v[i] != expected) {
      return false;
    }
  }
  return true;
}

static bool is_all_zero(const void* ptr, size_t len) {
  const volatile uint8_t* p = (const volatile uint8_t*)ptr;
  for (size_t i = 0; i < len; i++) {
    if (p[i] != 0) {
      return false;
    }
  }
  return true;
}

static bool fill_random_bytes(uint8_t* out, size_t len) {
  size_t got = 0;
  while (got < len) {
    ssize_t n = getrandom(out + got, len - got, 0);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    got += (size_t)n;
  }
  return true;
}

static void sleep_ms_retry(unsigned ms) {
  struct timespec req = {.tv_sec = (time_t)(ms / 1000u),
                         .tv_nsec = (long)(ms % 1000u) * 1000000L};
  struct timespec rem;
  while (nanosleep(&req, &rem) == -1 && errno == EINTR) {
    req = rem;
  }
}

static void format_hex(const uint8_t seed[SENTINEL_HEX_BYTES],
                       char out[SENTINEL_HEX_CHARS + 1]) {
  for (size_t i = 0; i < SENTINEL_HEX_BYTES; i++) {
    out[i * 2] = hex_nibble((uint8_t)(seed[i] >> 4));
    out[i * 2 + 1] = hex_nibble((uint8_t)(seed[i] & 0x0Fu));
  }
  out[SENTINEL_HEX_CHARS] = '\0';
}

static bool on_quiesce(void* user, uint32_t timeout_ms) {
  struct probe_state* st = (struct probe_state*)user;
  struct timespec rt0, mono0, boot0;
  get_clocks(&rt0, &mono0, &boot0);

  pthread_mutex_lock(&st->mu);
  uint64_t cycle = ++st->quiesce_count;
  unsigned slow_ms = st->slow_quiesce_ms;
  bool refuse = st->refuse_quiesce;
  pthread_mutex_unlock(&st->mu);

  printf("%ld.%06ld EVENT=QUIESCE_ENTER cycle=%" PRIu64 " timeout_ms=%" PRIu32
         " caps=0x%x mono_us=%" PRIu64 " boot_us=%" PRIu64
         " boot_minus_mono_ms=%" PRId64 "\n",
         (long)rt0.tv_sec, rt0.tv_nsec / 1000L, cycle, timeout_ms,
         korsak_capabilities(), ts_to_us(mono0), ts_to_us(boot0),
         boot_minus_mono_ms(mono0, boot0));
  fflush(stdout);

  if (slow_ms > 0) {
    sleep_ms_retry(slow_ms);
  }

  bool ret = !refuse;
  pthread_mutex_lock(&st->mu);
  st->last_quiesce_returned_true = ret;
  pthread_mutex_unlock(&st->mu);

  struct timespec rt1, mono1, boot1;
  get_clocks(&rt1, &mono1, &boot1);
  uint64_t elapsed_mono_ms = (ts_to_us(mono1) - ts_to_us(mono0)) / 1000ULL;
  uint64_t elapsed_boot_ms = (ts_to_us(boot1) - ts_to_us(boot0)) / 1000ULL;

  printf("%ld.%06ld EVENT=QUIESCE_RETURN cycle=%" PRIu64
         " return=%s elapsed_mono_ms=%" PRIu64 " elapsed_boot_ms=%" PRIu64
         " boot_minus_mono_ms=%" PRId64 "\n",
         (long)rt1.tv_sec, rt1.tv_nsec / 1000L, cycle, ret ? "true" : "false",
         elapsed_mono_ms, elapsed_boot_ms, boot_minus_mono_ms(mono1, boot1));
  fflush(stdout);

  return ret;
}

static void on_resume(void* user, korsak_sanitize_result result) {
  struct probe_state* st = (struct probe_state*)user;
  struct timespec rt, mono, boot;
  get_clocks(&rt, &mono, &boot);

  pthread_mutex_lock(&st->mu);
  uint64_t cycle = ++st->resume_count;
  bool z[NUM_SECRET_BUFS];
  bool all_zero = true;
  for (int i = 0; i < NUM_SECRET_BUFS; i++) {
    z[i] = st->secret_bufs[i] != NULL &&
           is_all_zero(st->secret_bufs[i], SECRET_SIZES[i]);
    if (!z[i]) {
      all_zero = false;
    }
  }
  bool control_ok = st->control_buf != NULL &&
                    verify_pattern_direct(
                        st->control_buf, CONTROL_BUF_SIZE, CONTROL_PREFIX_XOR,
                        sizeof(CONTROL_PREFIX_XOR), st->control_seed);
  bool should_refill = (result == KORSAK_SANITIZE_OK) ||
                       (all_zero && st->last_quiesce_returned_true);
  bool secret_intact = true;
  for (int i = 0; i < NUM_SECRET_BUFS; i++) {
    if (st->secret_bufs[i] == NULL ||
        !verify_pattern_direct(st->secret_bufs[i], SECRET_SIZES[i],
                               SECRET_PREFIX_XOR, sizeof(SECRET_PREFIX_XOR),
                               st->secret_seed)) {
      secret_intact = false;
    }
  }

  korsak_sanitize_result last = korsak_last_sanitize();
  uint32_t caps = korsak_capabilities();

  printf("%ld.%06ld EVENT=RESUME_ENTER cycle=%" PRIu64
         " result=%s last_sanitize=%s caps=0x%x"
         " buf0_zero=%d buf1_zero=%d buf2_zero=%d all_zero=%d"
         " secret_intact=%d control_intact=%d"
         " mono_us=%" PRIu64 " boot_us=%" PRIu64 " boot_minus_mono_ms=%" PRId64
         "\n",
         (long)rt.tv_sec, rt.tv_nsec / 1000L, cycle, result_str(result),
         result_str(last), caps, z[0] ? 1 : 0, z[1] ? 1 : 0, z[2] ? 1 : 0,
         all_zero ? 1 : 0, secret_intact ? 1 : 0, control_ok ? 1 : 0,
         ts_to_us(mono), ts_to_us(boot), boot_minus_mono_ms(mono, boot));

  if (result == KORSAK_SANITIZE_OK && !all_zero) {
    printf("%ld.%06ld EVENT=ERROR cycle=%" PRIu64
           " msg=buffer_not_zero_on_ok\n",
           (long)rt.tv_sec, rt.tv_nsec / 1000L, cycle);
  }

  if (should_refill) {
    for (int i = 0; i < NUM_SECRET_BUFS; i++) {
      if (st->secret_bufs[i] != NULL) {
        fill_pattern_direct(st->secret_bufs[i], SECRET_SIZES[i],
                            SECRET_PREFIX_XOR, sizeof(SECRET_PREFIX_XOR),
                            st->secret_seed);
      }
    }
    struct timespec rt2, mono2, boot2;
    get_clocks(&rt2, &mono2, &boot2);
    printf("%ld.%06ld EVENT=RESUME_REFILLED cycle=%" PRIu64 "\n",
           (long)rt2.tv_sec, rt2.tv_nsec / 1000L, cycle);
  }
  fflush(stdout);
  pthread_mutex_unlock(&st->mu);
}

static void usage(const char* prog) {
  fprintf(stderr,
          "Usage: %s [options]\n"
          "  --slow-ms N          Sleep N ms inside on_quiesce\n"
          "  --refuse             Return false from on_quiesce\n"
          "  --poll-ms N          Periodically poll korsak_last_sanitize() "
          "every N ms\n"
          "  --poll-verbose       Log every poll tick (default: log on change "
          "+ SIGUSR1)\n"
          "  --require-all-caps   Require "
          "LOCK|NODUMP|POWER_EVENTS|SUSPEND_DELAY at init\n",
          prog);
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  setvbuf(stderr, NULL, _IOLBF, 0);

  struct probe_state app;
  memset(&app, 0, sizeof(app));
  pthread_mutex_init(&app.mu, NULL);

  unsigned poll_ms = 0;
  bool poll_verbose = false;
  bool require_all_caps = false;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--refuse") == 0) {
      app.refuse_quiesce = true;
    } else if (strcmp(argv[i], "--slow-ms") == 0 && i + 1 < argc) {
      app.slow_quiesce_ms = (unsigned)strtoul(argv[++i], NULL, 10);
    } else if (strncmp(argv[i], "--slow-ms=", 10) == 0) {
      app.slow_quiesce_ms = (unsigned)strtoul(argv[i] + 10, NULL, 10);
    } else if (strcmp(argv[i], "--poll-ms") == 0 && i + 1 < argc) {
      poll_ms = (unsigned)strtoul(argv[++i], NULL, 10);
    } else if (strncmp(argv[i], "--poll-ms=", 10) == 0) {
      poll_ms = (unsigned)strtoul(argv[i] + 10, NULL, 10);
    } else if (strcmp(argv[i], "--poll-verbose") == 0) {
      poll_verbose = true;
    } else if (strcmp(argv[i], "--require-all-caps") == 0) {
      require_all_caps = true;
    } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      usage(argv[0]);
      return 0;
    } else {
      fprintf(stderr, "Unknown argument: %s\n", argv[i]);
      usage(argv[0]);
      return 2;
    }
  }

  if (!fill_random_bytes(app.secret_seed, sizeof(app.secret_seed)) ||
      !fill_random_bytes(app.control_seed, sizeof(app.control_seed))) {
    perror("getrandom");
    return 1;
  }

  /* Block termination & query signals before korsak_init so the internal
   * event thread inherits the mask and main can handle them synchronously. */
  sigset_t sigs;
  sigemptyset(&sigs);
  sigaddset(&sigs, SIGINT);
  sigaddset(&sigs, SIGTERM);
  sigaddset(&sigs, SIGUSR1);
  sigaddset(&sigs, SIGUSR2);
  sigaddset(&sigs, SIGHUP);
  if (pthread_sigmask(SIG_BLOCK, &sigs, NULL) != 0) {
    fprintf(stderr, "pthread_sigmask failed\n");
    return 1;
  }

  uint32_t req_caps = require_all_caps
                          ? (KORSAK_CAP_LOCK | KORSAK_CAP_NODUMP |
                             KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY)
                          : 0u;

  korsak_config cfg = {
      .on_quiesce = on_quiesce,
      .on_resume = on_resume,
      .user = &app,
      .required_caps = req_caps,
      .flags = 0,
  };

  korsak_status st = korsak_init(&cfg);
  struct timespec rt, mono, boot;
  get_clocks(&rt, &mono, &boot);
  if (st != KORSAK_OK) {
    printf("%ld.%06ld EVENT=INIT_FAILED status=%d msg=%s uid=%u euid=%u\n",
           (long)rt.tv_sec, rt.tv_nsec / 1000L, (int)st, korsak_strerror(st),
           (unsigned)getuid(), (unsigned)geteuid());
    fflush(stdout);
    return 1;
  }

  pthread_mutex_lock(&app.mu);
  for (int i = 0; i < NUM_SECRET_BUFS; i++) {
    void* p = NULL;
    st = korsak_alloc(SECRET_SIZES[i], &p);
    if (st != KORSAK_OK) {
      pthread_mutex_unlock(&app.mu);
      printf("%ld.%06ld EVENT=ALLOC_FAILED idx=%d size=%zu status=%d msg=%s\n",
             (long)rt.tv_sec, rt.tv_nsec / 1000L, i, SECRET_SIZES[i], (int)st,
             korsak_strerror(st));
      fflush(stdout);
      korsak_shutdown();
      return 1;
    }
    app.secret_bufs[i] = (uint8_t*)p;
    fill_pattern_direct(app.secret_bufs[i], SECRET_SIZES[i], SECRET_PREFIX_XOR,
                        sizeof(SECRET_PREFIX_XOR), app.secret_seed);
  }

  app.control_buf = (uint8_t*)malloc(CONTROL_BUF_SIZE);
  if (!app.control_buf) {
    pthread_mutex_unlock(&app.mu);
    fprintf(stderr, "malloc control_buf failed\n");
    korsak_shutdown();
    return 1;
  }
  fill_pattern_direct(app.control_buf, CONTROL_BUF_SIZE, CONTROL_PREFIX_XOR,
                      sizeof(CONTROL_PREFIX_XOR), app.control_seed);
  pthread_mutex_unlock(&app.mu);

  char secret_hex[SENTINEL_HEX_CHARS + 1];
  char control_hex[SENTINEL_HEX_CHARS + 1];
  format_hex(app.secret_seed, secret_hex);
  format_hex(app.control_seed, control_hex);

  uint32_t caps = korsak_capabilities();
  korsak_sanitize_result last = korsak_last_sanitize();
  get_clocks(&rt, &mono, &boot);

  /* Print prefix and hex separated by space so stdout/journal/page-cache
   * does not contain the exact concatenated sentinel bytes. */
  printf(
      "%ld.%06ld EVENT=READY pid=%d uid=%u euid=%u caps=0x%x"
      " cap_lock=%d cap_nodump=%d cap_power=%d cap_delay=%d"
      " last_sanitize=%s slow_ms=%u refuse=%d poll_ms=%u"
      " buf0=%p:%zu buf1=%p:%zu buf2=%p:%zu ctrl=%p:%u"
      " boot_minus_mono_ms=%" PRId64 "\n",
      (long)rt.tv_sec, rt.tv_nsec / 1000L, (int)getpid(), (unsigned)getuid(),
      (unsigned)geteuid(), caps, (caps & KORSAK_CAP_LOCK) ? 1 : 0,
      (caps & KORSAK_CAP_NODUMP) ? 1 : 0,
      (caps & KORSAK_CAP_POWER_EVENTS) ? 1 : 0,
      (caps & KORSAK_CAP_SUSPEND_DELAY) ? 1 : 0, result_str(last),
      app.slow_quiesce_ms, app.refuse_quiesce ? 1 : 0, poll_ms,
      (void*)app.secret_bufs[0], SECRET_SIZES[0], (void*)app.secret_bufs[1],
      SECRET_SIZES[1], (void*)app.secret_bufs[2], SECRET_SIZES[2],
      (void*)app.control_buf, CONTROL_BUF_SIZE, boot_minus_mono_ms(mono, boot));
  printf(
      "%ld.%06ld EVENT=SENTINELS secret_prefix=KORSAK-SECRET- secret_hex=%s"
      " control_prefix=KORSAK-CONTROL- control_hex=%s\n",
      (long)rt.tv_sec, rt.tv_nsec / 1000L, secret_hex, control_hex);
  fflush(stdout);

  explicit_bzero(secret_hex, sizeof(secret_hex));
  explicit_bzero(control_hex, sizeof(control_hex));

  korsak_sanitize_result prev_polled = last;
  int exit_sig = 0;

  for (;;) {
    int sig;
    if (poll_ms > 0) {
      struct timespec tv = {.tv_sec = (time_t)(poll_ms / 1000u),
                            .tv_nsec = (long)(poll_ms % 1000u) * 1000000L};
      sig = sigtimedwait(&sigs, NULL, &tv);
      if (sig == -1 && errno == EAGAIN) {
        korsak_sanitize_result cur = korsak_last_sanitize();
        if (poll_verbose || cur != prev_polled) {
          get_clocks(&rt, &mono, &boot);
          printf(
              "%ld.%06ld EVENT=POLL_SANITIZE last_sanitize=%s prev=%s caps=0x%x"
              " boot_minus_mono_ms=%" PRId64 "\n",
              (long)rt.tv_sec, rt.tv_nsec / 1000L, result_str(cur),
              result_str(prev_polled), korsak_capabilities(),
              boot_minus_mono_ms(mono, boot));
          fflush(stdout);
          prev_polled = cur;
        }
        continue;
      }
      if (sig == -1 && errno == EINTR) {
        continue;
      }
    } else {
      if (sigwait(&sigs, &sig) != 0) {
        continue;
      }
    }

    if (sig == SIGUSR1) {
      korsak_sanitize_result cur = korsak_last_sanitize();
      get_clocks(&rt, &mono, &boot);
      printf(
          "%ld.%06ld EVENT=QUERY_SANITIZE last_sanitize=%s caps=0x%x"
          " boot_minus_mono_ms=%" PRId64 "\n",
          (long)rt.tv_sec, rt.tv_nsec / 1000L, result_str(cur),
          korsak_capabilities(), boot_minus_mono_ms(mono, boot));
      fflush(stdout);
      prev_polled = cur;
      continue;
    }

    if (sig == SIGUSR2) {
      korsak_status nst = korsak_notify(KORSAK_EVENT_SUSPEND, 1000u);
      void* probe_ptr = NULL;
      korsak_status alloc_st = korsak_alloc(64u, &probe_ptr);
      if (alloc_st == KORSAK_OK) {
        (void)korsak_free(probe_ptr);
      }
      korsak_sanitize_result cur = korsak_last_sanitize();
      uint32_t cur_caps = korsak_capabilities();
      get_clocks(&rt, &mono, &boot);
      printf(
          "%ld.%06ld EVENT=APP_NOTIFY_SUSPEND status=%d alloc_status=%d"
          " last_sanitize=%s caps=0x%x cap_delay=%d"
          " boot_minus_mono_ms=%" PRId64 "\n",
          (long)rt.tv_sec, rt.tv_nsec / 1000L, (int)nst, (int)alloc_st,
          result_str(cur), cur_caps,
          (cur_caps & KORSAK_CAP_SUSPEND_DELAY) ? 1 : 0,
          boot_minus_mono_ms(mono, boot));
      fflush(stdout);
      prev_polled = cur;
      continue;
    }

    if (sig == SIGHUP) {
      korsak_status nst = korsak_notify(KORSAK_EVENT_RESUME, 0u);
      korsak_sanitize_result cur = korsak_last_sanitize();
      uint32_t cur_caps = korsak_capabilities();
      get_clocks(&rt, &mono, &boot);
      printf(
          "%ld.%06ld EVENT=APP_NOTIFY_RESUME status=%d"
          " last_sanitize=%s caps=0x%x cap_delay=%d"
          " boot_minus_mono_ms=%" PRId64 "\n",
          (long)rt.tv_sec, rt.tv_nsec / 1000L, (int)nst, result_str(cur),
          cur_caps, (cur_caps & KORSAK_CAP_SUSPEND_DELAY) ? 1 : 0,
          boot_minus_mono_ms(mono, boot));
      fflush(stdout);
      prev_polled = cur;
      continue;
    }

    if (sig == SIGINT || sig == SIGTERM) {
      exit_sig = sig;
      break;
    }
  }

  get_clocks(&rt, &mono, &boot);
  st = korsak_shutdown();
  free(app.control_buf);
  app.control_buf = NULL;
  pthread_mutex_destroy(&app.mu);

  printf("%ld.%06ld EVENT=SHUTDOWN sig=%d status=%d msg=%s\n", (long)rt.tv_sec,
         rt.tv_nsec / 1000L, exit_sig, (int)st, korsak_strerror(st));
  fflush(stdout);
  return (st == KORSAK_OK) ? 0 : 1;
}
