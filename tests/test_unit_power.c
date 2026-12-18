#include "../src/internal.h"
#include "test_util.h"

#include <pthread.h>
#include <stdatomic.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned reports, calls;
static uint32_t budget;
static pthread_barrier_t entered, release;
static atomic_bool done;
static bool pause_report;

static korsak_sanitize_result last_resume;

static bool refuse(void* user, uint32_t ms) {
  (void)user;
  calls++;
  budget = ms;
  return false;
}
static void resumed(void* user, korsak_sanitize_result result) {
  (void)user;
  last_resume = result;
}
static bool accept_retry(void* user, uint32_t ms) {
  (void)ms;
  unsigned* attempts = user;
  return ++*attempts > 1;
}

static void test_uncertain_retry(void) {
  unsigned attempts = 0;
  korsak_config cfg = {
      .on_quiesce = accept_retry, .on_resume = resumed, .user = &attempts};
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  korsak_power_prepare(0, 0, true);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 0), KORSAK_OK);
  TEST_ASSERT(korsak_power_resume());
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
  TEST_ASSERT(last_resume == KORSAK_SANITIZE_UNKNOWN);
  korsak_power_prepare(0, 0, false);
  TEST_ASSERT(korsak_power_resume());
  TEST_ASSERT(last_resume == KORSAK_SANITIZE_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void changed(void* user, uint32_t caps) {
  (void)user;
  TEST_ASSERT(caps == korsak_capabilities());
  reports++;
  if (pause_report) {
    pthread_barrier_wait(&entered);
    pthread_barrier_wait(&release);
    TEST_ASSERT(!atomic_load(&done));
    TEST_ASSERT_STATUS(korsak_init(NULL), KORSAK_ERR_STATE);
    TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_ERR_STATE);
    void* ptr;
    TEST_ASSERT_STATUS(korsak_alloc(8, &ptr), KORSAK_OK);
    TEST_ASSERT_STATUS(korsak_free(ptr), KORSAK_OK);
  }
}
static void* report(void* arg) {
  (void)arg;
  korsak_power_report();
  return NULL;
}
static void* stop(void* arg) {
  (void)arg;
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  atomic_store(&done, true);
  return NULL;
}
static void test_reports(void) {
  korsak_config cfg = {
      .on_quiesce = refuse, .on_resume = resumed, .on_caps_change = changed};
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  korsak_power_report();
  TEST_ASSERT(!reports);
  korsak_power_set_events(true);
  korsak_power_report();
  TEST_ASSERT(reports == 1);
  korsak_power_prepare(1000000, test_now_ns() / 1000 - 250000, false);
  TEST_ASSERT(budget <= 700 && budget >= 500);
  korsak_power_prepare(0, 0, false);
  TEST_ASSERT(calls == 1);
  TEST_ASSERT(korsak_power_resume());
  korsak_power_prepare(100000, test_now_ns() / 1000 - 100000, false);
  TEST_ASSERT(!budget);
  TEST_ASSERT(korsak_power_resume());
  korsak_power_prepare(UINT64_MAX, test_now_ns() / 1000, false);
  TEST_ASSERT(budget == UINT32_MAX);
  TEST_ASSERT(korsak_power_resume());
  TEST_ASSERT(reports == 1);
  TEST_ASSERT(!pthread_barrier_init(&entered, NULL, 2));
  TEST_ASSERT(!pthread_barrier_init(&release, NULL, 2));
  pause_report = true;
  korsak_power_set_events(false);
  pthread_t reporter, stopper;
  TEST_ASSERT(!pthread_create(&reporter, NULL, report, NULL));
  pthread_barrier_wait(&entered);
  TEST_ASSERT(!pthread_create(&stopper, NULL, stop, NULL));
  for (;;) {
    void* probe;
    korsak_status rc = korsak_alloc(1, &probe);
    if (rc == KORSAK_ERR_STATE) break;
    TEST_ASSERT(rc == KORSAK_OK);
    (void)korsak_free(probe);
    test_sleep_ms(1);
  }
  pthread_barrier_wait(&release);
  TEST_ASSERT(!pthread_join(reporter, NULL));
  TEST_ASSERT(!pthread_join(stopper, NULL));
  TEST_ASSERT(reports == 2);
  pthread_barrier_destroy(&entered);
  pthread_barrier_destroy(&release);
}

static _Thread_local bool forking;
static void pause_fork(void) {
  if (forking) {
    pthread_barrier_wait(&entered);
    test_sleep_ms(50);
  }
}
static void* do_fork(void* arg) {
  (void)arg;
  forking = true;
  pid_t pid = fork();
  TEST_ASSERT(pid >= 0);
  if (!pid) {
    execl("/bin/true", "true", (char*)NULL);
    _exit(1);
  }
  int status;
  TEST_ASSERT(waitpid(pid, &status, 0) == pid && !status);
  return NULL;
}
static void test_fork_lifecycle(void) {
  TEST_ASSERT(!pthread_atfork(pause_fork, NULL, NULL));
  korsak_config cfg = {.on_quiesce = refuse, .on_resume = resumed};
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT(!pthread_barrier_init(&entered, NULL, 2));
  for (unsigned i = 0; i < 2; i++) {
    pthread_t thread;
    TEST_ASSERT(!pthread_create(&thread, NULL, do_fork, NULL));
    pthread_barrier_wait(&entered);
    TEST_ASSERT_STATUS(i ? korsak_init(&cfg) : korsak_shutdown(), KORSAK_OK);
    TEST_ASSERT(!pthread_join(thread, NULL));
  }
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  pthread_t other;
  TEST_ASSERT(!pthread_create(&other, NULL, do_fork, NULL));
  pthread_barrier_wait(&entered);
  pid_t child = fork();
  TEST_ASSERT(child >= 0);
  if (!child) {
    /* An OFF child passes the fork guard and reaches argument validation.
     * Starting a thread here is unsupported under TSan after a threaded fork.
     */
    if (korsak_init(NULL) != KORSAK_ERR_INVALID) _exit(1);
    execl("/bin/true", "true", (char*)NULL);
    _exit(1);
  }
  int status;
  TEST_ASSERT(waitpid(child, &status, 0) == child && !status);
  TEST_ASSERT(!pthread_join(other, NULL));
  pthread_barrier_destroy(&entered);
}
static void test_owner_change(void) {
  const char* name = "org.freedesktop.login1";
  TEST_ASSERT(korsak_owner_changed(":1.2", name, ":1.2", ":1.3"));
  TEST_ASSERT(
      !korsak_owner_changed(":1.2", "org.example.Other", ":1.2", ":1.3"));
  TEST_ASSERT(!korsak_owner_changed(":1.2", name, ":1.1", ":1.3"));
  TEST_ASSERT(!korsak_owner_changed(":1.2", name, ":1.2", ":1.2"));
}
int main(void) {
  test_run("uncertain_retry", test_uncertain_retry);
  test_run("owner_change", test_owner_change);
  test_run("fork_lifecycle", test_fork_lifecycle);
  test_run("power_reports", test_reports);
  return 0;
}
