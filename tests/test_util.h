/*
 * test_util.h — Minimal C11 test macros and monotonic synchronization helpers.
 */
#ifndef KORSAK_TESTS_TEST_UTIL_H_
#define KORSAK_TESTS_TEST_UTIL_H_

#include "korsak.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TEST_FAIL(...)                                   \
  do {                                                   \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__);                        \
    fputc('\n', stderr);                                 \
    fflush(stderr);                                      \
    exit(1);                                             \
  } while (0)

#define TEST_ASSERT(cond)                                             \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: assertion failed: %s\n", __FILE__, \
              __LINE__, #cond);                                       \
      fflush(stderr);                                                 \
      exit(1);                                                        \
    }                                                                 \
  } while (0)

#define TEST_ASSERT_MSG(cond, ...)                                     \
  do {                                                                 \
    if (!(cond)) {                                                     \
      fprintf(stderr, "FAIL %s:%d: assertion failed (%s): ", __FILE__, \
              __LINE__, #cond);                                        \
      fprintf(stderr, __VA_ARGS__);                                    \
      fputc('\n', stderr);                                             \
      fflush(stderr);                                                  \
      exit(1);                                                         \
    }                                                                  \
  } while (0)

#define TEST_ASSERT_STATUS(actual, expected)                              \
  do {                                                                    \
    korsak_status _a = (actual);                                          \
    korsak_status _e = (expected);                                        \
    if (_a != _e) {                                                       \
      fprintf(stderr, "FAIL %s:%d: status %d (%s) != expected %d (%s)\n", \
              __FILE__, __LINE__, (int)_a, korsak_strerror(_a), (int)_e,  \
              korsak_strerror(_e));                                       \
      fflush(stderr);                                                     \
      exit(1);                                                            \
    }                                                                     \
  } while (0)

#define TEST_ASSERT_EQ_U32(actual, expected)            \
  do {                                                  \
    uint32_t _a = (actual);                             \
    uint32_t _e = (expected);                           \
    if (_a != _e) {                                     \
      fprintf(stderr,                                   \
              "FAIL %s:%d: %" PRIu32 " (0x%" PRIx32     \
              ") != "                                   \
              "expected %" PRIu32 " (0x%" PRIx32 ")\n", \
              __FILE__, __LINE__, _a, _a, _e, _e);      \
      fflush(stderr);                                   \
      exit(1);                                          \
    }                                                   \
  } while (0)

#define TEST_ASSERT_EQ_SIZE(actual, expected)                                  \
  do {                                                                         \
    size_t _a = (actual);                                                      \
    size_t _e = (expected);                                                    \
    if (_a != _e) {                                                            \
      fprintf(stderr, "FAIL %s:%d: %zu != expected %zu\n", __FILE__, __LINE__, \
              _a, _e);                                                         \
      fflush(stderr);                                                          \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static inline uint64_t test_now_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    TEST_FAIL("clock_gettime(CLOCK_MONOTONIC) failed: %s", strerror(errno));
  }
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline struct timespec test_deadline_monotonic(uint32_t timeout_ms) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    TEST_FAIL("clock_gettime(CLOCK_MONOTONIC) failed: %s", strerror(errno));
  }
  ts.tv_sec += (time_t)(timeout_ms / 1000u);
  ts.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec += 1;
    ts.tv_nsec -= 1000000000L;
  }
  return ts;
}

static inline void test_sleep_ms(uint32_t ms) {
  struct timespec req;
  req.tv_sec = (time_t)(ms / 1000u);
  req.tv_nsec = (long)(ms % 1000u) * 1000000L;
  while (nanosleep(&req, &req) == -1 && errno == EINTR) {
  }
}

static inline void test_cond_init_monotonic(pthread_cond_t* cv) {
  pthread_condattr_t attr;
  TEST_ASSERT(pthread_condattr_init(&attr) == 0);
  TEST_ASSERT(pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0);
  TEST_ASSERT(pthread_cond_init(cv, &attr) == 0);
  TEST_ASSERT(pthread_condattr_destroy(&attr) == 0);
}

static inline bool test_is_all_zero(const void* buf, size_t len) {
  const volatile uint8_t* p = (const volatile uint8_t*)buf;
  for (size_t i = 0; i < len; i++) {
    if (p[i] != 0u) {
      return false;
    }
  }
  return true;
}

static inline void test_fill_pattern(void* buf, size_t len, uint8_t seed) {
  uint8_t* p = (uint8_t*)buf;
  for (size_t i = 0; i < len; i++) {
    uint8_t v = (uint8_t)((seed + (uint8_t)(i * 31u + 7u)) | 1u);
    p[i] = v;
  }
}

static inline bool test_check_pattern(const void* buf, size_t len,
                                      uint8_t seed) {
  const uint8_t* p = (const uint8_t*)buf;
  for (size_t i = 0; i < len; i++) {
    uint8_t expected = (uint8_t)((seed + (uint8_t)(i * 31u + 7u)) | 1u);
    if (p[i] != expected) {
      return false;
    }
  }
  return true;
}

static inline void test_run(const char* name, void (*fn)(void)) {
  printf("[RUN ] %s\n", name);
  fflush(stdout);
  fn();
  printf("[PASS] %s\n", name);
  fflush(stdout);
}

#endif  // KORSAK_TESTS_TEST_UTIL_H_
