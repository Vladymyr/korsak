/*
 * test_integration_clock.c — Suspend-detection tests (DESIGN.md D7, D14).
 *
 * CLOCK_BOOTTIME is shifted process-wide through --wrap=clock_gettime to
 * simulate time spent suspended (MONOTONIC stops, BOOTTIME keeps counting).
 *   1. A suspend that happens after the awake baseline but before the queued
 *      PrepareForSleep(true) is processed must report FAILED, not OK; the
 *      following clean cycle reports OK again (baseline is refreshed).
 *   2. A suspend Korsak never saw is reported lazily as UNKNOWN by
 *      korsak_last_sanitize(); short clock noise is not.
 *   3. A failed baseline sample reports UNKNOWN, then FAILED after a wipe,
 *      until a resume samples a valid baseline.
 *   4. Without a held delay inhibitor, on_quiesce gets a zero budget, and the
 *      inhibitor is re-armed on the unmatched resume.
 */
#include "dbus_test_util.h"
#include "korsak.h"
#include "test_util.h"

#include <signal.h>
#include <stdatomic.h>

static _Atomic int64_t boot_shift_usec;
static atomic_bool boot_clock_fails;
static _Thread_local unsigned preempt_sample;
/* While nonzero, counts this thread's clock reads. The thread then loses
 * PREEMPT_USEC of awake time after the middle read of each sample attempt. */
enum { PREEMPT_USEC = 200000 };
static _Thread_local unsigned slow_reads;
static _Atomic int64_t awake_shift_usec;

int __real_clock_gettime(clockid_t clock_id, struct timespec* time);
__attribute__((used)) int __wrap_clock_gettime(clockid_t clock_id,
                                               struct timespec* time) {
  if (clock_id == CLOCK_BOOTTIME && atomic_load(&boot_clock_fails)) {
    errno = EINVAL;
    return -1;
  }
  int status = __real_clock_gettime(clock_id, time);
  if (preempt_sample) {
    if (preempt_sample == 1 && clock_id == CLOCK_MONOTONIC) time->tv_sec--;
    preempt_sample++;
  }
  if (status == 0 &&
      (clock_id == CLOCK_BOOTTIME || clock_id == CLOCK_MONOTONIC)) {
    int64_t shift = atomic_load(&awake_shift_usec);
    if (clock_id == CLOCK_BOOTTIME) shift += atomic_load(&boot_shift_usec);
    int64_t nsec = (int64_t)time->tv_nsec + (shift % 1000000) * 1000;
    time->tv_sec += (time_t)(shift / 1000000 + nsec / 1000000000);
    time->tv_nsec = (long)(nsec % 1000000000);
  }
  if (slow_reads && slow_reads++ % 3 == 2) {
    atomic_fetch_add(&awake_shift_usec, PREEMPT_USEC);
  }
  return status;
}

static void simulate_suspend_usec(int64_t usec) {
  atomic_fetch_add(&boot_shift_usec, usec);
}

struct cb {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int quiesce_calls;
  int resume_calls;
  uint32_t last_timeout_ms;
  korsak_sanitize_result last_result;
  uint32_t resume_caps;
  bool suspend_inside_resume;
};

static struct cb g_cb;

static bool on_quiesce(void* user, uint32_t timeout_ms) {
  struct cb* c = user;
  pthread_mutex_lock(&c->mu);
  c->quiesce_calls++;
  c->last_timeout_ms = timeout_ms;
  pthread_cond_broadcast(&c->cv);
  pthread_mutex_unlock(&c->mu);
  return true;
}

static void on_resume(void* user, korsak_sanitize_result result) {
  struct cb* c = user;
  pthread_mutex_lock(&c->mu);
  if (c->suspend_inside_resume) {
    /* The app is repopulating secrets here; the system then suspends
     * while the next PrepareForSleep(true) is still queued. */
    c->suspend_inside_resume = false;
    simulate_suspend_usec(10 * 1000000);
  }
  c->resume_calls++;
  c->last_result = result;
  c->resume_caps = korsak_capabilities();
  pthread_cond_broadcast(&c->cv);
  pthread_mutex_unlock(&c->mu);
}

static void cb_reset(void) {
  pthread_mutex_lock(&g_cb.mu);
  g_cb.quiesce_calls = 0;
  g_cb.resume_calls = 0;
  g_cb.last_timeout_ms = UINT32_MAX;
  g_cb.last_result = KORSAK_SANITIZE_NONE;
  g_cb.suspend_inside_resume = false;
  pthread_mutex_unlock(&g_cb.mu);
}

static bool wait_resumes(int n) {
  struct timespec deadline = test_deadline_monotonic(5000);
  pthread_mutex_lock(&g_cb.mu);
  while (g_cb.resume_calls < n) {
    if (pthread_cond_timedwait(&g_cb.cv, &g_cb.mu, &deadline) != 0) {
      break;
    }
  }
  bool ok = g_cb.resume_calls >= n;
  pthread_mutex_unlock(&g_cb.mu);
  return ok;
}

static korsak_sanitize_result cycle(sd_bus* bus, int expected_resumes) {
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, true) >= 0);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, false) >= 0);
  TEST_ASSERT_MSG(wait_resumes(expected_resumes), "on_resume not called");
  pthread_mutex_lock(&g_cb.mu);
  korsak_sanitize_result r = g_cb.last_result;
  pthread_mutex_unlock(&g_cb.mu);
  return r;
}

static korsak_config config(void) {
  korsak_config cfg = {
      .on_quiesce = on_quiesce, .on_resume = on_resume, .user = &g_cb};
  return cfg;
}

static atomic_bool fail_state;
static atomic_bool queue_sleep;
static atomic_bool fail_delay;
static atomic_bool change_after_inhibit;

int __real_sd_bus_get_property_trivial(sd_bus*, const char*, const char*,
                                       const char*, const char*, sd_bus_error*,
                                       char, void*);
__attribute__((used)) int __wrap_sd_bus_get_property_trivial(
    sd_bus* bus, const char* destination, const char* path,
    const char* interface, const char* member, sd_bus_error* error, char type,
    void* value) {
  if (!strcmp(member, "InhibitDelayMaxUSec")) {
    if (atomic_exchange(&fail_delay, false)) return -ETIMEDOUT;
    if (atomic_exchange(&queue_sleep, false)) {
      sd_bus* control = dbus_test_open_system();
      TEST_ASSERT(dbus_test_emit_prepare_for_sleep(control, true) == 0);
      TEST_ASSERT(dbus_test_emit_prepare_for_sleep(control, false) == 0);
      sd_bus_unref(control);
    }
    if (atomic_exchange(&change_after_inhibit, false))
      atomic_store(&fail_state, true);
  }
  if (strcmp(member, "PreparingForSleep") == 0 &&
      atomic_exchange(&fail_state, false)) {
    return -ETIMEDOUT;
  }
  return __real_sd_bus_get_property_trivial(bus, destination, path, interface,
                                            member, error, type, value);
}

static void test_unknown_sleep_state(void) {
  sd_bus* bus = dbus_test_open_system();
  TEST_ASSERT(dbus_test_set_preparing_for_sleep(bus, true) >= 0);
  korsak_config cfg = config();
  cfg.required_caps = KORSAK_CAP_POWER_EVENTS;
  atomic_store(&fail_state, true);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_UNSUPPORTED);
  TEST_ASSERT(!atomic_load(&fail_state));
  TEST_ASSERT(dbus_test_set_preparing_for_sleep(bus, false) >= 0);
  sd_bus_unref(bus);
}

static sd_bus* failed_wake(int mock_pid) {
  sd_bus* bus = dbus_test_open_system();
  cb_reset();
  korsak_config cfg = config();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 2000));
  atomic_store(&fail_state, true);
  korsak_sanitize_result result = cycle(bus, 1);
  /* Stop the mock only after it has replied to the emit calls, and before the
   * 1 s retry, so the retry finds no owner. */
  if (mock_pid > 1) {
    TEST_ASSERT(kill(mock_pid, SIGTERM) == 0);
  }
  TEST_ASSERT_EQ_U32(result, KORSAK_SANITIZE_UNKNOWN);
  /* Resume must precede reconnection, even if the next read succeeds. */
  pthread_mutex_lock(&g_cb.mu);
  TEST_ASSERT(!(g_cb.resume_caps & KORSAK_CAP_POWER_EVENTS));
  pthread_mutex_unlock(&g_cb.mu);
  void* block;
  TEST_ASSERT_STATUS(korsak_alloc(64, &block), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_free(block), KORSAK_OK);
  return bus;
}

static void test_transient_wake_failure(void) {
  sd_bus* bus = failed_wake(0);
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 5000));
  TEST_ASSERT_EQ_U32(cycle(bus, 2), KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  sd_bus_unref(bus);
}

static void test_owner_lost_at_wake(void) {
  const char* mock = getenv("KORSAK_TEST_MOCK_PID");
  const char* harness = getenv("KORSAK_TEST_HARNESS_PID");
  TEST_ASSERT(mock && harness && atoi(mock) > 1 && atoi(harness) > 1);
  sd_bus* bus = failed_wake(atoi(mock));
  TEST_ASSERT(
      dbus_test_wait_name_owner(bus, "org.freedesktop.login1", false, 5000));
  TEST_ASSERT(kill(atoi(harness), SIGUSR1) == 0);
  TEST_ASSERT(
      dbus_test_wait_name_owner(bus, "org.freedesktop.login1", true, 5000));
  /* The replacement starts with a sleep in progress. */
  pthread_mutex_lock(&g_cb.mu);
  struct timespec deadline = test_deadline_monotonic(5000);
  while (g_cb.quiesce_calls < 2) {
    TEST_ASSERT(pthread_cond_timedwait(&g_cb.cv, &g_cb.mu, &deadline) == 0);
  }
  pthread_mutex_unlock(&g_cb.mu);
  TEST_ASSERT(dbus_test_set_preparing_for_sleep(bus, false) >= 0);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, false) >= 0);
  TEST_ASSERT(wait_resumes(2));
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 5000));
  TEST_ASSERT_EQ_U32(cycle(bus, 3), KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  sd_bus_unref(bus);
}

static void test_suspend_while_prepare_queued(void) {
  sd_bus* bus = dbus_test_open_system();
  cb_reset();
  korsak_config cfg = config();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 2000));

  void* p = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(64, &p), KORSAK_OK);

  /* Clean cycle first; then make the simulated suspend land inside it. */
  pthread_mutex_lock(&g_cb.mu);
  g_cb.suspend_inside_resume = true;
  pthread_mutex_unlock(&g_cb.mu);
  TEST_ASSERT_EQ_U32(cycle(bus, 1), KORSAK_SANITIZE_OK);

  /* Secrets repopulated in on_resume were in RAM during that suspend. */
  memset(p, 0xA5, 64);
  TEST_ASSERT_EQ_U32(cycle(bus, 2), KORSAK_SANITIZE_FAILED);
  TEST_ASSERT(
      test_is_all_zero(p, 64)); /* quiesce returned true: wiped anyway */

  /* Baseline refreshed before on_resume: the next clean cycle is OK. */
  TEST_ASSERT_EQ_U32(cycle(bus, 3), KORSAK_SANITIZE_OK);
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_OK);

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  sd_bus_unref(bus);
}

static void test_unobserved_suspend_reported_lazily(void) {
  sd_bus* bus = dbus_test_open_system();
  cb_reset();
  korsak_config cfg = config();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_NONE);

  simulate_suspend_usec(500000); /* below the 1 s threshold */
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_NONE);

  simulate_suspend_usec(5 * 1000000); /* e.g. echo mem > /sys/power/state */
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_UNKNOWN);
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_UNKNOWN);
  pthread_mutex_lock(&g_cb.mu);
  TEST_ASSERT(g_cb.quiesce_calls == 0 && g_cb.resume_calls == 0);
  pthread_mutex_unlock(&g_cb.mu);

  /* A status query cannot erase evidence of exposure before a wipe. */
  TEST_ASSERT_EQ_U32(cycle(bus, 1), KORSAK_SANITIZE_FAILED);
  TEST_ASSERT_EQ_U32(cycle(bus, 2), KORSAK_SANITIZE_OK);

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  sd_bus_unref(bus);
}

static void test_failed_baseline_is_not_ok(void) {
  sd_bus* bus = dbus_test_open_system();
  cb_reset();
  korsak_config cfg = config();
  atomic_store(&boot_clock_fails, true);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  atomic_store(&boot_clock_fails, false);
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 2000));

  /* No sleep happened, but nothing proves it. */
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_UNKNOWN);
  TEST_ASSERT_EQ_U32(cycle(bus, 1), KORSAK_SANITIZE_FAILED);
  /* The resume sampled a valid baseline. */
  TEST_ASSERT_EQ_U32(cycle(bus, 2), KORSAK_SANITIZE_OK);

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  sd_bus_unref(bus);
}

/* Starting while logind is already preparing for sleep: the transition cannot
 * be delayed and on_quiesce was never offered, so Korsak must start closed
 * (alloc -> SUSPENDING) and report UNKNOWN on the matching resume. */
static void test_preparing_at_start_starts_closed(void) {
  sd_bus* bus = dbus_test_open_system();
  cb_reset();
  TEST_ASSERT(dbus_test_set_preparing_for_sleep(bus, true) >= 0);
  korsak_config cfg = config();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT((korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY) == 0);
  TEST_ASSERT((korsak_capabilities() & KORSAK_CAP_POWER_EVENTS) != 0);
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, false, 1000));
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_UNKNOWN);
  void* p = (void*)1;
  TEST_ASSERT_STATUS(korsak_alloc(64, &p), KORSAK_ERR_SUSPENDING);
  TEST_ASSERT(p == NULL);

  TEST_ASSERT(dbus_test_set_preparing_for_sleep(bus, false) >= 0);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, false) >= 0);
  TEST_ASSERT(wait_resumes(1));
  pthread_mutex_lock(&g_cb.mu);
  TEST_ASSERT(g_cb.quiesce_calls == 0);
  TEST_ASSERT_EQ_U32(g_cb.last_result, KORSAK_SANITIZE_UNKNOWN);
  pthread_mutex_unlock(&g_cb.mu);

  /* Re-armed on resume; normal operation with the full logind budget. */
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 2000));
  TEST_ASSERT((korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY) != 0);
  TEST_ASSERT_STATUS(korsak_alloc(64, &p), KORSAK_OK);
  TEST_ASSERT_EQ_U32(cycle(bus, 2), KORSAK_SANITIZE_OK);
  pthread_mutex_lock(&g_cb.mu);
  TEST_ASSERT(g_cb.last_timeout_ms > 1000u);
  pthread_mutex_unlock(&g_cb.mu);

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  sd_bus_unref(bus);
}

/* Make the mock deny Inhibit (as polkit may in sandboxes). Irreversible for
 * this mock instance, so this test runs last. */
static int deny_inhibit(sd_bus* bus) {
  sd_bus_error err = SD_BUS_ERROR_NULL;
  int r = sd_bus_call_method(
      bus, "org.freedesktop.login1", "/org/freedesktop/login1",
      "org.freedesktop.DBus.Mock", "AddMethod", &err, NULL, "sssss",
      "org.freedesktop.login1.Manager", "Inhibit", "ssss", "h",
      "raise dbus.exceptions.DBusException('denied', "
      "name='org.freedesktop.DBus.Error.AccessDenied')");
  sd_bus_error_free(&err);
  return r;
}

/* Without a held delay lock logind does not wait, so on_quiesce gets no
 * budget, and the denied lock is reported through caps, not as an error. */
static void test_denied_inhibitor_zero_budget(void) {
  sd_bus* bus = dbus_test_open_system();
  cb_reset();
  TEST_ASSERT(deny_inhibit(bus) >= 0);
  korsak_config cfg = config();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT((korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY) == 0);
  TEST_ASSERT((korsak_capabilities() & KORSAK_CAP_POWER_EVENTS) != 0);
  void* p = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(64, &p), KORSAK_OK);
  test_fill_pattern(p, 64, 3);

  TEST_ASSERT_EQ_U32(cycle(bus, 1), KORSAK_SANITIZE_OK);
  pthread_mutex_lock(&g_cb.mu);
  TEST_ASSERT(g_cb.quiesce_calls == 1);
  TEST_ASSERT_EQ_U32(g_cb.last_timeout_ms, 0u);
  pthread_mutex_unlock(&g_cb.mu);
  TEST_ASSERT(test_is_all_zero(p, 64));
  TEST_ASSERT((korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY) == 0);

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  sd_bus_unref(bus);
}

static void test_startup_snapshot(void) {
  cb_reset();
  korsak_config cfg = config();
  cfg.required_caps = KORSAK_CAP_POWER_EVENTS;
  atomic_store(&fail_delay, true);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_UNSUPPORTED);
  atomic_store(&change_after_inhibit, true);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_UNSUPPORTED);
  TEST_ASSERT(!atomic_load(&fail_state));
  atomic_store(&queue_sleep, true);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  sd_bus* bus = dbus_test_open_system();
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, false) == 0);
  TEST_ASSERT(wait_resumes(1));
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(g_cb.quiesce_calls == 0 && g_cb.resume_calls == 1);
  sd_bus_unref(bus);
}

static void test_detection_threshold(void) {
  cb_reset();
  korsak_config cfg = config();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  for (int i = 0; i < 2; i++) {
    simulate_suspend_usec(i ? 100000 : 20000);
    preempt_sample = 1;
    TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 0), KORSAK_OK);
    TEST_ASSERT(preempt_sample >= 7);
    preempt_sample = 0;
    TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
    TEST_ASSERT(g_cb.last_result ==
                (i ? KORSAK_SANITIZE_FAILED : KORSAK_SANITIZE_OK));
  }
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

/* Preemption in every attempt must not hide a sleep, neither in the baseline
 * nor in the sample after the wipe. */
static void test_preempted_samples_stay_conservative(void) {
  cb_reset();
  korsak_config cfg = config();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  for (int i = 0; i < 2; i++) {
    TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 0), KORSAK_OK);
    slow_reads = i == 0;
    TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
    TEST_ASSERT_EQ_U32(slow_reads, i == 0 ? 13u : 0u);
    slow_reads = i == 1;
    simulate_suspend_usec(100000);
    TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 0), KORSAK_OK);
    TEST_ASSERT_EQ_U32(slow_reads, i == 1 ? 13u : 0u);
    slow_reads = 0;
    TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
    TEST_ASSERT_EQ_U32(g_cb.last_result, KORSAK_SANITIZE_FAILED);
  }
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  atomic_store(&awake_shift_usec, 0);
}

int main(void) {
  TEST_ASSERT(pthread_mutex_init(&g_cb.mu, NULL) == 0);
  test_cond_init_monotonic(&g_cb.cv);
  test_run("startup_snapshot", test_startup_snapshot);
  test_run("detection_threshold", test_detection_threshold);
  test_run("preempted_samples_stay_conservative",
           test_preempted_samples_stay_conservative);
  test_run("unknown_sleep_state", test_unknown_sleep_state);
  test_run("suspend_while_prepare_queued", test_suspend_while_prepare_queued);
  test_run("unobserved_suspend_reported_lazily",
           test_unobserved_suspend_reported_lazily);
  test_run("failed_baseline_is_not_ok", test_failed_baseline_is_not_ok);
  test_run("preparing_at_start_starts_closed",
           test_preparing_at_start_starts_closed);
  test_run("transient_wake_failure", test_transient_wake_failure);
  test_run("owner_lost_at_wake", test_owner_lost_at_wake);
  test_run("denied_inhibitor_zero_budget",
           test_denied_inhibitor_zero_budget); /* last */
  return 0;
}
