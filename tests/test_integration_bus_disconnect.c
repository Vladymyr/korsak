/*
 * test_integration_bus_disconnect.c — Verify D-Bus daemon disconnect mid-cycle
 * clears POWER_EVENTS and SUSPEND_DELAY, calls
 * on_resume(KORSAK_SANITIZE_UNKNOWN), and lets korsak_shutdown() terminate
 * cleanly without hanging.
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

static void test_bus_disconnect_mid_cycle(void) {
  const char* dbus_pid_env = getenv("KORSAK_TEST_DBUS_PID");
  TEST_ASSERT_MSG(
      dbus_pid_env != NULL && dbus_pid_env[0] != '\0',
      "KORSAK_TEST_DBUS_PID not set; run via scripts/run_with_mock_logind.sh");
  pid_t dbus_pid = (pid_t)strtol(dbus_pid_env, NULL, 10);
  TEST_ASSERT(dbus_pid > 1);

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
  cfg.required_caps = KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY;

  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  void* buf = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(4096u, &buf), KORSAK_OK);
  test_fill_pattern(buf, 4096u, 0xCDu);

  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, true) == 0);
  pthread_mutex_lock(&s.mu);
  struct timespec dl = test_deadline_monotonic(5000u);
  while (s.quiesce_calls < 1) {
    TEST_ASSERT(pthread_cond_timedwait(&s.cv, &s.mu, &dl) == 0);
  }
  pthread_mutex_unlock(&s.mu);
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, false, 5000u));

  /* Kill the private dbus-daemon itself. */
  TEST_ASSERT(kill(dbus_pid, SIGTERM) == 0);

  pthread_mutex_lock(&s.mu);
  dl = test_deadline_monotonic(5000u);
  while (s.resume_calls < 1) {
    TEST_ASSERT_MSG(
        pthread_cond_timedwait(&s.cv, &s.mu, &dl) == 0,
        "timed out waiting for on_resume(UNKNOWN) after bus disconnect");
  }
  korsak_sanitize_result res = s.last_res;
  pthread_mutex_unlock(&s.mu);

  TEST_ASSERT_EQ_U32((uint32_t)res, (uint32_t)KORSAK_SANITIZE_UNKNOWN);
  TEST_ASSERT_EQ_U32((uint32_t)korsak_last_sanitize(),
                     (uint32_t)KORSAK_SANITIZE_UNKNOWN);

  uint32_t caps = korsak_capabilities();
  TEST_ASSERT((caps & KORSAK_CAP_POWER_EVENTS) == 0u);
  TEST_ASSERT((caps & KORSAK_CAP_SUSPEND_DELAY) == 0u);

  TEST_ASSERT(test_is_all_zero(buf, 4096u));
  TEST_ASSERT_STATUS(korsak_free(buf), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);

  sd_bus_unref(bus);
  TEST_ASSERT(pthread_cond_destroy(&s.cv) == 0);
  TEST_ASSERT(pthread_mutex_destroy(&s.mu) == 0);
}

int main(void) {
  test_run("bus_disconnect_mid_cycle", test_bus_disconnect_mid_cycle);
  return 0;
}
