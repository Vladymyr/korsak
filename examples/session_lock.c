/* Wipe a 32-byte key on session lock.
 *
 * Workers take `mutex` around each access to the key. The quiesce callback
 * refuses at once if a worker holds the lock; otherwise it sets `paused`, which
 * keeps workers out until resume. main() then simulates a session lock with
 * korsak_notify(SUSPEND) and an unlock with korsak_notify(RESUME). The same
 * callbacks run before an OS suspend or hibernation.
 *
 * Expected output: "Session locked with wipe confirmed". */
#include <korsak.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static SRWLOCK mutex = SRWLOCK_INIT;
#else
#include <pthread.h>
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
#endif
static bool paused;

static bool try_lock(void) {
#ifdef _WIN32
  return TryAcquireSRWLockExclusive(&mutex) != 0;
#else
  return pthread_mutex_trylock(&mutex) == 0;
#endif
}

static void lock(void) {
#ifdef _WIN32
  AcquireSRWLockExclusive(&mutex);
#else
  pthread_mutex_lock(&mutex);
#endif
}

static void unlock(void) {
#ifdef _WIN32
  ReleaseSRWLockExclusive(&mutex);
#else
  pthread_mutex_unlock(&mutex);
#endif
}

static bool quiesce(void* user, uint32_t budget_ms) {
  (void)user;
  (void)budget_ms;
  if (!try_lock()) return false;
  paused = true;
  unlock();
  return true;
}

static void resume(void* user, korsak_sanitize_result result) {
  (void)user;
  (void)result;
  lock();
  paused = false;
  unlock();
}

int main(void) {
  korsak_config config = {.on_quiesce = quiesce, .on_resume = resume};
  korsak_status status = korsak_init(&config);
  if (status != KORSAK_OK) {
    fprintf(stderr, "%s\n", korsak_strerror(status));
    return 1;
  }

  void* key = NULL;
  lock();
  status = paused ? KORSAK_ERR_SUSPENDING : korsak_alloc(32, &key);
  if (status == KORSAK_OK) memset(key, 0x5a, 32); /* Test data. */
  unlock();

  if (status == KORSAK_OK) status = korsak_notify(KORSAK_EVENT_SUSPEND, 1000);
  bool confirmed = false;
  if (status == KORSAK_OK) {
    confirmed = korsak_last_sanitize() == KORSAK_SANITIZE_OK;
    if (!confirmed) fprintf(stderr, "Key may have been exposed\n");
    status = korsak_notify(KORSAK_EVENT_RESUME, 0);
  }
  if (status != KORSAK_OK) fprintf(stderr, "%s\n", korsak_strerror(status));
  korsak_status shutdown_status = korsak_shutdown();
  if (!confirmed || status != KORSAK_OK || shutdown_status != KORSAK_OK) {
    return 1;
  }
  puts("Session locked with wipe confirmed");
  return 0;
}
