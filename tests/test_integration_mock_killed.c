/*
 * test_integration_mock_killed.c — Verify killing the logind owner mid-cycle
 * (while in TRANSITION) finishes the cycle with
 * on_resume(KORSAK_SANITIZE_UNKNOWN), clears POWER_EVENTS and SUSPEND_DELAY,
 * and returns the library to ACTIVE.
 */
#include "dbus_test_util.h"
#include "korsak.h"
#include "test_util.h"

#include <pthread.h>
#include <signal.h>

struct state {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int quiesce_calls;
  int resume_calls;
  int reports;
  korsak_sanitize_result last_res;
};

static bool on_quiesce(void* user, uint32_t timeout_ms) {
  (void)timeout_ms;
  struct state* s = (struct state*)user;
  pthread_mutex_lock(&s->mu);
  s->quiesce_calls++;
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);
  return true;
}

static void on_resume(void* user, korsak_sanitize_result res) {
  struct state* s = (struct state*)user;
  pthread_mutex_lock(&s->mu);
  s->resume_calls++;
  s->last_res = res;
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);
}

static void changed(void* user, uint32_t caps) {
  struct state* s = user;
  pthread_mutex_lock(&s->mu);
  TEST_ASSERT(s->resume_calls == 1 && !(caps & KORSAK_CAP_POWER_EVENTS));
  s->reports++;
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);
}

static void test_mock_killed_mid_cycle(void) {
  const char* mock_pid_env = getenv("KORSAK_TEST_MOCK_PID");
  TEST_ASSERT_MSG(
      mock_pid_env != NULL && mock_pid_env[0] != '\0',
      "KORSAK_TEST_MOCK_PID not set; run via scripts/run_with_mock_logind.sh");
  pid_t mock_pid = (pid_t)strtol(mock_pid_env, NULL, 10);
  TEST_ASSERT(mock_pid > 1);

  sd_bus* bus = dbus_test_open_system();

  struct state s;
  memset(&s, 0, sizeof(s));
  TEST_ASSERT(pthread_mutex_init(&s.mu, NULL) == 0);
  test_cond_init_monotonic(&s.cv);

  korsak_config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.on_quiesce = on_quiesce;
  cfg.on_resume = on_resume;
  cfg.user = &s;
  cfg.on_caps_change = changed;
  cfg.required_caps = KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY;

  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  void* buf = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(4096u, &buf), KORSAK_OK);
  test_fill_pattern(buf, 4096u, 0xABu);

  /* Start a transition and wait until Korsak wipes and releases inhibitor. */
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, true) == 0);

  pthread_mutex_lock(&s.mu);
  struct timespec dl = test_deadline_monotonic(5000u);
  while (s.quiesce_calls < 1) {
    TEST_ASSERT(pthread_cond_timedwait(&s.cv, &s.mu, &dl) == 0);
  }
  pthread_mutex_unlock(&s.mu);
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, false, 5000u));

  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 0), KORSAK_OK);
  /* Kill the mock mid-cycle (no PrepareForSleep(false) will ever arrive). */
  TEST_ASSERT(kill(mock_pid, SIGKILL) == 0);

  uint64_t deadline = test_now_ns() + 5000000000ULL;
  while (korsak_last_sanitize() != KORSAK_SANITIZE_UNKNOWN) {
    TEST_ASSERT(test_now_ns() < deadline);
    test_sleep_ms(1);
  }
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
  /* Korsak must call on_resume(KORSAK_SANITIZE_UNKNOWN) and clear caps. */
  pthread_mutex_lock(&s.mu);
  dl = test_deadline_monotonic(5000u);
  while (s.resume_calls < 1 || s.reports < 1) {
    TEST_ASSERT_MSG(
        pthread_cond_timedwait(&s.cv, &s.mu, &dl) == 0,
        "timed out waiting for on_resume(UNKNOWN) after mock killed");
  }
  TEST_ASSERT(s.reports == 1);
  korsak_sanitize_result res = s.last_res;
  pthread_mutex_unlock(&s.mu);

  TEST_ASSERT_EQ_U32((uint32_t)res, (uint32_t)KORSAK_SANITIZE_UNKNOWN);
  TEST_ASSERT_EQ_U32((uint32_t)korsak_last_sanitize(),
                     (uint32_t)KORSAK_SANITIZE_UNKNOWN);

  uint32_t caps = korsak_capabilities();
  TEST_ASSERT((caps & KORSAK_CAP_POWER_EVENTS) == 0u);
  TEST_ASSERT((caps & KORSAK_CAP_SUSPEND_DELAY) == 0u);

  /* Memory was zeroed after on_quiesce returned true, and alloc works again. */
  TEST_ASSERT(test_is_all_zero(buf, 4096u));
  void* p2 = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(64u, &p2), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_free(p2), KORSAK_OK);

  TEST_ASSERT_STATUS(korsak_free(buf), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);

  sd_bus_unref(bus);
  TEST_ASSERT(pthread_cond_destroy(&s.cv) == 0);
  TEST_ASSERT(pthread_mutex_destroy(&s.mu) == 0);
}

int main(void) {
  test_run("mock_killed_mid_cycle", test_mock_killed_mid_cycle);
  return 0;
}
