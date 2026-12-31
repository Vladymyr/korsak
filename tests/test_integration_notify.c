#include "dbus_test_util.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <sys/stat.h>

static _Atomic(void*) shutdown_block;
static atomic_bool observed_wipe;

int __real_close(int fd);
__attribute__((used)) int __wrap_close(int fd) {
  /* The mock inhibitor is the write end of a pipe. Check before EOF. */
  void* block = atomic_load(&shutdown_block);
  struct stat st;
  if (block && fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode) &&
      (fcntl(fd, F_GETFL) & O_ACCMODE) == O_WRONLY) {
    TEST_ASSERT(test_is_all_zero(block, 16));
    atomic_store(&shutdown_block, NULL);
    atomic_store(&observed_wipe, true);
  }
  return __real_close(fd);
}

enum { LOGIND_DELAY_MS = 5000, EXPECTED_RELEASE_MS = 1000 };

static sd_bus* g_bus;
static _Atomic unsigned g_os_prepares; /* Received, not yet handled. */
static _Atomic unsigned g_os_prepared;
static _Atomic unsigned g_os_resumes;
static _Atomic unsigned g_sleep_seconds;
static _Thread_local bool g_prepare_signal;
static _Thread_local bool g_resume_signal;

/* Observe signal dispatch across the sd-bus boundary, which stays external
 * even in the LTO build. The next iteration follows the core event. */
int __real_sd_bus_message_has_signature(sd_bus_message* msg,
                                        const char* signature);
__attribute__((used)) int __wrap_sd_bus_message_has_signature(
    sd_bus_message* msg, const char* signature) {
  int status = __real_sd_bus_message_has_signature(msg, signature);
  if (status > 0 && strcmp(signature, "b") == 0 &&
      sd_bus_message_is_signal(msg, "org.freedesktop.login1.Manager",
                               "PrepareForSleep") > 0) {
    int preparing;
    TEST_ASSERT(sd_bus_message_read_basic(msg, 'b', &preparing) > 0);
    TEST_ASSERT(sd_bus_message_rewind(msg, true) >= 0);
    if (preparing) {
      g_prepare_signal = true;
      atomic_fetch_add(&g_os_prepares, 1);
    } else {
      g_resume_signal = true;
    }
  }
  return status;
}

int __real_sd_bus_process(sd_bus* bus, sd_bus_message** message);
__attribute__((used)) int __wrap_sd_bus_process(sd_bus* bus,
                                                sd_bus_message** message) {
  if (g_prepare_signal) {
    g_prepare_signal = false;
    atomic_fetch_add(&g_os_prepared, 1);
  }
  if (g_resume_signal) {
    g_resume_signal = false;
    atomic_fetch_add(&g_os_resumes, 1);
  }
  return __real_sd_bus_process(bus, message);
}

/* Armed by the application thread before a SUSPEND. Its next clock read follows
 * the wipe and still holds the core lock. The OS suspend must reach the core
 * before that lock is free. */
static _Thread_local bool g_sleep_in_wipe;
static atomic_bool g_expect_prepare_lock;

/* Armed by a test. The event thread reads PreparingForSleep as true, then waits
 * for an application wipe before it enters the core. */
static atomic_bool g_hold_sleep_state;
static atomic_bool g_app_wiping;
static _Thread_local bool g_sleep_state_read;

/* Armed by a test. The next sleep starts after Korsak takes a new inhibitor
 * and before it reads PreparingForSleep again. */
static atomic_bool g_sleep_after_inhibit;

/* Armed by a test. The next read of PreparingForSleep fails, the wake signal
 * arrives just before its reply, or a new sleep starts just after a reply of
 * false and the read after that fails. */
static atomic_bool g_fail_sleep_state;
static atomic_bool g_wake_in_read;
static atomic_bool g_sleep_after_read;

/* Armed by a test. The read after Korsak takes a new inhibitor fails. */
static atomic_bool g_fail_after_inhibit;

static void wait_flag(atomic_bool* flag, bool value, const char* message) {
  uint64_t deadline = test_now_ns() + 2000000000ULL;
  while (atomic_load(flag) != value) {
    TEST_ASSERT_MSG(test_now_ns() < deadline, "%s", message);
    test_sleep_ms(1);
  }
}

int __real_sd_bus_get_property_trivial(sd_bus* bus, const char* destination,
                                       const char* path, const char* interface,
                                       const char* member, sd_bus_error* error,
                                       char type, void* value);
__attribute__((used)) int __wrap_sd_bus_get_property_trivial(
    sd_bus* bus, const char* destination, const char* path,
    const char* interface, const char* member, sd_bus_error* error, char type,
    void* value) {
  if (strcmp(member, "PreparingForSleep") == 0 &&
      (korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY) &&
      atomic_exchange(&g_sleep_after_inhibit, false)) {
    sd_bus* control = dbus_test_open_system();
    TEST_ASSERT(dbus_test_set_preparing_for_sleep(control, true) >= 0);
    sd_bus_unref(control);
  }
  if (strcmp(member, "PreparingForSleep") == 0) {
    if (atomic_exchange(&g_fail_sleep_state, false)) return -ETIMEDOUT;
    if ((korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY) &&
        atomic_exchange(&g_fail_after_inhibit, false)) {
      return -ETIMEDOUT;
    }
    if (atomic_exchange(&g_wake_in_read, false)) {
      sd_bus* control = dbus_test_open_system();
      TEST_ASSERT(dbus_test_emit_prepare_for_sleep(control, false) == 0);
      sd_bus_unref(control);
    }
  }
  int status = __real_sd_bus_get_property_trivial(
      bus, destination, path, interface, member, error, type, value);
  if (status >= 0 && strcmp(member, "PreparingForSleep") == 0 &&
      !*(int*)value && atomic_exchange(&g_sleep_after_read, false)) {
    sd_bus* control = dbus_test_open_system();
    TEST_ASSERT(dbus_test_emit_prepare_for_sleep(control, true) == 0);
    sd_bus_unref(control);
    atomic_store(&g_fail_sleep_state, true);
  }
  if (status >= 0 && strcmp(member, "PreparingForSleep") == 0 && *(int*)value &&
      atomic_exchange(&g_hold_sleep_state, false)) {
    wait_flag(&g_app_wiping, true, "application did not wipe");
    g_sleep_state_read = true;
  }
  return status;
}

/* Armed during init. Before each lock of the event thread, send an application
 * event. One of these locks follows the priority flag of a startup prepare. */
static atomic_bool g_notify_in_init;
static _Thread_local bool g_test_thread;
static _Thread_local bool g_notifying;

int __real_pthread_mutex_lock(pthread_mutex_t* mutex);
__attribute__((used)) int __wrap_pthread_mutex_lock(pthread_mutex_t* mutex) {
  /* The event thread has read the prepare and is about to enter the core. */
  if (g_prepare_signal || g_sleep_state_read) {
    g_sleep_state_read = false;
    atomic_store(&g_expect_prepare_lock, false);
  }
  if (atomic_load(&g_notify_in_init) && !g_test_thread && !g_notifying) {
    g_notifying = true;
    TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_ERR_STATE);
    g_notifying = false;
  }
  return __real_pthread_mutex_lock(mutex);
}

/* Send every connection a signal that Korsak must skip. */
static void send_unrelated_signals(void) {
  char** names;
  TEST_ASSERT(sd_bus_list_names(g_bus, &names, NULL) >= 0);
  for (char** name = names; *name; ++name) {
    sd_bus_message* msg = NULL;
    if (**name == ':') {
      TEST_ASSERT(sd_bus_message_new_signal(g_bus, &msg, "/test", "org.test",
                                            "Unrelated") >= 0);
      TEST_ASSERT(sd_bus_message_set_destination(msg, *name) >= 0);
      TEST_ASSERT(sd_bus_send(g_bus, msg, NULL) >= 0);
      sd_bus_message_unref(msg);
    }
    free(*name);
  }
  free(names);
}

static void emit_sleep_in_wipe(void) {
  g_sleep_in_wipe = false;
  atomic_store(&g_expect_prepare_lock, true);
  send_unrelated_signals();
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_flag(&g_expect_prepare_lock, false,
            "OS suspend was not read during the application wipe");
}

static _Thread_local bool g_sleep_state_in_wipe;
static void release_sleep_state_in_wipe(void) {
  g_sleep_state_in_wipe = false;
  atomic_store(&g_expect_prepare_lock, true);
  atomic_store(&g_app_wiping, true);
  wait_flag(&g_expect_prepare_lock, false, "event thread did not continue");
}

int __real_clock_gettime(clockid_t clock_id, struct timespec* time);
__attribute__((used)) int __wrap_clock_gettime(clockid_t clock_id,
                                               struct timespec* time) {
  if (g_sleep_in_wipe) emit_sleep_in_wipe();
  if (g_sleep_state_in_wipe) release_sleep_state_in_wipe();
  int status = __real_clock_gettime(clock_id, time);
  if (status == 0 && clock_id == CLOCK_BOOTTIME) {
    time->tv_sec += (time_t)atomic_load(&g_sleep_seconds);
  }
  return status;
}

/* Armed by a test. Cleared when a thread is about to wait for another event in
 * the core. The caller still holds the core lock, which the wait releases
 * atomically. */
static atomic_bool g_expect_core_wait;

int __real_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex);
__attribute__((used)) int __wrap_pthread_cond_wait(pthread_cond_t* cond,
                                                   pthread_mutex_t* mutex) {
  TEST_ASSERT_MSG(!g_notifying, "application event waited during init");
  /* The event thread waits for activation. */
  if (!g_test_thread) atomic_store(&g_notify_in_init, false);
  atomic_store(&g_expect_core_wait, false);
  return __real_pthread_cond_wait(cond, mutex);
}

static void wait_dispatch(_Atomic unsigned* count, unsigned previous) {
  uint64_t deadline = test_now_ns() + 2000000000ULL;
  while (atomic_load(count) == previous) {
    TEST_ASSERT_MSG(test_now_ns() < deadline, "OS event did not reach core");
    test_sleep_ms(1);
  }
}

static void os_suspend(void) {
  unsigned previous = atomic_load(&g_os_prepared);
  uint64_t start = test_now_ns();
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  TEST_ASSERT_MSG(dbus_test_wait_inhibitor(g_bus, false, EXPECTED_RELEASE_MS),
                  "inhibitor was not released within %d ms",
                  EXPECTED_RELEASE_MS);
  uint64_t elapsed = test_now_ns() - start;
  TEST_ASSERT(elapsed < EXPECTED_RELEASE_MS * 1000000ULL);
  printf("logind inhibitor released in %.1f ms (delay %d ms)\n",
         (double)elapsed / 1000000, LOGIND_DELAY_MS);
  wait_dispatch(&g_os_prepared, previous);
  TEST_ASSERT(!(korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY));
}

static void os_resume(void) {
  unsigned previous = atomic_load(&g_os_resumes);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
  wait_dispatch(&g_os_resumes, previous);
  TEST_ASSERT(korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, true, EXPECTED_RELEASE_MS));
}

struct gates {
  pthread_barrier_t entered;
  pthread_barrier_t release;
};

struct callbacks {
  _Atomic bool accept;
  unsigned quiesces;
  unsigned resumes;
  pthread_t quiesce_thread;
  pthread_t resume_thread;
  uint32_t budget;
  korsak_sanitize_result result;
  bool sleep_in_resume;
  struct gates* pause_quiesce;
  struct gates* pause_resume;
};

static void pause_callback(struct gates* gate) {
  if (gate) {
    pthread_barrier_wait(&gate->entered);
    pthread_barrier_wait(&gate->release);
  }
}

static bool on_quiesce(void* user, uint32_t budget) {
  struct callbacks* c = user;
  c->quiesces++;
  c->quiesce_thread = pthread_self();
  c->budget = budget;
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_ERR_STATE);
  pause_callback(c->pause_quiesce);
  return atomic_load(&c->accept);
}

static void on_resume(void* user, korsak_sanitize_result result) {
  struct callbacks* c = user;
  c->resumes++;
  c->resume_thread = pthread_self();
  c->result = result;
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 20), KORSAK_ERR_STATE);
  if (c->sleep_in_resume) {
    c->sleep_in_resume = false;
    atomic_fetch_add(&g_sleep_seconds, 2);
  }
  pause_callback(c->pause_resume);
  void* block;
  TEST_ASSERT_STATUS(korsak_alloc(16, &block), KORSAK_OK);
  if (c->pause_resume) {
    test_fill_pattern(block, 16, 42);
    atomic_store(&shutdown_block, block);
    return;
  }
  TEST_ASSERT_STATUS(korsak_free(block), KORSAK_OK);
}

static void* init_instance(struct callbacks* c) {
  korsak_config config = {
      .on_quiesce = on_quiesce,
      .on_resume = on_resume,
      .user = c,
      .required_caps = KORSAK_CAP_POWER_EVENTS | KORSAK_CAP_SUSPEND_DELAY};
  TEST_ASSERT_STATUS(korsak_init(&config), KORSAK_OK);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, true, EXPECTED_RELEASE_MS));
  void* secret;
  TEST_ASSERT_STATUS(korsak_alloc(128, &secret), KORSAK_OK);
  test_fill_pattern(secret, 128, 42);
  return secret;
}

static void test_overlapping_wake(void) {
  struct callbacks c = {.accept = true};
  (void)init_instance(&c);
  os_suspend();
  unsigned previous = atomic_load(&g_os_resumes);
  TEST_ASSERT(dbus_test_emit_sleep_signal(g_bus, false) == 0);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_dispatch(&g_os_resumes, previous);
  TEST_ASSERT(c.resumes == 0);
  void* block;
  TEST_ASSERT_STATUS(korsak_alloc(16, &block), KORSAK_ERR_SUSPENDING);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, EXPECTED_RELEASE_MS));
  os_resume();
  TEST_ASSERT(c.quiesces == 1 && c.resumes == 1);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

/* The wake cannot end the OS hold, so the refused secrets must not stay in
 * memory for the next sleep. */
static void test_overlapping_wake_retries_refusal(void) {
  struct callbacks c = {0};
  void* secret = init_instance(&c);
  os_suspend();
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_FAILED);
  TEST_ASSERT(c.quiesces == 1 && test_check_pattern(secret, 128, 42));
  /* logind can cancel a sleep without a wake signal, so another prepare can be
   * a new sleep. */
  unsigned previous = atomic_load(&g_os_prepared);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_dispatch(&g_os_prepared, previous);
  TEST_ASSERT(c.quiesces == 2 && c.budget == 0);
  TEST_ASSERT(test_check_pattern(secret, 128, 42));

  atomic_store(&c.accept, true);
  previous = atomic_load(&g_os_resumes);
  TEST_ASSERT(dbus_test_emit_sleep_signal(g_bus, false) == 0);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_dispatch(&g_os_resumes, previous);
  TEST_ASSERT(test_is_all_zero(secret, 128));
  TEST_ASSERT(c.quiesces == 3 && c.budget == 0 && c.resumes == 0);
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_UNKNOWN);
  os_resume();
  TEST_ASSERT(c.quiesces == 3 && c.resumes == 1);
  TEST_ASSERT_EQ_U32(c.result, KORSAK_SANITIZE_UNKNOWN);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

/* logind waits for an inhibitor it granted before the sleep started, so the
 * retry after a refusal gets the usual budget. */
static void test_sleep_after_new_inhibitor(void) {
  struct callbacks c = {0};
  void* secret = init_instance(&c);
  os_suspend();
  TEST_ASSERT(c.quiesces == 1 && test_check_pattern(secret, 128, 42));

  atomic_store(&c.accept, true);
  atomic_store(&g_sleep_after_inhibit, true);
  unsigned previous = atomic_load(&g_os_resumes);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, false) == 0);
  wait_dispatch(&g_os_resumes, previous);
  TEST_ASSERT(!atomic_load(&g_sleep_after_inhibit));
  TEST_ASSERT(c.quiesces == 2 && c.resumes == 0);
  TEST_ASSERT_MSG(c.budget > 1000 && c.budget <= LOGIND_DELAY_MS - 50,
                  "budget %u ms", c.budget);
  TEST_ASSERT(test_is_all_zero(secret, 128));
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, EXPECTED_RELEASE_MS));

  os_resume();
  TEST_ASSERT(c.quiesces == 2 && c.resumes == 1);
  TEST_ASSERT_EQ_U32(c.result, KORSAK_SANITIZE_UNKNOWN);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void expect_closed(void) {
  void* denied;
  TEST_ASSERT_STATUS(korsak_alloc(16, &denied), KORSAK_ERR_SUSPENDING);
}

static void wait_reopened(void) {
  uint64_t deadline = test_now_ns() + 5000000000ULL;
  void* block;
  while (korsak_alloc(16, &block) != KORSAK_OK) {
    TEST_ASSERT_MSG(test_now_ns() < deadline, "access stayed closed");
    test_sleep_ms(5);
  }
  TEST_ASSERT_STATUS(korsak_free(block), KORSAK_OK);
  /* This event waits until on_resume returns. */
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_ERR_STATE);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, true, EXPECTED_RELEASE_MS));
}

/* systemd 257 and later clear PreparingForSleep without a wake signal when they
 * cancel a pending sleep. */
static void cancel_sleep(void) {
  TEST_ASSERT(dbus_test_set_preparing_for_sleep(g_bus, false) >= 0);
}

static void test_cancelled_sleep_reopens(void) {
  struct callbacks c = {0};
  void* secret = init_instance(&c);
  os_suspend();
  test_sleep_ms(1500); /* A pending sleep must keep the hold. */
  expect_closed();
  TEST_ASSERT(c.quiesces == 1);
  cancel_sleep();
  wait_reopened();
  TEST_ASSERT(c.quiesces == 1 && c.resumes == 1);
  TEST_ASSERT_EQ_U32(c.result, KORSAK_SANITIZE_FAILED);

  atomic_store(&c.accept, true);
  os_suspend();
  TEST_ASSERT(c.quiesces == 2 && c.budget > 1000);
  TEST_ASSERT(test_is_all_zero(secret, 128));
  /* A failed read says nothing about the sleep. */
  atomic_store(&g_fail_sleep_state, true);
  cancel_sleep();
  while (atomic_load(&g_fail_sleep_state)) test_sleep_ms(5);
  test_sleep_ms(100);
  expect_closed();
  wait_reopened();
  TEST_ASSERT(c.quiesces == 2 && c.resumes == 2);
  TEST_ASSERT_EQ_U32(c.result, KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void test_sleep_cancelled_after_init(void) {
  struct callbacks c = {.accept = true};
  korsak_config config = {
      .on_quiesce = on_quiesce, .on_resume = on_resume, .user = &c};
  TEST_ASSERT(dbus_test_set_preparing_for_sleep(g_bus, true) >= 0);
  TEST_ASSERT_STATUS(korsak_init(&config), KORSAK_OK);
  expect_closed();
  atomic_store(&g_fail_after_inhibit, true);
  cancel_sleep();
  while (atomic_load(&g_fail_after_inhibit)) test_sleep_ms(5);
  test_sleep_ms(100);
  expect_closed();
  wait_reopened(); /* The failed check is repeated. */
  TEST_ASSERT(c.quiesces == 0 && c.resumes == 1);
  TEST_ASSERT_EQ_U32(c.result, KORSAK_SANITIZE_UNKNOWN);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

/* A failed check must not end the hold when the next sleep has begun. */
static void test_new_sleep_after_cancelled_one(void) {
  struct callbacks c = {.accept = true};
  (void)init_instance(&c);
  os_suspend();
  unsigned previous = atomic_load(&g_os_prepared);
  atomic_store(&g_sleep_after_read, true);
  cancel_sleep();
  wait_dispatch(&g_os_prepared, previous);
  TEST_ASSERT(!atomic_load(&g_fail_sleep_state));
  expect_closed();
  TEST_ASSERT(c.quiesces == 1 && c.resumes == 0);
  os_resume();
  TEST_ASSERT(c.quiesces == 1 && c.resumes == 1);
  TEST_ASSERT_EQ_U32(c.result, KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

/* A wake signal that precedes the reply must not count as a second wake. */
static void test_wake_during_sleep_state_read(void) {
  struct callbacks c = {.accept = true};
  (void)init_instance(&c);
  os_suspend();
  unsigned previous = atomic_load(&g_os_resumes);
  atomic_store(&g_wake_in_read, true);
  wait_dispatch(&g_os_resumes, previous);
  TEST_ASSERT(!atomic_load(&g_wake_in_read));
  TEST_ASSERT(c.quiesces == 1 && c.resumes == 1);
  TEST_ASSERT_EQ_U32(c.result, KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void test_late_wake_zero_budget(void) {
  struct callbacks c = {.accept = true};
  (void)init_instance(&c);
  TEST_ASSERT(dbus_test_set_preparing_for_sleep(g_bus, true) >= 0);
  unsigned previous = atomic_load(&g_os_resumes);
  TEST_ASSERT(dbus_test_emit_sleep_signal(g_bus, false) == 0);
  wait_dispatch(&g_os_resumes, previous);
  TEST_ASSERT(c.resumes == 0 && c.quiesces == 1 && c.budget == 0);
  os_resume();
  TEST_ASSERT(c.resumes == 1 && c.result == KORSAK_SANITIZE_UNKNOWN);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void test_shared_app_first(void) {
  struct callbacks c = {.accept = true, .sleep_in_resume = true};
  void* secret = init_instance(&c);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_ERR_STATE);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 345), KORSAK_OK);
  TEST_ASSERT(c.quiesces == 1 && c.budget == 345 && c.resumes == 0);
  TEST_ASSERT(pthread_equal(c.quiesce_thread, pthread_self()));
  TEST_ASSERT(test_is_all_zero(secret, 128));
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 345),
                     KORSAK_ERR_STATE);
  TEST_ASSERT(korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY);

  /* A sleep between the app wipe and the OS prepare cannot expose zeroes. */
  atomic_fetch_add(&g_sleep_seconds, 2);
  os_suspend();
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_OK);
  os_resume();
  os_resume(); /* Even an unmatched OS resume cannot release the app hold. */
  TEST_ASSERT(c.quiesces == 1 && c.resumes == 0);
  void* out;
  TEST_ASSERT_STATUS(korsak_alloc(16, &out), KORSAK_ERR_SUSPENDING);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
  TEST_ASSERT(c.resumes == 1 && c.result == KORSAK_SANITIZE_OK);
  TEST_ASSERT(pthread_equal(c.resume_thread, pthread_self()));

  /* The next sleep was inside on_resume, so it belongs to the new baseline. */
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 0), KORSAK_OK);
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_FAILED);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
  TEST_ASSERT(c.quiesces == 2 && c.resumes == 2 &&
              c.result == KORSAK_SANITIZE_FAILED);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 0), KORSAK_OK);
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
  TEST_ASSERT(c.quiesces == 3 && c.resumes == 3 &&
              c.result == KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void test_shared_os_first(void) {
  struct callbacks c = {.accept = true};
  void* secret = init_instance(&c);
  os_suspend();
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_OK);
  TEST_ASSERT(test_is_all_zero(secret, 128));
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 0), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
  TEST_ASSERT(c.quiesces == 1 && c.resumes == 0);
  void* out;
  TEST_ASSERT_STATUS(korsak_alloc(16, &out), KORSAK_ERR_SUSPENDING);
  os_resume();
  TEST_ASSERT(c.quiesces == 1 && c.resumes == 1 &&
              c.result == KORSAK_SANITIZE_OK);
  TEST_ASSERT(pthread_equal(c.quiesce_thread, c.resume_thread));
  TEST_ASSERT(!pthread_equal(c.resume_thread, pthread_self()));
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void test_app_retries_os_refusal(void) {
  struct callbacks c = {0};
  void* secret = init_instance(&c);
  os_suspend();
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_FAILED);
  TEST_ASSERT(test_check_pattern(secret, 128, 42));
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 400),
                     KORSAK_ERR_QUIESCE_REFUSED);
  TEST_ASSERT(c.quiesces == 2 && c.budget == 400 && c.resumes == 0);
  void* denied;
  TEST_ASSERT_STATUS(korsak_alloc(16, &denied), KORSAK_ERR_SUSPENDING);
  TEST_ASSERT(test_check_pattern(secret, 128, 42));
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_ERR_STATE);

  atomic_store(&c.accept, true);
  atomic_fetch_add(&g_sleep_seconds,
                   2); /* The secret was still present during sleep. */
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 500), KORSAK_OK);
  TEST_ASSERT(c.quiesces == 3 && c.budget == 500 && c.resumes == 0);
  TEST_ASSERT(test_is_all_zero(secret, 128));
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_FAILED);
  os_resume();
  TEST_ASSERT(c.resumes == 0);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
  TEST_ASSERT(c.resumes == 1 && c.result == KORSAK_SANITIZE_FAILED);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

struct notify_request {
  korsak_event event;
  korsak_status expected;
};

static void* notify_worker(void* arg) {
  const struct notify_request* request = arg;
  TEST_ASSERT_STATUS(korsak_notify(request->event, 75), request->expected);
  return NULL;
}

static void test_os_prepare_during_app_callback(void) {
  struct gates gate;
  TEST_ASSERT(pthread_barrier_init(&gate.entered, NULL, 2) == 0);
  TEST_ASSERT(pthread_barrier_init(&gate.release, NULL, 2) == 0);
  struct callbacks c = {.accept = true, .pause_quiesce = &gate};
  void* secret = init_instance(&c);
  struct notify_request request = {KORSAK_EVENT_SUSPEND, KORSAK_OK};
  pthread_t app;
  TEST_ASSERT(pthread_create(&app, NULL, notify_worker, &request) == 0);
  pthread_barrier_wait(&gate.entered);
  unsigned previous = atomic_load(&g_os_prepares);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_dispatch(&g_os_prepares, previous);
  TEST_ASSERT(korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, true, EXPECTED_RELEASE_MS));
  pthread_barrier_wait(&gate.release);
  TEST_ASSERT(pthread_join(app, NULL) == 0);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, EXPECTED_RELEASE_MS));
  TEST_ASSERT(c.quiesces == 1 && c.budget == 75 && c.resumes == 0);
  TEST_ASSERT(test_is_all_zero(secret, 128));
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
  os_resume();
  TEST_ASSERT(c.resumes == 1 && c.result == KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(pthread_barrier_destroy(&gate.entered) == 0);
  TEST_ASSERT(pthread_barrier_destroy(&gate.release) == 0);
}

static void* one_shot_worker(void* arg) {
  (void)arg;
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 75), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
  return NULL;
}

/* An application RESUME must not overtake an OS suspend that already waits.
 * Otherwise on_resume could rebuild secrets just before sleep. The order of the
 * two threads after quiesce is a race, so repeat it. */
static void test_waiting_os_suspend_goes_first(void) {
  enum { ROUNDS = 20 };
  struct gates gate;
  TEST_ASSERT(pthread_barrier_init(&gate.entered, NULL, 2) == 0);
  TEST_ASSERT(pthread_barrier_init(&gate.release, NULL, 2) == 0);
  struct callbacks c = {.accept = true, .pause_quiesce = &gate};
  void* secret = init_instance(&c);
  for (unsigned round = 1; round <= ROUNDS; ++round) {
    test_fill_pattern(secret, 128, 42);
    pthread_t app;
    TEST_ASSERT(pthread_create(&app, NULL, one_shot_worker, NULL) == 0);
    pthread_barrier_wait(&gate.entered);
    /* The application thread is in its callback, so only the event thread can
     * wait in the core. */
    atomic_store(&g_expect_core_wait, true);
    TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
    uint64_t deadline = test_now_ns() + 2000000000ULL;
    while (atomic_load(&g_expect_core_wait)) {
      TEST_ASSERT_MSG(test_now_ns() < deadline, "OS suspend did not wait");
      test_sleep_ms(1);
    }
    pthread_barrier_wait(&gate.release);
    TEST_ASSERT(pthread_join(app, NULL) == 0);
    TEST_ASSERT_MSG(c.resumes == round - 1,
                    "round %u: on_resume ran before the OS suspend", round);
    TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, EXPECTED_RELEASE_MS));
    TEST_ASSERT(c.quiesces == round && c.resumes == round - 1);
    TEST_ASSERT(test_is_all_zero(secret, 128));
    void* denied;
    TEST_ASSERT_STATUS(korsak_alloc(16, &denied), KORSAK_ERR_SUSPENDING);
    os_resume();
    TEST_ASSERT(c.resumes == round && c.result == KORSAK_SANITIZE_OK);
  }
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(pthread_barrier_destroy(&gate.entered) == 0);
  TEST_ASSERT(pthread_barrier_destroy(&gate.release) == 0);
}

/* The same rule applies when the OS suspend arrives during the application's
 * wipe and waits for the core lock instead of the event. */
static void test_os_suspend_during_wipe_goes_first(void) {
  enum { ROUNDS = 20 };
  struct callbacks c = {.accept = true};
  void* secret = init_instance(&c);
  /* After a full cycle, the event thread has finished its startup. */
  os_suspend();
  os_resume();
  c.quiesces = c.resumes = 0;
  for (unsigned round = 1; round <= ROUNDS; ++round) {
    test_fill_pattern(secret, 128, 42);
    unsigned previous = atomic_load(&g_os_prepared);
    g_sleep_in_wipe = true;
    TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 100), KORSAK_OK);
    TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
    wait_dispatch(&g_os_prepared, previous);
    TEST_ASSERT_MSG(c.resumes == round - 1,
                    "round %u: on_resume ran before the OS suspend", round);
    TEST_ASSERT(c.quiesces == round && test_is_all_zero(secret, 128));
    TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, EXPECTED_RELEASE_MS));
    os_resume();
    TEST_ASSERT(c.resumes == round && c.result == KORSAK_SANITIZE_OK);
  }
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

/* The same rule applies when the event thread learns of the sleep from logind's
 * property instead of the signal. */
static void test_sleep_state_during_wipe_goes_first(void) {
  enum { ROUNDS = 20 };
  struct callbacks c = {.accept = true};
  void* secret = init_instance(&c);
  for (unsigned round = 1; round <= ROUNDS; ++round) {
    test_fill_pattern(secret, 128, 42);
    TEST_ASSERT(dbus_test_set_preparing_for_sleep(g_bus, true) >= 0);
    atomic_store(&g_app_wiping, false);
    atomic_store(&g_hold_sleep_state, true);
    unsigned previous = atomic_load(&g_os_resumes);
    TEST_ASSERT(dbus_test_emit_sleep_signal(g_bus, false) == 0);
    wait_flag(&g_hold_sleep_state, false, "sleep state was not read");
    g_sleep_state_in_wipe = true;
    TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 100), KORSAK_OK);
    TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
    wait_dispatch(&g_os_resumes, previous);
    TEST_ASSERT_MSG(c.resumes == round - 1,
                    "round %u: on_resume ran before the OS suspend", round);
    TEST_ASSERT(c.quiesces == round && test_is_all_zero(secret, 128));
    os_resume();
    TEST_ASSERT(c.resumes == round && c.result == KORSAK_SANITIZE_UNKNOWN);
  }
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

/* A failed init does not drain waiters, so an event that waited could reach the
 * next instance. */
static void test_notify_never_waits_in_init(void) {
  struct callbacks c = {.accept = true};
  korsak_config config = {.on_quiesce = on_quiesce,
                          .on_resume = on_resume,
                          .user = &c,
                          .required_caps = KORSAK_CAP_POWER_EVENTS};
  TEST_ASSERT(dbus_test_set_preparing_for_sleep(g_bus, true) >= 0);
  atomic_store(&g_notify_in_init, true);
  TEST_ASSERT_STATUS(korsak_init(&config), KORSAK_OK);
  TEST_ASSERT(!atomic_load(&g_notify_in_init));
  TEST_ASSERT_EQ_U32(korsak_last_sanitize(), KORSAK_SANITIZE_UNKNOWN);
  os_resume();
  TEST_ASSERT(c.quiesces == 0 && c.resumes == 1);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void* shutdown_worker(void* arg) {
  _Atomic bool* finished = arg;
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  atomic_store(finished, true);
  return NULL;
}

static void wait_for_shutdown(korsak_status before_stop) {
  uint64_t deadline = test_now_ns() + 2000000000ULL;
  for (;;) {
    void* block;
    korsak_status status = korsak_alloc(16, &block);
    if (status == KORSAK_ERR_STATE) {
      return;
    }
    TEST_ASSERT(status == before_stop && test_now_ns() < deadline);
    if (status == KORSAK_OK) {
      /* Shutdown might close admission before this free. It owns the block. */
      status = korsak_free(block);
      TEST_ASSERT(status == KORSAK_OK || status == KORSAK_ERR_STATE);
    }
    test_sleep_ms(1);
  }
}

static void test_shutdown_during_app_quiesce(void) {
  struct gates gate;
  TEST_ASSERT(pthread_barrier_init(&gate.entered, NULL, 2) == 0);
  TEST_ASSERT(pthread_barrier_init(&gate.release, NULL, 2) == 0);
  struct callbacks c = {.accept = true, .pause_quiesce = &gate};
  (void)init_instance(&c);

  pthread_t app, stop;
  struct notify_request request = {KORSAK_EVENT_SUSPEND, KORSAK_ERR_STATE};
  TEST_ASSERT(pthread_create(&app, NULL, notify_worker, &request) == 0);
  pthread_barrier_wait(&gate.entered);
  unsigned previous = atomic_load(&g_os_prepares);
  TEST_ASSERT(dbus_test_emit_prepare_for_sleep(g_bus, true) == 0);
  wait_dispatch(&g_os_prepares, previous);
  _Atomic bool finished = false;
  TEST_ASSERT(pthread_create(&stop, NULL, shutdown_worker, &finished) == 0);
  wait_for_shutdown(KORSAK_ERR_SUSPENDING);
  TEST_ASSERT(!atomic_load(&finished));
  TEST_ASSERT(korsak_capabilities() & KORSAK_CAP_SUSPEND_DELAY);
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, true, EXPECTED_RELEASE_MS));
  pthread_barrier_wait(&gate.release);
  TEST_ASSERT(pthread_join(app, NULL) == 0 && pthread_join(stop, NULL) == 0);
  TEST_ASSERT(c.quiesces == 1 && c.resumes == 0 && atomic_load(&finished));
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, EXPECTED_RELEASE_MS));
  TEST_ASSERT(dbus_test_set_preparing_for_sleep(g_bus, false) >= 0);
  TEST_ASSERT(pthread_barrier_destroy(&gate.entered) == 0);
  TEST_ASSERT(pthread_barrier_destroy(&gate.release) == 0);
}

static void test_shutdown_during_app_resume(void) {
  struct gates gate;
  TEST_ASSERT(pthread_barrier_init(&gate.entered, NULL, 2) == 0);
  TEST_ASSERT(pthread_barrier_init(&gate.release, NULL, 2) == 0);
  struct callbacks c = {.accept = true, .pause_resume = &gate};
  (void)init_instance(&c);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 0), KORSAK_OK);

  pthread_t app, stop;
  struct notify_request request = {KORSAK_EVENT_RESUME, KORSAK_OK};
  TEST_ASSERT(pthread_create(&app, NULL, notify_worker, &request) == 0);
  pthread_barrier_wait(&gate.entered);
  _Atomic bool finished = false;
  TEST_ASSERT(pthread_create(&stop, NULL, shutdown_worker, &finished) == 0);
  wait_for_shutdown(KORSAK_OK);
  TEST_ASSERT(!atomic_load(&finished));
  pthread_barrier_wait(&gate.release);
  TEST_ASSERT(pthread_join(app, NULL) == 0 && pthread_join(stop, NULL) == 0);
  TEST_ASSERT(c.quiesces == 1 && c.resumes == 1 && atomic_load(&finished));
  TEST_ASSERT(atomic_load(&observed_wipe));
  TEST_ASSERT(dbus_test_wait_inhibitor(g_bus, false, EXPECTED_RELEASE_MS));
  TEST_ASSERT(pthread_barrier_destroy(&gate.entered) == 0);
  TEST_ASSERT(pthread_barrier_destroy(&gate.release) == 0);
}

int main(void) {
  g_test_thread = true;
  g_bus = dbus_test_open_system();
  TEST_ASSERT(dbus_test_set_delay_max_usec(g_bus, LOGIND_DELAY_MS * 1000ULL) ==
              0);
  test_run("overlapping_wake", test_overlapping_wake);
  test_run("overlapping_wake_retries_refusal",
           test_overlapping_wake_retries_refusal);
  test_run("sleep_after_new_inhibitor", test_sleep_after_new_inhibitor);
  test_run("cancelled_sleep_reopens", test_cancelled_sleep_reopens);
  test_run("sleep_cancelled_after_init", test_sleep_cancelled_after_init);
  test_run("new_sleep_after_cancelled_one", test_new_sleep_after_cancelled_one);
  test_run("wake_during_sleep_state_read", test_wake_during_sleep_state_read);
  test_run("late_wake_zero_budget", test_late_wake_zero_budget);
  test_run("shared_app_first", test_shared_app_first);
  test_run("shared_os_first", test_shared_os_first);
  test_run("app_retries_os_refusal", test_app_retries_os_refusal);
  test_run("os_prepare_during_app_callback",
           test_os_prepare_during_app_callback);
  test_run("waiting_os_suspend_goes_first", test_waiting_os_suspend_goes_first);
  test_run("os_suspend_during_wipe_goes_first",
           test_os_suspend_during_wipe_goes_first);
  test_run("sleep_state_during_wipe_goes_first",
           test_sleep_state_during_wipe_goes_first);
  test_run("notify_never_waits_in_init", test_notify_never_waits_in_init);
  test_run("shutdown_during_app_quiesce", test_shutdown_during_app_quiesce);
  test_run("shutdown_during_app_resume", test_shutdown_during_app_resume);
  sd_bus_unref(g_bus);
  return 0;
}
