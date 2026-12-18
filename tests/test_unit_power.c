#include "../src/internal.h"
#include "test_util.h"

#include <pthread.h>
#include <stdatomic.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned calls;
static uint32_t budget;
static pthread_barrier_t entered;

static bool refuse(void* user, uint32_t ms) {
  (void)user;
  calls++;
  budget = ms;
  return false;
}
static void resumed(void* user, korsak_sanitize_result result) {
  (void)user;
  (void)result;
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
int main(void) {
  test_run("fork_lifecycle", test_fork_lifecycle);
  return 0;
}
