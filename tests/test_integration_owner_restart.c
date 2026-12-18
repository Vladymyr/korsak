/*
 * test_integration_owner_restart.c — Verify Korsak handles
 * org.freedesktop.login1 owner loss and restart: clears
 * POWER_EVENTS/SUSPEND_DELAY while unowned, re-acquires the delay inhibitor
 * when a new owner appears, and handles PrepareForSleep from the new owner.
 */
#include "dbus_test_util.h"
#include "korsak.h"
#include "test_util.h"

#include <pthread.h>
#include <signal.h>
#include <unistd.h>

struct state {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  uint32_t budget;
  int quiesce_calls;
  int resume_calls;
  korsak_sanitize_result last_res;
};

static bool on_quiesce(void* user, uint32_t timeout_ms) {
  struct state* s = (struct state*)user;
  pthread_mutex_lock(&s->mu);
  s->budget = timeout_ms;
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

static bool wait_caps(uint32_t mask, uint32_t expected, uint32_t timeout_ms) {
  uint64_t dl = test_now_ns() + (uint64_t)timeout_ms * 1000000ULL;
  for (;;) {
    if ((korsak_capabilities() & mask) == expected) {
      return true;
    }
    if (test_now_ns() >= dl) {
      return false;
    }
    test_sleep_ms(10u);
  }
}

static void test_owner_restart(void) {
  const char* mock_pid_env = getenv("KORSAK_TEST_MOCK_PID");
  TEST_ASSERT_MSG(
      mock_pid_env != NULL && mock_pid_env[0] != '\0',
      "KORSAK_TEST_MOCK_PID not set; run via scripts/run_with_mock_logind.sh");
  pid_t old_mock_pid = (pid_t)strtol(mock_pid_env, NULL, 10);
  TEST_ASSERT(old_mock_pid > 1);

  const char* harness_pid_env = getenv("KORSAK_TEST_HARNESS_PID");
  TEST_ASSERT(harness_pid_env != NULL);
  pid_t harness_pid = (pid_t)strtol(harness_pid_env, NULL, 10);
  TEST_ASSERT(harness_pid > 1);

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
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 5000u));

  void* buf = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(4096u, &buf), KORSAK_OK);
  test_fill_pattern(buf, 4096u, 0x44u);

  /* Kill the initial mock logind -> org.freedesktop.login1 loses its owner. */
  TEST_ASSERT(kill(old_mock_pid, SIGTERM) == 0);
  TEST_ASSERT_MSG(
      dbus_test_wait_name_owner(bus, "org.freedesktop.login1", false, 5000u),
      "org.freedesktop.login1 did not disappear after killing mock");

  /* While unowned, POWER_EVENTS and SUSPEND_DELAY must be cleared. */
  uint32_t power_mask = KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY;
  TEST_ASSERT_MSG(wait_caps(power_mask, 0u, 5000u),
                  "caps did not clear after owner vanished (caps=0x%" PRIx32
                  ")",
                  korsak_capabilities());

  /* The harness owns both mock processes and reaps them even on failure. */
  TEST_ASSERT(kill(harness_pid, SIGUSR1) == 0);
  TEST_ASSERT_MSG(
      dbus_test_wait_name_owner(bus, "org.freedesktop.login1", true, 5000u),
      "new mock did not claim org.freedesktop.login1");

  if (getenv("KORSAK_RESTART_AWAKE")) {
    TEST_ASSERT(wait_caps(power_mask, power_mask, 5000u));
    TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 5000u));
    TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
    TEST_ASSERT(!s.quiesce_calls && !s.resume_calls);
    sd_bus_unref(bus);
    pthread_cond_destroy(&s.cv);
    pthread_mutex_destroy(&s.mu);
    return;
  }
  /* The replacement already has PreparingForSleep set. No prepare signal
   * will arrive for this cycle. */
  pthread_mutex_lock(&s.mu);
  struct timespec dl = test_deadline_monotonic(5000u);
  while (s.quiesce_calls < 1) {
    TEST_ASSERT(pthread_cond_timedwait(&s.cv, &s.mu, &dl) == 0);
  }
  TEST_ASSERT_EQ_U32(s.budget, 0u);
  TEST_ASSERT(s.resume_calls == 0);
  pthread_mutex_unlock(&s.mu);
  void* extra = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(64u, &extra), KORSAK_ERR_SUSPENDING);
  TEST_ASSERT(sd_bus_call_method(
                  bus, "org.freedesktop.login1", "/org/freedesktop/login1",
                  "org.freedesktop.DBus.Mock", "UpdateProperties", NULL, NULL,
                  "sa{sv}", "org.freedesktop.login1.Manager", 1,
                  "PreparingForSleep", "b", 0) >= 0);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, false) == 0);
  pthread_mutex_lock(&s.mu);
  dl = test_deadline_monotonic(5000u);
  while (s.resume_calls < 1) {
    TEST_ASSERT(pthread_cond_timedwait(&s.cv, &s.mu, &dl) == 0);
  }
  TEST_ASSERT(s.quiesce_calls == 1 && s.resume_calls == 1);
  TEST_ASSERT(s.last_res == KORSAK_SANITIZE_OK);
  pthread_mutex_unlock(&s.mu);
  TEST_ASSERT(test_is_all_zero(buf, 4096u));
  test_fill_pattern(buf, 4096u, 0x44u);

  TEST_ASSERT_MSG(wait_caps(power_mask, power_mask, 5000u),
                  "owner restart did not restore caps (caps=0x%" PRIx32 ")",
                  korsak_capabilities());
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 5000u));

  /* Drive a full sleep/resume cycle on the new owner to verify Korsak updated
   * its tracked unique sender name and accepts signals from the new owner. */
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, true) == 0);
  pthread_mutex_lock(&s.mu);
  dl = test_deadline_monotonic(5000u);
  while (s.quiesce_calls < 2) {
    TEST_ASSERT_MSG(pthread_cond_timedwait(&s.cv, &s.mu, &dl) == 0,
                    "timed out waiting for on_quiesce from restarted owner");
  }
  pthread_mutex_unlock(&s.mu);

  TEST_ASSERT(dbus_test_wait_inhibitor(bus, false, 5000u));
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, false) == 0);

  pthread_mutex_lock(&s.mu);
  dl = test_deadline_monotonic(5000u);
  while (s.resume_calls < 2) {
    TEST_ASSERT_MSG(pthread_cond_timedwait(&s.cv, &s.mu, &dl) == 0,
                    "timed out waiting for on_resume from restarted owner");
  }
  korsak_sanitize_result res = s.last_res;
  pthread_mutex_unlock(&s.mu);

  TEST_ASSERT_EQ_U32((uint32_t)res, (uint32_t)KORSAK_SANITIZE_OK);
  TEST_ASSERT(test_is_all_zero(buf, 4096u));
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 5000u));

  TEST_ASSERT_STATUS(korsak_free(buf), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);

  sd_bus_unref(bus);
  TEST_ASSERT(pthread_cond_destroy(&s.cv) == 0);
  TEST_ASSERT(pthread_mutex_destroy(&s.mu) == 0);
}

int main(void) {
  test_run("owner_restart", test_owner_restart);
  return 0;
}
