/*
 * Verify capability reports and recovery after a mid-cycle bus disconnect.
 */
#include "dbus_test_util.h"
#include "../src/internal.h"
#include "test_util.h"

#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <sys/wait.h>
#include <unistd.h>

static bool stale_owner;
static bool checking_reconnect;
static atomic_bool queue_cycle;

int __real_sd_bus_add_match_async(sd_bus*, sd_bus_slot**, const char*,
                                  sd_bus_message_handler_t,
                                  sd_bus_message_handler_t, void*);
__attribute__((used)) int __wrap_sd_bus_add_match_async(
    sd_bus* bus, sd_bus_slot** slot, const char* match,
    sd_bus_message_handler_t callback, sd_bus_message_handler_t installed,
    void* user) {
  if (stale_owner && strstr(match, "NameOwnerChanged")) {
    /* The name appeared during match setup but vanished before the lookup. */
    sd_bus_message* msg = NULL;
    TEST_ASSERT(sd_bus_message_new_signal(bus, &msg, "/org/freedesktop/DBus",
                                          "org.freedesktop.DBus",
                                          "NameOwnerChanged") >= 0);
    TEST_ASSERT(sd_bus_message_set_sender(msg, "org.freedesktop.DBus") >= 0);
    TEST_ASSERT(sd_bus_message_append(msg, "sss", "org.freedesktop.login1", "",
                                      ":1.42") >= 0);
    TEST_ASSERT(sd_bus_message_seal(msg, 1, 0) >= 0);
    TEST_ASSERT(sd_bus_message_rewind(msg, true) >= 0);
    TEST_ASSERT(callback(msg, user, NULL) == 0);
    sd_bus_message_unref(msg);
  }
  return __real_sd_bus_add_match_async(bus, slot, match, callback, installed,
                                       user);
}

static atomic_int inhibit_calls;
static atomic_int inhibit_failures;
static atomic_bool fail_lookup;
static _Atomic uint64_t failed_at;
static atomic_bool fork_in_inhibit;
static atomic_bool fork_now;
static atomic_bool fork_returned;
static _Thread_local bool inhibit_called;

__attribute__((used)) int __wrap_sd_bus_call_method(
    sd_bus* bus, const char* destination, const char* path,
    const char* interface, const char* member, sd_bus_error* error,
    sd_bus_message** reply, const char* types, ...) {
  if (stale_owner && !strcmp(member, "GetNameOwner"))
    return sd_bus_error_set_const(error, SD_BUS_ERROR_NAME_HAS_NO_OWNER,
                                  "Gone");
  if (!strcmp(member, "Inhibit") && atomic_exchange(&queue_cycle, false)) {
    checking_reconnect = true;
    sd_bus* control = dbus_test_open_system();
    TEST_ASSERT(dbus_test_emit_prepare_for_sleep(control, true) == 0);
    TEST_ASSERT(dbus_test_emit_prepare_for_sleep(control, false) == 0);
    sd_bus_unref(control);
  }
  if (!strcmp(member, "Inhibit")) {
    inhibit_called = true;
    atomic_fetch_add(&inhibit_calls, 1);
    if (atomic_load(&inhibit_failures) > 0) {
      atomic_fetch_sub(&inhibit_failures, 1);
      return -ETIMEDOUT;
    }
  }
  if (strcmp(member, "GetNameOwner") == 0 &&
      atomic_exchange(&fail_lookup, false)) {
    atomic_store(&failed_at, test_now_ns());
    return sd_bus_error_set_const(error, SD_BUS_ERROR_TIMEOUT,
                                  "Lookup timed out");
  }
  va_list args;
  va_start(args, types);
  int rc = sd_bus_call_methodv(bus, destination, path, interface, member, error,
                               reply, types, args);
  va_end(args);
  if (!strcmp(member, "Inhibit") && atomic_exchange(&fork_in_inhibit, false)) {
    /* The reply holds an inhibitor fd that a child must not inherit. */
    atomic_store(&fork_now, true);
    test_sleep_ms(100u);
    TEST_ASSERT_MSG(!atomic_load(&fork_returned),
                    "fork returned while the Inhibit reply was open");
  }
  return rc;
}

struct state {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int quiesce_calls;
  int resume_calls;
  int caps_calls;
  korsak_sanitize_result last_res;
  uint32_t last_caps;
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

static void on_caps_change(void* user, uint32_t caps) {
  TEST_ASSERT(!checking_reconnect);
  struct state* s = (struct state*)user;
  pthread_mutex_lock(&s->mu);
  s->caps_calls++;
  s->last_caps = caps;
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);
}

static void wait_for_caps(struct state* s, int calls, uint32_t caps) {
  pthread_mutex_lock(&s->mu);
  struct timespec dl = test_deadline_monotonic(12000u);
  while (s->caps_calls < calls) {
    TEST_ASSERT(pthread_cond_timedwait(&s->cv, &s->mu, &dl) == 0);
  }
  TEST_ASSERT(s->caps_calls == calls);
  TEST_ASSERT_EQ_U32(s->last_caps, caps);
  pthread_mutex_unlock(&s->mu);
}

static void test_bus_disconnect_mid_cycle(void) {
  const char* dbus_pid_env = getenv("KORSAK_TEST_DBUS_PID");
  TEST_ASSERT_MSG(
      dbus_pid_env != NULL && dbus_pid_env[0] != '\0',
      "KORSAK_TEST_DBUS_PID not set; run via scripts/run_with_mock_logind.sh");
  pid_t dbus_pid = (pid_t)strtol(dbus_pid_env, NULL, 10);
  TEST_ASSERT(dbus_pid > 1);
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
  cfg.on_caps_change = on_caps_change;
  cfg.user = &s;
  cfg.required_caps = KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY;

  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  uint32_t initial_caps = korsak_capabilities();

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

  /* Prevent a graceful shutdown from reporting owner loss first. */
  TEST_ASSERT(kill(dbus_pid, SIGKILL) == 0);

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
  wait_for_caps(&s, 1, initial_caps & ~cfg.required_caps);

  sd_bus_unref(bus);
  atomic_store(&queue_cycle, true);
  atomic_store(&fail_lookup, true);
  TEST_ASSERT(kill(harness_pid, SIGUSR2) == 0);
  wait_for_caps(&s, 2, initial_caps);
  TEST_ASSERT(test_now_ns() - atomic_load(&failed_at) >= 1900000000ULL);
  TEST_ASSERT(!atomic_load(&fail_lookup));

  pthread_mutex_lock(&s.mu);
  dl = test_deadline_monotonic(5000u);
  while (s.resume_calls < 2) {
    TEST_ASSERT(pthread_cond_timedwait(&s.cv, &s.mu, &dl) == 0);
  }
  TEST_ASSERT(s.quiesce_calls == 2);
  TEST_ASSERT(s.resume_calls == 2);
  TEST_ASSERT_EQ_U32((uint32_t)s.last_res, (uint32_t)KORSAK_SANITIZE_OK);
  pthread_mutex_unlock(&s.mu);
  TEST_ASSERT_EQ_U32((uint32_t)korsak_last_sanitize(),
                     (uint32_t)KORSAK_SANITIZE_OK);

  TEST_ASSERT_EQ_U32(korsak_capabilities(), initial_caps);
  bus = dbus_test_open_system();
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 5000u));
  TEST_ASSERT_STATUS(korsak_free(buf), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(s.caps_calls == 2);

  sd_bus_unref(bus);
  TEST_ASSERT(pthread_cond_destroy(&s.cv) == 0);
  TEST_ASSERT(pthread_mutex_destroy(&s.mu) == 0);
}

static atomic_bool lose_owner;

int __real_sd_bus_get_property_trivial(sd_bus*, const char*, const char*,
                                       const char*, const char*, sd_bus_error*,
                                       char, void*);
__attribute__((used)) int __wrap_sd_bus_get_property_trivial(
    sd_bus* bus, const char* destination, const char* path,
    const char* interface, const char* member, sd_bus_error* error, char type,
    void* value) {
  TEST_ASSERT(!stale_owner);
  if (checking_reconnect && !strcmp(member, "PreparingForSleep")) {
    /* The new inhibitor is visible before the final state check. */
    TEST_ASSERT(korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY);
    korsak_power_report();
    checking_reconnect = false;
  }
  int rc = __real_sd_bus_get_property_trivial(bus, destination, path, interface,
                                              member, error, type, value);
  if (inhibit_called && !strcmp(member, "PreparingForSleep") &&
      atomic_exchange(&lose_owner, false)) {
    /* logind exits after this reply. The signal reaches Korsak's queue during
     * another call. */
    const char* mock = getenv("KORSAK_TEST_MOCK_PID");
    TEST_ASSERT(mock && atoi(mock) > 1 && kill(atoi(mock), SIGTERM) == 0);
    sd_bus* control = dbus_test_open_system();
    TEST_ASSERT(dbus_test_wait_name_owner(control, "org.freedesktop.login1",
                                          false, 5000));
    sd_bus_unref(control);
    TEST_ASSERT(sd_bus_call_method(
                    bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                    "org.freedesktop.DBus", "GetId", NULL, NULL, NULL) >= 0);
  }
  return rc;
}

static void test_vanished_owner(void) {
  stale_owner = true;
  korsak_config cfg = {.on_quiesce = on_quiesce, .on_resume = on_resume};
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT(!(korsak_capabilities() & KORSAK_CAP_POWER_EVENTS));
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  stale_owner = false;
}

/* A failed Inhibit on a live bus is retried with backoff, but never while a
 * sleep is being prepared: the matching wake rearms it. */
static void test_inhibitor_retry(void) {
  sd_bus* bus = dbus_test_open_system();
  struct state s = {0};
  TEST_ASSERT(pthread_mutex_init(&s.mu, NULL) == 0);
  test_cond_init_monotonic(&s.cv);
  korsak_config cfg = {.on_quiesce = on_quiesce,
                       .on_resume = on_resume,
                       .on_caps_change = on_caps_change,
                       .user = &s};

  atomic_store(&inhibit_calls, 0);
  atomic_store(&inhibit_failures, 2);
  uint64_t start = test_now_ns();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  uint32_t caps = korsak_capabilities();
  TEST_ASSERT((caps & KORSAK_CAP_POWER_EVENTS) != 0);
  TEST_ASSERT((caps & KORSAK_CAP_SUSPEND_DELAY) == 0);
  wait_for_caps(&s, 1, caps | KORSAK_CAP_SUSPEND_DELAY);
  /* The second and third attempts wait 1 s and 2 s. */
  TEST_ASSERT(test_now_ns() - start >= 2900000000ULL);
  TEST_ASSERT(atomic_load(&inhibit_calls) == 3);
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 5000u));

  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, true) == 0);
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, false, 5000u));
  test_sleep_ms(1500u);
  TEST_ASSERT(atomic_load(&inhibit_calls) == 3);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(bus, false) == 0);
  TEST_ASSERT(dbus_test_wait_inhibitor(bus, true, 5000u));
  TEST_ASSERT(atomic_load(&inhibit_calls) == 4);

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(s.quiesce_calls == 1 && s.resume_calls == 1);
  sd_bus_unref(bus);
  TEST_ASSERT(pthread_cond_destroy(&s.cv) == 0);
  TEST_ASSERT(pthread_mutex_destroy(&s.mu) == 0);
}

static void* fork_worker(void* arg) {
  (void)arg;
  while (!atomic_load(&fork_now)) test_sleep_ms(1u);
  pid_t child = fork();
  TEST_ASSERT(child >= 0);
  if (child == 0) _exit(0);
  atomic_store(&fork_returned, true);
  int status;
  TEST_ASSERT(waitpid(child, &status, 0) == child && status == 0);
  return NULL;
}

static void test_fork_waits_for_inhibit(void) {
  korsak_config cfg = {.on_quiesce = on_quiesce,
                       .on_resume = on_resume,
                       .required_caps = KORSAK_CAP_SUSPEND_DELAY};
  pthread_t forker;
  TEST_ASSERT(pthread_create(&forker, NULL, fork_worker, NULL) == 0);
  atomic_store(&fork_in_inhibit, true);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT(!atomic_load(&fork_in_inhibit));
  TEST_ASSERT(pthread_join(forker, NULL) == 0);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

/* An owner change queued behind the last startup reply invalidates both the
 * sleep state and the inhibitor. */
static void test_owner_lost_during_startup(void) {
  korsak_config cfg = {.on_quiesce = on_quiesce,
                       .on_resume = on_resume,
                       .required_caps = KORSAK_CAP_POWER_EVENTS};
  atomic_store(&lose_owner, true);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_UNSUPPORTED);
  TEST_ASSERT(!atomic_load(&lose_owner));

  const char* harness = getenv("KORSAK_TEST_HARNESS_PID");
  TEST_ASSERT(harness && atoi(harness) > 1 &&
              kill(atoi(harness), SIGUSR1) == 0);
  sd_bus* bus = dbus_test_open_system();
  TEST_ASSERT(
      dbus_test_wait_name_owner(bus, "org.freedesktop.login1", true, 5000));
  /* The replacement starts with a sleep in progress. */
  TEST_ASSERT(dbus_test_set_preparing_for_sleep(bus, false) >= 0);
  sd_bus_unref(bus);
}

int main(void) {
  test_run("vanished_owner", test_vanished_owner);
  test_run("fork_waits_for_inhibit", test_fork_waits_for_inhibit);
  test_run("owner_lost_during_startup", test_owner_lost_during_startup);
  test_run("inhibitor_retry", test_inhibitor_retry);
  test_run("bus_disconnect_mid_cycle", test_bus_disconnect_mid_cycle);
  return 0;
}
