/* Wipe a 32-byte key on session lock.
 *
 * Workers take `mutex` around each access to the key and use the key only while
 * `key_ready` is set. The quiesce callback clears it and sets `paused`, which
 * keeps rebuild_key() from writing the key again before the sleep.
 *
 * If a worker holds the lock, even for a moment, the callback refuses at once
 * and the key stays in memory. An application that must tolerate contention
 * stops new work and waits for current accesses within budget_ms.
 *
 * main() simulates a session lock with korsak_notify(SUSPEND) and an unlock
 * with korsak_notify(RESUME). The same callbacks run before an OS suspend or
 * hibernation.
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
static bool key_ready;
static bool paused; /* From an accepted quiesce until the matching resume. */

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

/* A worker operation. Returns false if the key is not ready. */
static bool use_key(void) {
  lock();
  bool ready = key_ready;
  if (ready) {
    /* Use the key in place here, before unlock. */
  }
  unlock();
  return ready;
}

/* Write the key, for example after reauthentication. Returns false while a
 * sleep or a session lock is pending. Try again after resume(). */
static bool rebuild_key(void* key) {
  lock();
  bool allowed = !paused;
  if (allowed) {
    memset(key, 0x5a, 32); /* Test data. */
    key_ready = true;
  }
  unlock();
  return allowed;
}

static bool quiesce(void* user, uint32_t budget_ms) {
  (void)user;
  (void)budget_ms;
  if (!try_lock()) return false;
  key_ready = false;
  paused = true;
  unlock();
  return true;
}

static void resume(void* user, korsak_sanitize_result result) {
  (void)user;
  /* This waits for a worker that holds the lock and delays later events. */
  lock();
  paused = false;
  if (result != KORSAK_SANITIZE_OK) {
    /* After a refused quiesce or an unexpected wake, the key can be intact,
     * exposed and in use. Stop the workers. An application also replaces the
     * exposed key. It first checks that no sleep is coming, because this call
     * can precede one. */
    key_ready = false;
  }
  unlock();
  /* Workers stay out until the application calls rebuild_key(). */
}

int main(void) {
  korsak_config config = {.on_quiesce = quiesce, .on_resume = resume};
  korsak_status status = korsak_init(&config);
  if (status != KORSAK_OK) {
    fprintf(stderr, "%s\n", korsak_strerror(status));
    return 1;
  }

  void* key = NULL;
  status = korsak_alloc(32, &key);
  if (status == KORSAK_OK) (void)rebuild_key(key);

  if (status == KORSAK_OK) status = korsak_notify(KORSAK_EVENT_SUSPEND, 1000);
  bool confirmed = false;
  if (status == KORSAK_OK) {
    confirmed = korsak_last_sanitize() == KORSAK_SANITIZE_OK;
    if (!confirmed) fprintf(stderr, "Key may have been exposed\n");
    /* A password entered now must not bring the key back. */
    if (rebuild_key(key)) confirmed = false;
    status = korsak_notify(KORSAK_EVENT_RESUME, 0);
    if (use_key()) confirmed = false; /* Nothing rebuilt the key. */
  }
  if (status != KORSAK_OK) fprintf(stderr, "%s\n", korsak_strerror(status));
  korsak_status shutdown_status = korsak_shutdown();
  if (!confirmed || status != KORSAK_OK || shutdown_status != KORSAK_OK) {
    return 1;
  }
  puts("Session locked with wipe confirmed");
  return 0;
}
