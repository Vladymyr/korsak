#ifndef KORSAK_SRC_PLATFORM_H_
#define KORSAK_SRC_PLATFORM_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>

typedef SRWLOCK korsak_mutex;
#define KORSAK_MUTEX_INIT SRWLOCK_INIT

#ifdef _MSC_VER
#define KORSAK_THREAD_LOCAL __declspec(thread)
#else
#define KORSAK_THREAD_LOCAL _Thread_local
#endif

static inline void korsak_mutex_lock(korsak_mutex* mutex) {
  AcquireSRWLockExclusive(mutex);
}

static inline bool korsak_mutex_trylock(korsak_mutex* mutex) {
  return TryAcquireSRWLockExclusive(mutex) != 0;
}

static inline void korsak_mutex_unlock(korsak_mutex* mutex) {
  ReleaseSRWLockExclusive(mutex);
}

typedef CONDITION_VARIABLE korsak_cond;
#define KORSAK_COND_INIT CONDITION_VARIABLE_INIT

static inline void korsak_cond_wait(korsak_cond* cond, korsak_mutex* mutex) {
  (void)SleepConditionVariableSRW(cond, mutex, INFINITE, 0);
}

static inline void korsak_cond_broadcast(korsak_cond* cond) {
  WakeAllConditionVariable(cond);
}

typedef volatile LONG korsak_atomic_caps;

static inline uint32_t korsak_caps_load(korsak_atomic_caps* caps) {
  return (uint32_t)InterlockedCompareExchange(caps, 0, 0);
}

static inline void korsak_caps_store(korsak_atomic_caps* caps, uint32_t value) {
  (void)InterlockedExchange(caps, (LONG)value);
}

static inline bool korsak_clock_usec(bool includes_sleep, uint64_t* usec) {
  /* GetTickCount64 includes sleep and hibernation, whereas the unbiased
   * interrupt clock advances only while the system is working. */
  if (includes_sleep) {
    *usec = GetTickCount64() * 1000u;
    return true;
  }

  ULONGLONG ticks;
  if (!QueryUnbiasedInterruptTime(&ticks)) {
    return false;
  }
  *usec = ticks / 10u;
  return true;
}

#else
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>

typedef pthread_mutex_t korsak_mutex;
#define KORSAK_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
#define KORSAK_THREAD_LOCAL _Thread_local

static inline void korsak_mutex_lock(korsak_mutex* mutex) {
  pthread_mutex_lock(mutex);
}

static inline bool korsak_mutex_trylock(korsak_mutex* mutex) {
  return pthread_mutex_trylock(mutex) == 0;
}

static inline void korsak_mutex_unlock(korsak_mutex* mutex) {
  pthread_mutex_unlock(mutex);
}

typedef pthread_cond_t korsak_cond;
#define KORSAK_COND_INIT PTHREAD_COND_INITIALIZER

static inline void korsak_cond_wait(korsak_cond* cond, korsak_mutex* mutex) {
  pthread_cond_wait(cond, mutex);
}

static inline void korsak_cond_broadcast(korsak_cond* cond) {
  pthread_cond_broadcast(cond);
}

_Static_assert(ATOMIC_INT_LOCK_FREE == 2,
               "32-bit capabilities must be lock-free");
typedef _Atomic uint32_t korsak_atomic_caps;

static inline uint32_t korsak_caps_load(korsak_atomic_caps* caps) {
  return atomic_load_explicit(caps, memory_order_relaxed);
}

static inline void korsak_caps_store(korsak_atomic_caps* caps, uint32_t value) {
  atomic_store_explicit(caps, value, memory_order_relaxed);
}

static inline bool korsak_clock_usec(bool includes_sleep, uint64_t* usec) {
  struct timespec now;
  if (clock_gettime(includes_sleep ? CLOCK_BOOTTIME : CLOCK_MONOTONIC, &now) !=
      0) {
    return false;
  }
  *usec = (uint64_t)now.tv_sec * 1000000u + (uint64_t)now.tv_nsec / 1000u;
  return true;
}
#endif

#endif  // KORSAK_SRC_PLATFORM_H_
