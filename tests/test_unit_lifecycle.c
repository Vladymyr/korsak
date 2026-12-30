/*
 * test_unit_lifecycle.c — Unit tests for init/shutdown, config validation,
 * capabilities without bus, re-init, and concurrent init/shutdown.
 */
#include "korsak.h"
#include "test_util.h"

#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <unistd.h>

/* TSan adds a thread of its own. */
#if defined(__SANITIZE_THREAD__)
#define KORSAK_TEST_UNDER_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define KORSAK_TEST_UNDER_TSAN 1
#endif
#endif

static bool dummy_quiesce(void* user, uint32_t timeout_ms) {
  (void)user;
  (void)timeout_ms;
  return true;
}

static void dummy_resume(void* user, korsak_sanitize_result result) {
  (void)user;
  (void)result;
}

static korsak_config make_default_config(void) {
  korsak_config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.on_quiesce = dummy_quiesce;
  cfg.on_resume = dummy_resume;
  cfg.user = NULL;
  cfg.required_caps = 0u;
  cfg.flags = 0u;
  return cfg;
}

static void test_strerror_all(void) {
  for (int s = 0; s <= (int)KORSAK_ERR_QUIESCE_REFUSED; s++) {
    const char* msg = korsak_strerror((korsak_status)s);
    TEST_ASSERT(msg != NULL);
    TEST_ASSERT(msg[0] != '\0');
  }
  /* Out-of-range status codes must still return non-NULL. */
  const char* neg = korsak_strerror((korsak_status)-1);
  const char* hi = korsak_strerror((korsak_status)999);
  TEST_ASSERT(neg != NULL && neg[0] != '\0');
  TEST_ASSERT(hi != NULL && hi[0] != '\0');
}

static void test_uninitialized_state(void) {
  TEST_ASSERT_EQ_U32(korsak_capabilities(), 0u);
  TEST_ASSERT_EQ_U32((uint32_t)korsak_last_sanitize(),
                     (uint32_t)KORSAK_SANITIZE_NONE);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_ERR_STATE);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 20), KORSAK_ERR_STATE);
  TEST_ASSERT_STATUS(korsak_free(NULL), KORSAK_OK);

  void* p = (void*)(uintptr_t)0x1234u;
  TEST_ASSERT_STATUS(korsak_alloc(64u, &p), KORSAK_ERR_STATE);
  TEST_ASSERT(p == NULL);

  int dummy = 0;
  TEST_ASSERT_STATUS(korsak_free(&dummy), KORSAK_ERR_STATE);
}

static void test_invalid_config(void) {
  TEST_ASSERT_STATUS(korsak_init(NULL), KORSAK_ERR_INVALID);
  TEST_ASSERT_EQ_U32(korsak_capabilities(), 0u);

  korsak_config cfg = make_default_config();
  cfg.on_quiesce = NULL;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_INVALID);

  cfg = make_default_config();
  cfg.on_resume = NULL;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_INVALID);

  cfg = make_default_config();
  cfg.on_quiesce = NULL;
  cfg.on_resume = NULL;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_INVALID);

  cfg = make_default_config();
  cfg.flags = 1u;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_INVALID);

  cfg = make_default_config();
  cfg.flags = 0x80000000u;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_INVALID);

  /* A known but unavailable capability must not mask an unknown bit. */
  cfg = make_default_config();
  cfg.required_caps = 1u << 24;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_INVALID);
  cfg.required_caps |= KORSAK_CAP_POWER_EVENTS;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_INVALID);
  TEST_ASSERT_EQ_U32(korsak_capabilities(), 0u);
}

static void test_required_caps_without_bus(void) {
  /* Unit tests run with DBUS_SYSTEM_BUS_ADDRESS=unix:path=/nonexistent. */
  korsak_config cfg = make_default_config();
  cfg.required_caps = KORSAK_CAP_POWER_EVENTS;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_UNSUPPORTED);
  TEST_ASSERT_EQ_U32(korsak_capabilities(), 0u);

  cfg = make_default_config();
  cfg.required_caps = KORSAK_CAP_SUSPEND_DELAY;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_UNSUPPORTED);
  TEST_ASSERT_EQ_U32(korsak_capabilities(), 0u);

  /* LOCK + NODUMP should succeed even with no system bus. */
  cfg = make_default_config();
  cfg.required_caps = KORSAK_CAP_LOCK | KORSAK_CAP_NODUMP;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  uint32_t caps = korsak_capabilities();
  TEST_ASSERT((caps & KORSAK_CAP_LOCK) != 0u);
  TEST_ASSERT((caps & KORSAK_CAP_NODUMP) != 0u);
  TEST_ASSERT((caps & KORSAK_CAP_POWER_EVENTS) == 0u);
  TEST_ASSERT((caps & KORSAK_CAP_SUSPEND_DELAY) == 0u);
  TEST_ASSERT_EQ_U32((uint32_t)korsak_last_sanitize(),
                     (uint32_t)KORSAK_SANITIZE_NONE);

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT_EQ_U32(korsak_capabilities(), 0u);
}

static void test_double_init_and_reinit(void) {
  korsak_config cfg = make_default_config();

  for (int round = 0; round < 5; round++) {
    TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
    TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_STATE);

    void* p = NULL;
    TEST_ASSERT_STATUS(korsak_alloc(128u, &p), KORSAK_OK);
    TEST_ASSERT(p != NULL);
    test_fill_pattern(p, 128u, (uint8_t)(round + 1));
    TEST_ASSERT_STATUS(korsak_free(p), KORSAK_OK);

    TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
    TEST_ASSERT_STATUS(korsak_free(NULL), KORSAK_OK);
    TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_ERR_STATE);
    TEST_ASSERT_EQ_U32(korsak_capabilities(), 0u);
  }
}

static void test_shutdown_releases_remaining_allocs(void) {
  korsak_config cfg = make_default_config();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  void* ptrs[8];
  for (size_t i = 0; i < 8u; i++) {
    ptrs[i] = NULL;
    size_t sz = (i + 1u) * 512u;
    TEST_ASSERT_STATUS(korsak_alloc(sz, &ptrs[i]), KORSAK_OK);
    TEST_ASSERT(ptrs[i] != NULL);
    test_fill_pattern(ptrs[i], sz, (uint8_t)(i + 10u));
  }

  /* Deliberately leave all allocations live; shutdown must wipe and unmap. */
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT_EQ_U32(korsak_capabilities(), 0u);
}

struct race_ctx {
  pthread_barrier_t barrier;
  korsak_config cfg;
  _Atomic int ok_count;
  _Atomic int state_err_count;
  _Atomic int other_err_count;
};

static void* race_init_worker(void* arg) {
  struct race_ctx* ctx = (struct race_ctx*)arg;
  pthread_barrier_wait(&ctx->barrier);
  korsak_status st = korsak_init(&ctx->cfg);
  if (st == KORSAK_OK) {
    atomic_fetch_add(&ctx->ok_count, 1);
  } else if (st == KORSAK_ERR_STATE) {
    atomic_fetch_add(&ctx->state_err_count, 1);
  } else {
    atomic_fetch_add(&ctx->other_err_count, 1);
  }
  return NULL;
}

static void* race_shutdown_worker(void* arg) {
  struct race_ctx* ctx = (struct race_ctx*)arg;
  pthread_barrier_wait(&ctx->barrier);
  korsak_status st = korsak_shutdown();
  if (st == KORSAK_OK) {
    atomic_fetch_add(&ctx->ok_count, 1);
  } else if (st == KORSAK_ERR_STATE) {
    atomic_fetch_add(&ctx->state_err_count, 1);
  } else {
    atomic_fetch_add(&ctx->other_err_count, 1);
  }
  return NULL;
}

static void test_concurrent_init_and_shutdown(void) {
  enum { NTHREADS = 8 };
  pthread_t threads[NTHREADS];
  struct race_ctx ctx;

  for (int round = 0; round < 3; round++) {
    ctx.cfg = make_default_config();
    atomic_init(&ctx.ok_count, 0);
    atomic_init(&ctx.state_err_count, 0);
    atomic_init(&ctx.other_err_count, 0);
    TEST_ASSERT(pthread_barrier_init(&ctx.barrier, NULL, NTHREADS) == 0);

    for (int i = 0; i < NTHREADS; i++) {
      TEST_ASSERT(pthread_create(&threads[i], NULL, race_init_worker, &ctx) ==
                  0);
    }
    for (int i = 0; i < NTHREADS; i++) {
      TEST_ASSERT(pthread_join(threads[i], NULL) == 0);
    }
    TEST_ASSERT(pthread_barrier_destroy(&ctx.barrier) == 0);

    TEST_ASSERT_EQ_U32((uint32_t)atomic_load(&ctx.ok_count), 1u);
    TEST_ASSERT_EQ_U32((uint32_t)atomic_load(&ctx.state_err_count),
                       (uint32_t)(NTHREADS - 1));
    TEST_ASSERT_EQ_U32((uint32_t)atomic_load(&ctx.other_err_count), 0u);

    /* Now race korsak_shutdown across all NTHREADS. */
    atomic_init(&ctx.ok_count, 0);
    atomic_init(&ctx.state_err_count, 0);
    atomic_init(&ctx.other_err_count, 0);
    TEST_ASSERT(pthread_barrier_init(&ctx.barrier, NULL, NTHREADS) == 0);

    for (int i = 0; i < NTHREADS; i++) {
      TEST_ASSERT(
          pthread_create(&threads[i], NULL, race_shutdown_worker, &ctx) == 0);
    }
    for (int i = 0; i < NTHREADS; i++) {
      TEST_ASSERT(pthread_join(threads[i], NULL) == 0);
    }
    TEST_ASSERT(pthread_barrier_destroy(&ctx.barrier) == 0);

    TEST_ASSERT_EQ_U32((uint32_t)atomic_load(&ctx.ok_count), 1u);
    TEST_ASSERT_EQ_U32((uint32_t)atomic_load(&ctx.state_err_count),
                       (uint32_t)(NTHREADS - 1));
    TEST_ASSERT_EQ_U32((uint32_t)atomic_load(&ctx.other_err_count), 0u);
    TEST_ASSERT_EQ_U32(korsak_capabilities(), 0u);
  }
}

struct notify_callbacks {
  pthread_t quiesce_thread;
  pthread_t resume_thread;
  unsigned quiesces;
  unsigned resumes;
  uint32_t budget;
  bool accept;
  pthread_barrier_t* entered;
  pthread_barrier_t* release;
};

static bool notify_quiesce(void* user, uint32_t budget) {
  struct notify_callbacks* c = user;
  c->quiesces++;
  c->quiesce_thread = pthread_self();
  c->budget = budget;
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_ERR_STATE);
  if (c->entered) {
    pthread_barrier_wait(c->entered);
    pthread_barrier_wait(c->release);
  }
  return c->accept;
}

static void notify_resume(void* user, korsak_sanitize_result result) {
  struct notify_callbacks* c = user;
  c->resumes++;
  c->resume_thread = pthread_self();
  TEST_ASSERT_EQ_U32(result, KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 20), KORSAK_ERR_STATE);
  void* p;
  TEST_ASSERT_STATUS(korsak_alloc(32, &p), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_free(p), KORSAK_OK);
}

static void init_notify(struct notify_callbacks* c) {
  korsak_config cfg = {
      .on_quiesce = notify_quiesce, .on_resume = notify_resume, .user = c};
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
}

static void test_application_notify(void) {
  struct notify_callbacks c = {0};
  init_notify(&c);
  TEST_ASSERT(!(korsak_capabilities() & KORSAK_CAP_POWER_EVENTS));
  TEST_ASSERT_STATUS(korsak_notify((korsak_event)0, 0), KORSAK_ERR_INVALID);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_ERR_STATE);

  void* secret;
  TEST_ASSERT_STATUS(korsak_alloc(64, &secret), KORSAK_OK);
  memset(secret, 0xa5, 64);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 7),
                     KORSAK_ERR_QUIESCE_REFUSED);
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_FAILED);
  TEST_ASSERT(((unsigned char*)secret)[0] == 0xa5);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_ERR_STATE);
  void* p;
  TEST_ASSERT_STATUS(korsak_alloc(32, &p), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_free(p), KORSAK_OK);

  c.accept = true;
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 314), KORSAK_OK);
  TEST_ASSERT(c.quiesces == 2 && c.resumes == 0 && c.budget == 314);
  TEST_ASSERT(pthread_equal(c.quiesce_thread, pthread_self()));
  TEST_ASSERT(test_is_all_zero(secret, 64));
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_alloc(32, &p), KORSAK_ERR_SUSPENDING);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 9), KORSAK_ERR_STATE);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, UINT32_MAX), KORSAK_OK);
  TEST_ASSERT(c.quiesces == 2 && c.resumes == 1);
  TEST_ASSERT(pthread_equal(c.resume_thread, pthread_self()));
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_ERR_STATE);

  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 8), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(c.quiesces == 3 && c.resumes == 1);
  init_notify(&c);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_ERR_STATE);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

#ifdef KORSAK_WRAP_WAIT
static _Thread_local bool forwarding;
static atomic_bool waiting;
int __real_pthread_cond_wait(pthread_cond_t*, pthread_mutex_t*);
__attribute__((used)) int __wrap_pthread_cond_wait(pthread_cond_t* cond,
                                                   pthread_mutex_t* mu) {
  if (forwarding) atomic_store(&waiting, true);
  return __real_pthread_cond_wait(cond, mu);
}
static void await_queued(void) {
  uint64_t deadline = test_now_ns() + 2000000000ULL;
  while (!atomic_exchange(&waiting, false)) {
    TEST_ASSERT(test_now_ns() < deadline);
    test_sleep_ms(1);
  }
}
#endif

static void* notify_suspend_worker(void* arg) {
  korsak_status* status = arg;
#ifdef KORSAK_WRAP_WAIT
  forwarding = true;
#endif
  *status = korsak_notify(KORSAK_EVENT_SUSPEND, 25);
  return NULL;
}

static void* notify_shutdown_worker(void* arg) {
  _Atomic bool* finished = arg;
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  atomic_store(finished, true);
  return NULL;
}

static void test_application_notify_concurrent(void) {
  pthread_barrier_t entered, release;
  TEST_ASSERT(pthread_barrier_init(&entered, NULL, 2) == 0);
  TEST_ASSERT(pthread_barrier_init(&release, NULL, 2) == 0);
  struct notify_callbacks c = {
      .accept = true, .entered = &entered, .release = &release};
  init_notify(&c);

  pthread_t first, second;
  korsak_status first_status, second_status;
  TEST_ASSERT(
      pthread_create(&first, NULL, notify_suspend_worker, &first_status) == 0);
  pthread_barrier_wait(&entered);
  TEST_ASSERT(pthread_create(&second, NULL, notify_suspend_worker,
                             &second_status) == 0);
#ifdef KORSAK_WRAP_WAIT
  await_queued();
#endif
  pthread_barrier_wait(&release);
  TEST_ASSERT(pthread_join(first, NULL) == 0 &&
              pthread_join(second, NULL) == 0);
  TEST_ASSERT_STATUS(first_status, KORSAK_OK);
  TEST_ASSERT_STATUS(second_status, KORSAK_ERR_STATE);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
  TEST_ASSERT(c.quiesces == 1 && c.resumes == 1);

  _Atomic bool finished = false;
  pthread_t queued;
  korsak_status queued_status;
  TEST_ASSERT(
      pthread_create(&first, NULL, notify_suspend_worker, &first_status) == 0);
  pthread_barrier_wait(&entered);
  TEST_ASSERT(pthread_create(&queued, NULL, notify_suspend_worker,
                             &queued_status) == 0);
#ifdef KORSAK_WRAP_WAIT
  await_queued();
#endif
  TEST_ASSERT(
      pthread_create(&second, NULL, notify_shutdown_worker, &finished) == 0);
  uint64_t deadline = test_now_ns() + 2000000000ULL;
  for (;;) {
    void* out;
    korsak_status status = korsak_alloc(32, &out);
    if (status == KORSAK_ERR_STATE) {
      break;
    }
    TEST_ASSERT(status == KORSAK_ERR_SUSPENDING && test_now_ns() < deadline);
    test_sleep_ms(1);
  }
  TEST_ASSERT(!atomic_load(&finished));
  TEST_ASSERT(pthread_join(queued, NULL) == 0);
  TEST_ASSERT_STATUS(queued_status, KORSAK_ERR_STATE);
  pthread_barrier_wait(&release);
  TEST_ASSERT(pthread_join(first, NULL) == 0 &&
              pthread_join(second, NULL) == 0);
  TEST_ASSERT_STATUS(first_status, KORSAK_ERR_STATE);
  TEST_ASSERT(c.quiesces == 2 && c.resumes == 1 && atomic_load(&finished));
  TEST_ASSERT(pthread_barrier_destroy(&entered) == 0);
  TEST_ASSERT(pthread_barrier_destroy(&release) == 0);
}

/* A shut-down instance never reports the previous instance's result. */
static void test_result_reset_after_shutdown(void) {
  korsak_config cfg = make_default_config();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 1000u), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0u), KORSAK_OK);
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_NONE);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_NONE);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

/* Read the blocked mask of the only thread besides the caller's. */
static uint64_t other_thread_mask(void) {
  DIR* tasks = opendir("/proc/self/task");
  TEST_ASSERT(tasks != NULL);
  uint64_t mask = 0;
  int found = 0;
  for (struct dirent* task; (task = readdir(tasks)) != NULL;) {
    if (task->d_name[0] == '.' || atoi(task->d_name) == (int)getpid()) {
      continue;
    }
    char path[320];
    snprintf(path, sizeof(path), "/proc/self/task/%s/status", task->d_name);
    FILE* status = fopen(path, "r");
    TEST_ASSERT(status != NULL);
    char line[256];
    while (fgets(line, sizeof(line), status)) {
      if (sscanf(line, "SigBlk: %" SCNx64, &mask) == 1) {
        found++;
      }
    }
    fclose(status);
  }
  closedir(tasks);
  TEST_ASSERT(found == 1);
  return mask;
}

static void test_event_thread_signals(void) {
  sigset_t before, after, term;
  TEST_ASSERT(pthread_sigmask(SIG_SETMASK, NULL, &before) == 0);
  korsak_config cfg = make_default_config();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT(pthread_sigmask(SIG_SETMASK, NULL, &after) == 0);
  TEST_ASSERT(sigismember(&before, SIGTERM) == 0);
  TEST_ASSERT(sigismember(&after, SIGTERM) == 0);

  /* An application may block a signal only after init and then wait for it. */
  sigemptyset(&term);
  sigaddset(&term, SIGTERM);
  TEST_ASSERT(pthread_sigmask(SIG_BLOCK, &term, NULL) == 0);
  TEST_ASSERT(kill(getpid(), SIGTERM) == 0);
  struct timespec timeout = {.tv_sec = 5};
  TEST_ASSERT(sigtimedwait(&term, NULL, &timeout) == SIGTERM);
  TEST_ASSERT(pthread_sigmask(SIG_SETMASK, &before, NULL) == 0);

#ifndef KORSAK_TEST_UNDER_TSAN
  uint64_t mask = other_thread_mask();
  TEST_ASSERT(mask & (1ull << (SIGTERM - 1)));
  TEST_ASSERT(!(mask & (1ull << (SIGSEGV - 1))));
#else
  (void)other_thread_mask;
#endif
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

int main(void) {
  test_run("strerror_all", test_strerror_all);
  test_run("uninitialized_state", test_uninitialized_state);
  test_run("invalid_config", test_invalid_config);
  /* Run before any test that starts a thread. A joined thread can stay in
   * /proc/self/task for a moment. */
  test_run("event_thread_signals", test_event_thread_signals);
  test_run("required_caps_without_bus", test_required_caps_without_bus);
  test_run("double_init_and_reinit", test_double_init_and_reinit);
  test_run("shutdown_releases_remaining_allocs",
           test_shutdown_releases_remaining_allocs);
  test_run("concurrent_init_and_shutdown", test_concurrent_init_and_shutdown);
  test_run("application_notify", test_application_notify);
  test_run("application_notify_concurrent", test_application_notify_concurrent);
  test_run("result_reset_after_shutdown", test_result_reset_after_shutdown);
  return 0;
}
