/*
 * test_integration_lifecycle.c — Mock-logind integration tests covering:
 *   1. Inhibitor held after init + InhibitDelayMaxUSec budget
 *   2. Full PrepareForSleep(true)/(false) cycle, callback reentrancy,
 *      alloc->ERR_SUSPENDING & free works during transition,
 *      inhibitor released then re-acquired BEFORE on_resume(OK),
 *      memory zeroed & pointers still valid, alloc allowed in on_resume
 *   3. Refusal (on_quiesce returns false) -> FAILED with memory untouched
 *   4. Duplicate PrepareForSleep(true) ignored after an accepted quiesce
 *   5. Unmatched PrepareForSleep(false) -> UNKNOWN
 *   6. Cancelled transitions (false arrives while on_quiesce is running)
 *   7. Spoofed signals (broadcast & directed unicast) from non-owner ignored
 *   8. Shutdown during slow on_quiesce (blocks until return, no on_resume)
 *   9. 100 repeated cycles + fd-leak verification
 */
#include "dbus_test_util.h"
#include "korsak.h"
#include "test_util.h"

#include <dirent.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* The logind mock hands Korsak the write end of a pipe as the inhibitor.
 * Inspect from the backend thread at close(), before the mock can observe EOF.
 */
static _Thread_local const void* wipe_before_close;
static _Thread_local size_t wipe_len;

int __real_close(int fd);
__attribute__((used)) int __wrap_close(int fd) {
  if (wipe_before_close != NULL) {
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode) &&
        (fcntl(fd, F_GETFL) & O_ACCMODE) == O_WRONLY) {
      TEST_ASSERT(fcntl(fd, F_GETFD) & FD_CLOEXEC);
      TEST_ASSERT_MSG(test_is_all_zero(wipe_before_close, wipe_len),
                      "inhibitor closed before managed memory was wiped");
      wipe_before_close = NULL;
    }
  }
  return __real_close(fd);
}

static void fork_during_lifecycle(void) {
  pid_t child = fork();
  TEST_ASSERT(child >= 0);
  if (!child) _exit(korsak_init(NULL) == KORSAK_ERR_STATE ? 0 : 1);
  int status;
  TEST_ASSERT(waitpid(child, &status, 0) == child && status == 0);
}
static bool start_observed;
static _Thread_local bool simulate_suspend;

int __real_clock_gettime(clockid_t clock_id, struct timespec* time);
__attribute__((used)) int __wrap_clock_gettime(clockid_t clock_id,
                                               struct timespec* time) {
  int status = __real_clock_gettime(clock_id, time);
  if (status == 0 && clock_id == CLOCK_BOOTTIME && simulate_suspend) {
    time->tv_sec++;
  }
  return status;
}

int __real_eventfd(unsigned int initval, int flags);
__attribute__((used)) int __wrap_eventfd(unsigned int initval, int flags) {
  TEST_ASSERT_STATUS(korsak_free(NULL), KORSAK_OK);
  TEST_ASSERT(flags & EFD_CLOEXEC);
  if (!start_observed) fork_during_lifecycle();
  start_observed = true;
  return __real_eventfd(initval, flags);
}

struct cb_state {
  pthread_mutex_t mu;
  pthread_cond_t cv;

  int quiesce_calls;
  int resume_calls;
  uint32_t last_timeout_ms;
  korsak_sanitize_result last_resume_result;

  bool quiesce_return_val;
  bool hold_quiesce;
  bool release_quiesce;
  bool quiesce_exited;
  bool simulate_suspend_on_exit;
  const void* verify_wipe;
  size_t verify_wipe_len;

  bool check_quiesce_reentrancy;
  korsak_status q_init_st;
  korsak_status q_shutdown_st;
  korsak_status q_alloc_st;
  void* q_free_ptr;
  korsak_status q_free_st;

  bool check_resume_reentrancy;
  korsak_status r_init_st;
  korsak_status r_shutdown_st;
  korsak_status r_alloc_st;
  korsak_status r_free_st;

  bool check_inhibitor_in_resume;
  int resume_inhibitor_count;
  bool shutdown_finished;
};

static void cb_state_init(struct cb_state* s) {
  memset(s, 0, sizeof(*s));
  TEST_ASSERT(pthread_mutex_init(&s->mu, NULL) == 0);
  test_cond_init_monotonic(&s->cv);
  s->quiesce_return_val = true;
  s->resume_inhibitor_count = -1;
}

static void cb_state_destroy(struct cb_state* s) {
  TEST_ASSERT(pthread_cond_destroy(&s->cv) == 0);
  TEST_ASSERT(pthread_mutex_destroy(&s->mu) == 0);
}

static void cb_state_reset_counts(struct cb_state* s) {
  pthread_mutex_lock(&s->mu);
  s->quiesce_calls = 0;
  s->resume_calls = 0;
  s->last_timeout_ms = 0u;
  s->last_resume_result = KORSAK_SANITIZE_NONE;
  s->quiesce_return_val = true;
  s->hold_quiesce = false;
  s->release_quiesce = false;
  s->quiesce_exited = false;
  s->check_quiesce_reentrancy = false;
  s->q_free_ptr = NULL;
  s->check_resume_reentrancy = false;
  s->check_inhibitor_in_resume = false;
  s->resume_inhibitor_count = -1;
  pthread_mutex_unlock(&s->mu);
}

static void test_on_resume(void* user, korsak_sanitize_result result);

static bool test_on_quiesce(void* user, uint32_t timeout_ms) {
  struct cb_state* s = (struct cb_state*)user;
  TEST_ASSERT_STATUS(korsak_free(NULL), KORSAK_OK);

  pthread_mutex_lock(&s->mu);
  s->quiesce_calls++;
  s->last_timeout_ms = timeout_ms;
  s->quiesce_exited = false;
  bool check_reent = s->check_quiesce_reentrancy;
  void* free_ptr = s->q_free_ptr;
  s->q_free_ptr = NULL;
  bool hold = s->hold_quiesce;
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);

  if (check_reent) {
    korsak_config dummy;
    memset(&dummy, 0, sizeof(dummy));
    dummy.on_quiesce = test_on_quiesce;
    dummy.on_resume = test_on_resume;
    korsak_status init_st = korsak_init(&dummy);
    korsak_status shut_st = korsak_shutdown();
    void* tmp = (void*)(uintptr_t)0x1u;
    korsak_status alloc_st = korsak_alloc(64u, &tmp);
    TEST_ASSERT(tmp == NULL);
    (void)korsak_capabilities();
    (void)korsak_last_sanitize();
    TEST_ASSERT(korsak_strerror(alloc_st) != NULL);

    pthread_mutex_lock(&s->mu);
    s->q_init_st = init_st;
    s->q_shutdown_st = shut_st;
    s->q_alloc_st = alloc_st;
    pthread_mutex_unlock(&s->mu);
  }

  if (free_ptr != NULL) {
    korsak_status fst = korsak_free(free_ptr);
    pthread_mutex_lock(&s->mu);
    s->q_free_st = fst;
    pthread_mutex_unlock(&s->mu);
  }

  pthread_mutex_lock(&s->mu);
  if (hold) {
    struct timespec dl = test_deadline_monotonic(5000u);
    while (!s->release_quiesce) {
      int r = pthread_cond_timedwait(&s->cv, &s->mu, &dl);
      TEST_ASSERT_MSG(r == 0, "test did not release on_quiesce: %s",
                      strerror(r));
    }
  }

  if (hold && !s->quiesce_return_val) fork_during_lifecycle();
  bool ret = s->quiesce_return_val;
  wipe_before_close = s->verify_wipe;
  wipe_len = s->verify_wipe_len;
  simulate_suspend = s->simulate_suspend_on_exit;
  s->quiesce_exited = true;
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);
  return ret;
}

static void test_on_resume(void* user, korsak_sanitize_result result) {
  struct cb_state* s = (struct cb_state*)user;
  simulate_suspend = false;
  TEST_ASSERT_STATUS(korsak_free(NULL), KORSAK_OK);
  TEST_ASSERT_MSG(wipe_before_close == NULL,
                  "inhibitor close was not observed");

  pthread_mutex_lock(&s->mu);
  TEST_ASSERT_MSG(s->quiesce_calls == 0 || s->quiesce_exited,
                  "on_resume overlapped on_quiesce");
  bool check_inh = s->check_inhibitor_in_resume;
  bool check_reent = s->check_resume_reentrancy;
  pthread_mutex_unlock(&s->mu);

  int inh_count = -1;
  if (check_inh) {
    /* Open a dedicated connection inside the callback thread so we never
     * share an sd_bus* across threads. */
    sd_bus* cb_bus = dbus_test_open_system();
    int r = dbus_test_count_korsak_inhibitors(cb_bus, &inh_count);
    TEST_ASSERT_MSG(r == 0, "ListInhibitors in on_resume failed: %s",
                    strerror(-r));
    sd_bus_unref(cb_bus);
  }

  if (check_reent) {
    korsak_config dummy;
    memset(&dummy, 0, sizeof(dummy));
    dummy.on_quiesce = test_on_quiesce;
    dummy.on_resume = test_on_resume;
    korsak_status init_st = korsak_init(&dummy);
    korsak_status shut_st = korsak_shutdown();
    void* p = NULL;
    korsak_status alloc_st = korsak_alloc(128u, &p);
    korsak_status free_st =
        (alloc_st == KORSAK_OK) ? korsak_free(p) : KORSAK_ERR_INVALID;

    pthread_mutex_lock(&s->mu);
    s->r_init_st = init_st;
    s->r_shutdown_st = shut_st;
    s->r_alloc_st = alloc_st;
    s->r_free_st = free_st;
    pthread_mutex_unlock(&s->mu);
  }

  pthread_mutex_lock(&s->mu);
  s->resume_calls++;
  s->last_resume_result = result;
  s->resume_inhibitor_count = inh_count;
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);
}

static void wait_quiesce_count(struct cb_state* s, int expected,
                               uint32_t timeout_ms) {
  pthread_mutex_lock(&s->mu);
  struct timespec dl = test_deadline_monotonic(timeout_ms);
  while (s->quiesce_calls < expected) {
    int r = pthread_cond_timedwait(&s->cv, &s->mu, &dl);
    TEST_ASSERT_MSG(r == 0,
                    "timed out waiting for on_quiesce count %d (got %d)",
                    expected, s->quiesce_calls);
  }
  pthread_mutex_unlock(&s->mu);
}

static void wait_resume_count(struct cb_state* s, int expected,
                              uint32_t timeout_ms) {
  pthread_mutex_lock(&s->mu);
  struct timespec dl = test_deadline_monotonic(timeout_ms);
  while (s->resume_calls < expected) {
    int r = pthread_cond_timedwait(&s->cv, &s->mu, &dl);
    TEST_ASSERT_MSG(r == 0, "timed out waiting for on_resume count %d (got %d)",
                    expected, s->resume_calls);
  }
  pthread_mutex_unlock(&s->mu);
}

static korsak_config make_cfg(struct cb_state* s, uint32_t req_caps) {
  korsak_config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.on_quiesce = test_on_quiesce;
  cfg.on_resume = test_on_resume;
  cfg.user = s;
  cfg.required_caps = req_caps;
  cfg.flags = 0u;
  return cfg;
}

static sd_bus* g_bus = NULL;

static void test_full_cycle_budget_reentrancy_and_ordering(void) {
  struct cb_state st;
  cb_state_init(&st);

  /* A 2 s property gives a budget of at most 1950 ms after the margin. */
  TEST_ASSERT(dbus_test_set_delay_max_usec(g_bus, 2000000ULL) == 0);

  uint32_t all_caps = KORSAK_CAP_LOCK | KORSAK_CAP_NODUMP |
                      KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY;
  korsak_config cfg = make_cfg(&st, all_caps);
  start_observed = false;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT_MSG(start_observed,
                  "free(NULL) probe did not run during STARTING");
  TEST_ASSERT_EQ_U32(korsak_capabilities() & all_caps, all_caps);
  TEST_ASSERT_EQ_U32((uint32_t)korsak_last_sanitize(),
                     (uint32_t)KORSAK_SANITIZE_NONE);

  /* Inhibitor must be held right after korsak_init returns. */
  int inh_count = 0;
  TEST_ASSERT(dbus_test_count_korsak_inhibitors(g_bus, &inh_count) == 0);
  TEST_ASSERT_MSG(inh_count == 1,
                  "expected 1 korsak inhibitor after init, got %d", inh_count);

  /* Allocate three secret buffers: one kept, one freed from app thread during
   * transition, one freed from inside on_quiesce. */
  void* buf_keep = NULL;
  void* buf_free_app = NULL;
  void* buf_free_cb = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(8192u, &buf_keep), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_alloc(4096u, &buf_free_app), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_alloc(4096u, &buf_free_cb), KORSAK_OK);
  test_fill_pattern(buf_keep, 8192u, 0x11u);
  test_fill_pattern(buf_free_app, 4096u, 0x22u);
  test_fill_pattern(buf_free_cb, 4096u, 0x33u);

  /* Keep a second volatile alias pointer to buf_keep to verify zeroization
   * through an independent pointer (survives -O3 -flto). */
  const volatile uint8_t* alias_keep = (const volatile uint8_t*)buf_keep;

  pthread_mutex_lock(&st.mu);
  st.hold_quiesce = true;
  st.check_quiesce_reentrancy = true;
  st.q_free_ptr = buf_free_cb;
  st.check_inhibitor_in_resume = true;
  st.check_resume_reentrancy = true;
  st.verify_wipe = buf_keep;
  st.verify_wipe_len = 8192u;
  pthread_mutex_unlock(&st.mu);

  /* A living fork child must not retain the parent's delay inhibitor. */
  int child_gate[2];
  TEST_ASSERT(pipe(child_gate) == 0);
  pid_t child = fork();
  TEST_ASSERT(child >= 0);
  if (child == 0) {
    close(child_gate[1]);
    char unused;
    ssize_t count;
    do {
      count = read(child_gate[0], &unused, 1);
    } while (count < 0 && errno == EINTR);
    _exit(count == 0 ? 0 : 1);
  }
  TEST_ASSERT(close(child_gate[0]) == 0);

  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_quiesce_count(&st, 1, 5000u);

  /* While in TRANSITION (on_quiesce blocked):
   * - korsak_alloc from app thread must fail with KORSAK_ERR_SUSPENDING.
   * - korsak_free from app thread must still succeed. */
  void* blocked_alloc = (void*)(uintptr_t)0xbeefu;
  TEST_ASSERT_STATUS(korsak_free(NULL), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_alloc(64u, &blocked_alloc), KORSAK_ERR_SUSPENDING);
  TEST_ASSERT(blocked_alloc == NULL);
  TEST_ASSERT_STATUS(korsak_free(buf_free_app), KORSAK_OK);

  /* Release on_quiesce so Korsak zeroizes and releases the inhibitor. */
  pthread_mutex_lock(&st.mu);
  st.release_quiesce = true;
  pthread_cond_broadcast(&st.cv);
  pthread_mutex_unlock(&st.mu);

  /* Wait until Korsak releases the delay inhibitor. */
  TEST_ASSERT_MSG(dbus_test_wait_inhibitor(g_bus, false, 5000u),
                  "korsak inhibitor was not released after on_quiesce");
  TEST_ASSERT(close(child_gate[1]) == 0);
  int child_status;
  TEST_ASSERT(waitpid(child, &child_status, 0) == child);
  TEST_ASSERT(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);

  /* Still in TRANSITION before PrepareForSleep(false): alloc still rejected. */
  blocked_alloc = (void*)(uintptr_t)0xbeefu;
  TEST_ASSERT_STATUS(korsak_alloc(64u, &blocked_alloc), KORSAK_ERR_SUSPENDING);
  TEST_ASSERT(blocked_alloc == NULL);

  /* Check on_quiesce timeout budget and reentrancy results. */
  pthread_mutex_lock(&st.mu);
  TEST_ASSERT_MSG(st.last_timeout_ms > 0u && st.last_timeout_ms <= 1950u,
                  "unexpected timeout_ms=%" PRIu32
                  " for 2s InhibitDelayMaxUSec",
                  st.last_timeout_ms);
  TEST_ASSERT_STATUS(st.q_init_st, KORSAK_ERR_STATE);
  TEST_ASSERT_STATUS(st.q_shutdown_st, KORSAK_ERR_STATE);
  TEST_ASSERT_STATUS(st.q_alloc_st, KORSAK_ERR_SUSPENDING);
  TEST_ASSERT_STATUS(st.q_free_st, KORSAK_OK);
  pthread_mutex_unlock(&st.mu);

  /* Emit PrepareForSleep(false): inhibitor must be re-acquired BEFORE
   * on_resume. */
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
  wait_resume_count(&st, 1, 5000u);

  pthread_mutex_lock(&st.mu);
  TEST_ASSERT_EQ_U32((uint32_t)st.last_resume_result,
                     (uint32_t)KORSAK_SANITIZE_OK);
  TEST_ASSERT_MSG(st.resume_inhibitor_count == 1,
                  "D8 ordering violation: inhibitor was NOT held when "
                  "on_resume ran (count=%d)",
                  st.resume_inhibitor_count);
  TEST_ASSERT_STATUS(st.r_init_st, KORSAK_ERR_STATE);
  TEST_ASSERT_STATUS(st.r_shutdown_st, KORSAK_ERR_STATE);
  TEST_ASSERT_STATUS(st.r_alloc_st, KORSAK_OK);
  TEST_ASSERT_STATUS(st.r_free_st, KORSAK_OK);
  pthread_mutex_unlock(&st.mu);

  TEST_ASSERT_EQ_U32((uint32_t)korsak_last_sanitize(),
                     (uint32_t)KORSAK_SANITIZE_OK);

  /* Surviving allocation must be zeroed and still valid at original address. */
  for (size_t i = 0; i < 8192u; i++) {
    TEST_ASSERT_MSG(alias_keep[i] == 0u,
                    "non-zero byte 0x%02x at offset %zu after sanitize",
                    (unsigned)alias_keep[i], i);
  }
  test_fill_pattern(buf_keep, 8192u, 0x99u);
  TEST_ASSERT(test_check_pattern(buf_keep, 8192u, 0x99u));

  TEST_ASSERT_STATUS(korsak_free(buf_keep), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));
  cb_state_destroy(&st);
}

static void test_quiesce_refusal(void) {
  struct cb_state st;
  cb_state_init(&st);

  korsak_config cfg =
      make_cfg(&st, KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  void* buf = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(4096u, &buf), KORSAK_OK);
  test_fill_pattern(buf, 4096u, 0x5Au);

  pthread_mutex_lock(&st.mu);
  st.quiesce_return_val = false;
  st.check_inhibitor_in_resume = true;
  pthread_mutex_unlock(&st.mu);

  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_quiesce_count(&st, 1, 5000u);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));

  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
  wait_resume_count(&st, 1, 5000u);

  pthread_mutex_lock(&st.mu);
  TEST_ASSERT_EQ_U32((uint32_t)st.last_resume_result,
                     (uint32_t)KORSAK_SANITIZE_FAILED);
  TEST_ASSERT(st.resume_inhibitor_count == 1);
  pthread_mutex_unlock(&st.mu);

  TEST_ASSERT_EQ_U32((uint32_t)korsak_last_sanitize(),
                     (uint32_t)KORSAK_SANITIZE_FAILED);

  /* Refusal must leave managed memory untouched. */
  TEST_ASSERT_MSG(test_check_pattern(buf, 4096u, 0x5Au),
                  "memory was modified despite on_quiesce returning false");

  TEST_ASSERT_STATUS(korsak_free(buf), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));
  cb_state_destroy(&st);
}

static void test_wipe_after_simulated_suspend(void) {
  struct cb_state st;
  cb_state_init(&st);
  st.simulate_suspend_on_exit = true;
  korsak_config cfg =
      make_cfg(&st, KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  void* buf = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(4096u, &buf), KORSAK_OK);
  test_fill_pattern(buf, 4096u, 0xB4u);

  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_quiesce_count(&st, 1, 5000u);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
  wait_resume_count(&st, 1, 5000u);

  pthread_mutex_lock(&st.mu);
  TEST_ASSERT_EQ_U32((uint32_t)st.last_resume_result, KORSAK_SANITIZE_FAILED);
  pthread_mutex_unlock(&st.mu);
  TEST_ASSERT_EQ_U32((uint32_t)korsak_last_sanitize(), KORSAK_SANITIZE_FAILED);
  TEST_ASSERT(test_is_all_zero(buf, 4096u));

  TEST_ASSERT_STATUS(korsak_free(buf), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));
  cb_state_destroy(&st);
}

static void test_duplicate_true_and_unmatched_false(void) {
  struct cb_state st;
  cb_state_init(&st);

  korsak_config cfg =
      make_cfg(&st, KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  /* 1. Unmatched PrepareForSleep(false) while ACTIVE -> on_resume(UNKNOWN). */
  pthread_mutex_lock(&st.mu);
  st.check_inhibitor_in_resume = true;
  pthread_mutex_unlock(&st.mu);

  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
  wait_resume_count(&st, 1, 5000u);

  pthread_mutex_lock(&st.mu);
  TEST_ASSERT_EQ_U32((uint32_t)st.quiesce_calls, 0u);
  TEST_ASSERT_EQ_U32((uint32_t)st.last_resume_result,
                     (uint32_t)KORSAK_SANITIZE_UNKNOWN);
  TEST_ASSERT(st.resume_inhibitor_count == 1);
  pthread_mutex_unlock(&st.mu);
  TEST_ASSERT_EQ_U32((uint32_t)korsak_last_sanitize(),
                     (uint32_t)KORSAK_SANITIZE_UNKNOWN);

  /* 2. Duplicate PrepareForSleep(true) after an accepted quiesce is ignored. */
  cb_state_reset_counts(&st);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_quiesce_count(&st, 1, 5000u);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));

  /* Send duplicate true, then send false; on_quiesce count must stay 1. */
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
  wait_resume_count(&st, 1, 5000u);

  pthread_mutex_lock(&st.mu);
  TEST_ASSERT_EQ_U32((uint32_t)st.quiesce_calls, 1u);
  TEST_ASSERT_EQ_U32((uint32_t)st.resume_calls, 1u);
  TEST_ASSERT_EQ_U32((uint32_t)st.last_resume_result,
                     (uint32_t)KORSAK_SANITIZE_OK);
  pthread_mutex_unlock(&st.mu);

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));
  cb_state_destroy(&st);
}

static void test_cancelled_transition(void) {
  struct cb_state st;
  cb_state_init(&st);

  korsak_config cfg =
      make_cfg(&st, KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  void* buf = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(4096u, &buf), KORSAK_OK);
  test_fill_pattern(buf, 4096u, 0xC3u);

  /* Hold on_quiesce while PrepareForSleep(false) arrives immediately (cancel).
   */
  pthread_mutex_lock(&st.mu);
  st.hold_quiesce = true;
  st.quiesce_return_val = true;
  st.check_inhibitor_in_resume = true;
  pthread_mutex_unlock(&st.mu);

  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_quiesce_count(&st, 1, 5000u);

  /* Emit cancel (false) BEFORE on_quiesce returns. */
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
  /* EmitSignal replied while on_quiesce was held, so the cancel is queued. */
  pthread_mutex_lock(&st.mu);
  TEST_ASSERT_EQ_U32((uint32_t)st.resume_calls, 0u);
  st.release_quiesce = true;
  pthread_cond_broadcast(&st.cv);
  pthread_mutex_unlock(&st.mu);

  wait_resume_count(&st, 1, 5000u);

  pthread_mutex_lock(&st.mu);
  TEST_ASSERT_EQ_U32((uint32_t)st.last_resume_result,
                     (uint32_t)KORSAK_SANITIZE_OK);
  TEST_ASSERT(st.resume_inhibitor_count == 1);
  pthread_mutex_unlock(&st.mu);

  /* Per D2, since on_quiesce returned true, memory MUST be zeroed. */
  TEST_ASSERT(test_is_all_zero(buf, 4096u));

  /* State is ACTIVE again: alloc succeeds. */
  void* p2 = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(64u, &p2), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_free(p2), KORSAK_OK);

  TEST_ASSERT_STATUS(korsak_free(buf), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));
  cb_state_destroy(&st);
}

static void test_spoofed_signal_ignored(void) {
  struct cb_state st;
  cb_state_init(&st);

  korsak_config cfg =
      make_cfg(&st, KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  void* buf = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(4096u, &buf), KORSAK_OK);
  test_fill_pattern(buf, 4096u, 0xE7u);

  /* Open a separate non-owner connection to spoof signals. */
  sd_bus* spoofer = dbus_test_open_system();
  const char* spoofer_name = NULL;
  const char* test_bus_name = NULL;
  char login1_owner[128] = {0};
  TEST_ASSERT(sd_bus_get_unique_name(spoofer, &spoofer_name) >= 0);
  TEST_ASSERT(sd_bus_get_unique_name(g_bus, &test_bus_name) >= 0);
  TEST_ASSERT(dbus_test_get_name_owner(g_bus, "org.freedesktop.login1",
                                       login1_owner,
                                       sizeof(login1_owner)) == 0);

  /* 1. Broadcast spoofed PrepareForSleep(true) and (false). */
  TEST_ASSERT(dbus_test_send_spoofed_prepare_for_sleep(spoofer, NULL, true) ==
              0);
  TEST_ASSERT(dbus_test_send_spoofed_prepare_for_sleep(spoofer, NULL, false) ==
              0);

  /* 2. Directed spoofed signals to Korsak's unique name. This private bus
   * has just the mock, the driver, the spoofer, and Korsak itself. */
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message* reply = NULL;
  int r = sd_bus_call_method(spoofer, "org.freedesktop.DBus",
                             "/org/freedesktop/DBus", "org.freedesktop.DBus",
                             "ListNames", &err, &reply, "");
  TEST_ASSERT(r >= 0);
  TEST_ASSERT(sd_bus_message_enter_container(reply, 'a', "s") >= 0);
  const char* peer = NULL;
  char korsak_peer[256] = {0};
  while (sd_bus_message_read(reply, "s", &peer) > 0) {
    if (peer[0] == ':' && strcmp(peer, spoofer_name) != 0 &&
        strcmp(peer, test_bus_name) != 0 && strcmp(peer, login1_owner) != 0) {
      TEST_ASSERT_MSG(korsak_peer[0] == '\0',
                      "unexpected peer on private bus: %s", peer);
      TEST_ASSERT(strlen(peer) < sizeof(korsak_peer));
      strcpy(korsak_peer, peer);
    }
  }
  TEST_ASSERT(sd_bus_message_exit_container(reply) >= 0);
  sd_bus_message_unref(reply);
  sd_bus_error_free(&err);
  TEST_ASSERT_MSG(korsak_peer[0] != '\0',
                  "expected to find Korsak's unique bus name on private bus");
  /* Claim login1 before sending the directed sleep signals. */
  sd_bus_message* change = NULL;
  TEST_ASSERT(sd_bus_message_new_signal(
                  spoofer, &change, "/org/freedesktop/DBus",
                  "org.freedesktop.DBus", "NameOwnerChanged") >= 0);
  TEST_ASSERT(sd_bus_message_set_destination(change, korsak_peer) >= 0);
  TEST_ASSERT(sd_bus_message_append(change, "sss", "org.freedesktop.login1",
                                    login1_owner, spoofer_name) >= 0);
  TEST_ASSERT(sd_bus_send(spoofer, change, NULL) >= 0);
  sd_bus_message_unref(change);
  TEST_ASSERT(dbus_test_send_spoofed_prepare_for_sleep(spoofer, korsak_peer,
                                                       true) == 0);
  TEST_ASSERT(dbus_test_send_spoofed_prepare_for_sleep(spoofer, korsak_peer,
                                                       false) == 0);

  /* All messages came from the same connection. The backend must process
   * those signals before it can reply to this Peer.Ping. */
  r = sd_bus_call_method(spoofer, korsak_peer, "/org/freedesktop/login1",
                         "org.freedesktop.DBus.Peer", "Ping", &err, NULL, "");
  TEST_ASSERT_MSG(r >= 0, "Korsak Peer.Ping failed: %s", strerror(-r));
  sd_bus_error_free(&err);
  sd_bus_unref(spoofer);

  pthread_mutex_lock(&st.mu);
  TEST_ASSERT_EQ_U32((uint32_t)st.quiesce_calls, 0u);
  TEST_ASSERT_EQ_U32((uint32_t)st.resume_calls, 0u);
  pthread_mutex_unlock(&st.mu);

  TEST_ASSERT_EQ_U32((uint32_t)korsak_last_sanitize(),
                     (uint32_t)KORSAK_SANITIZE_NONE);
  TEST_ASSERT(test_check_pattern(buf, 4096u, 0xE7u));

  /* Verify inhibitor is still held and allocations still work. */
  int inh_count = 0;
  TEST_ASSERT(dbus_test_count_korsak_inhibitors(g_bus, &inh_count) == 0);
  TEST_ASSERT(inh_count == 1);
  void* p2 = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(64u, &p2), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_free(p2), KORSAK_OK);

  /* Finally prove genuine signals from the real owner still work. */
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_quiesce_count(&st, 1, 5000u);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
  wait_resume_count(&st, 1, 5000u);
  TEST_ASSERT(test_is_all_zero(buf, 4096u));
  pthread_mutex_lock(&st.mu);
  TEST_ASSERT_EQ_U32((uint32_t)st.quiesce_calls, 1u);
  TEST_ASSERT_EQ_U32((uint32_t)st.resume_calls, 1u);
  TEST_ASSERT_EQ_U32((uint32_t)st.last_resume_result, KORSAK_SANITIZE_OK);
  pthread_mutex_unlock(&st.mu);

  TEST_ASSERT_STATUS(korsak_free(buf), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));
  cb_state_destroy(&st);
}

static void* shutdown_worker(void* arg) {
  struct cb_state* s = arg;
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  pthread_mutex_lock(&s->mu);
  TEST_ASSERT_MSG(s->quiesce_exited,
                  "shutdown returned before on_quiesce finished");
  s->shutdown_finished = true;
  pthread_mutex_unlock(&s->mu);
  return NULL;
}

static void test_shutdown_during_quiesce(void) {
  struct cb_state st;
  cb_state_init(&st);

  korsak_config cfg =
      make_cfg(&st, KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  void* secret;
  TEST_ASSERT_STATUS(korsak_alloc(64, &secret), KORSAK_OK);
  test_fill_pattern(secret, 64, 7);
  st.verify_wipe = secret;
  st.verify_wipe_len = 64;
  st.quiesce_return_val = false;
  pthread_mutex_lock(&st.mu);
  st.hold_quiesce = true;
  pthread_mutex_unlock(&st.mu);

  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_quiesce_count(&st, 1, 5000u);

  /* Queue a resume while on_quiesce is blocked, then enter STOPPING. */
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
  pthread_t thread;
  TEST_ASSERT(pthread_create(&thread, NULL, shutdown_worker, &st) == 0);

  uint64_t deadline = test_now_ns() + 5000000000ULL;
  for (;;) {
    void* p = (void*)(uintptr_t)0xbeefu;
    korsak_status status = korsak_alloc(64u, &p);
    TEST_ASSERT(p == NULL);
    if (status == KORSAK_ERR_STATE) {
      break;
    }
    TEST_ASSERT_STATUS(status, KORSAK_ERR_SUSPENDING);
    TEST_ASSERT_MSG(test_now_ns() < deadline,
                    "shutdown did not enter STOPPING");
    test_sleep_ms(1u);
  }
  TEST_ASSERT_STATUS(korsak_free(NULL), KORSAK_OK);

  pthread_mutex_lock(&st.mu);
  TEST_ASSERT(!st.shutdown_finished);
  TEST_ASSERT(!st.quiesce_exited);
  st.release_quiesce = true;
  pthread_cond_broadcast(&st.cv);
  pthread_mutex_unlock(&st.mu);

  TEST_ASSERT(pthread_join(thread, NULL) == 0);
  TEST_ASSERT(st.shutdown_finished);
  TEST_ASSERT_MSG(st.resume_calls == 0,
                  "on_resume was called %d times after korsak_shutdown started",
                  st.resume_calls);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));
  cb_state_destroy(&st);
}

static int count_open_fds(void) {
  DIR* d = opendir("/proc/self/fd");
  TEST_ASSERT(d != NULL);
  int n = 0;
  while (readdir(d) != NULL) {
    n++;
  }
  closedir(d);
  return n;
}

static void test_100_repeated_cycles(void) {
  struct cb_state st;
  cb_state_init(&st);

  int fds_idle = count_open_fds();
  korsak_config cfg =
      make_cfg(&st, KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  void* buf1 = NULL;
  void* buf2 = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(4096u, &buf1), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_alloc(16384u, &buf2), KORSAK_OK);

  /* Warm up 1 cycle, then snapshot open fd count. */
  test_fill_pattern(buf1, 4096u, 1u);
  test_fill_pattern(buf2, 16384u, 2u);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_quiesce_count(&st, 1, 5000u);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
  wait_resume_count(&st, 1, 5000u);
  TEST_ASSERT(test_is_all_zero(buf1, 4096u));
  TEST_ASSERT(test_is_all_zero(buf2, 16384u));

  int fds_before = count_open_fds();

  for (int i = 0; i < 100; i++) {
    uint8_t seed = (uint8_t)((i % 250) + 1);
    test_fill_pattern(buf1, 4096u, seed);
    test_fill_pattern(buf2, 16384u, (uint8_t)(seed ^ 0x55u));

    int expected = i + 2;
    TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
    wait_quiesce_count(&st, expected, 5000u);
    TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));

    TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
    wait_resume_count(&st, expected, 5000u);

    pthread_mutex_lock(&st.mu);
    korsak_sanitize_result res = st.last_resume_result;
    pthread_mutex_unlock(&st.mu);
    TEST_ASSERT_EQ_U32((uint32_t)res, (uint32_t)KORSAK_SANITIZE_OK);

    TEST_ASSERT(test_is_all_zero(buf1, 4096u));
    TEST_ASSERT(test_is_all_zero(buf2, 16384u));
  }

  int fds_after = count_open_fds();
  TEST_ASSERT_MSG(fds_after <= fds_before,
                  "possible fd leak over 100 cycles: %d -> %d", fds_before,
                  fds_after);

  TEST_ASSERT_STATUS(korsak_free(buf1), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_free(buf2), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, 5000u));
  TEST_ASSERT_MSG(count_open_fds() == fds_idle,
                  "shutdown leaked a backend descriptor");
  cb_state_destroy(&st);
}

/* Stray output in a daemon that closed its standard descriptors must not reach
 * the shutdown eventfd or the inhibitor. */
static void test_leaves_standard_descriptors_free(void) {
  int saved[3];
  bool taken = false;
  fflush(stdout);
  for (int fd = 0; fd < 3; ++fd) {
    saved[fd] = fcntl(fd, F_DUPFD_CLOEXEC, 100);
    TEST_ASSERT(saved[fd] >= 0 && close(fd) == 0);
  }
  struct cb_state s;
  cb_state_init(&s);
  korsak_config cfg = {
      .on_quiesce = test_on_quiesce,
      .on_resume = test_on_resume,
      .user = &s,
      .required_caps = KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY};
  korsak_status status = korsak_init(&cfg);
  for (int fd = 0; fd < 3; ++fd) {
    taken |= fcntl(fd, F_GETFD) >= 0;
    TEST_ASSERT(dup2(saved[fd], fd) == fd && close(saved[fd]) == 0);
  }
  TEST_ASSERT_STATUS(status, KORSAK_OK);
  TEST_ASSERT_MSG(!taken, "Korsak uses a standard descriptor");
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  cb_state_destroy(&s);
}

static void test_stalled_broker(void) {
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  int len = snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "korsak-%ld",
                     (long)getpid());
  int listener = socket(AF_UNIX, SOCK_STREAM, 0);
  TEST_ASSERT(listener >= 0);
  TEST_ASSERT(bind(listener, (struct sockaddr*)&addr,
                   (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 +
                               (size_t)len)) == 0);
  TEST_ASSERT(listen(listener, 2) == 0);
  char address[160];
  snprintf(address, sizeof(address), "unix:abstract=%s", addr.sun_path + 1);
  TEST_ASSERT(setenv("DBUS_SYSTEM_BUS_ADDRESS", address, 1) == 0);
  struct cb_state st;
  cb_state_init(&st);
  korsak_config cfg = make_cfg(&st, 0);
  uint64_t start = test_now_ns();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  uint64_t elapsed = test_now_ns() - start;
  TEST_ASSERT(elapsed >= 1900000000ULL && elapsed < 3500000000ULL);
  TEST_ASSERT(!(korsak_capabilities() & KORSAK_CAP_POWER_EVENTS));
  int first = accept(listener, NULL, NULL);
  TEST_ASSERT(first >= 0);
  close(first);
  struct pollfd fd = {.fd = listener, .events = POLLIN};
  TEST_ASSERT(poll(&fd, 1, 3000) == 1);
  int retry = accept(listener, NULL, NULL);
  TEST_ASSERT(retry >= 0);
  /* Keep the child's client descriptor open past parent shutdown. */
  int gate[2];
  TEST_ASSERT(pipe(gate) == 0);
  pid_t child = fork();
  TEST_ASSERT(child >= 0);
  if (!child) {
    close(gate[1]);
    char byte;
    _exit(read(gate[0], &byte, 1) == 0 ? 0 : 1);
  }
  close(gate[0]);
  start = test_now_ns();
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(test_now_ns() - start < 1000000000ULL);
  fd.fd = retry;
  char bytes[256];
  ssize_t received;
  do {
    TEST_ASSERT(poll(&fd, 1, 1000) == 1);
    received = read(retry, bytes, sizeof(bytes));
  } while (received > 0);
  TEST_ASSERT(received == 0);
  close(gate[1]);
  int status;
  TEST_ASSERT(waitpid(child, &status, 0) == child && !status);
  close(retry);
  close(listener);
  cb_state_destroy(&st);
}

int main(void) {
  g_bus = dbus_test_open_system();

  test_run("full_cycle_budget_reentrancy_and_ordering",
           test_full_cycle_budget_reentrancy_and_ordering);
  test_run("quiesce_refusal", test_quiesce_refusal);
  test_run("wipe_after_simulated_suspend", test_wipe_after_simulated_suspend);
  test_run("duplicate_true_and_unmatched_false",
           test_duplicate_true_and_unmatched_false);
  test_run("cancelled_transition", test_cancelled_transition);
  test_run("spoofed_signal_ignored", test_spoofed_signal_ignored);
  test_run("shutdown_during_quiesce", test_shutdown_during_quiesce);
  test_run("100_repeated_cycles", test_100_repeated_cycles);
  test_run("leaves_standard_descriptors_free",
           test_leaves_standard_descriptors_free);
  test_run("stalled_broker", test_stalled_broker);

  sd_bus_unref(g_bus);
  return 0;
}
