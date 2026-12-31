#include "internal.h"
#include "platform.h"

#include <stdlib.h>

#ifndef _WIN32
#include <sys/mman.h>
#include <unistd.h>
#endif

#define KORSAK_ALL_CAPS                                            \
  (KORSAK_CAP_LOCK | KORSAK_CAP_NODUMP | KORSAK_CAP_POWER_EVENTS | \
   KORSAK_CAP_SUSPEND_DELAY)

enum state { OFF, STARTING, ACTIVE, TRANSITION, STOPPING };
enum callback { NO_CALLBACK, QUIESCE_CALLBACK, ACTIVE_CALLBACK };
enum holder { OS_HOLD = 1u, APP_HOLD = 2u };

/* STARTING and STOPPING reserve the lifecycle under g_mu. Drop the mutex
 * before invoking callbacks or waiting for the backend. */
static korsak_mutex g_mu = KORSAK_MUTEX_INIT;
static korsak_cond g_event_done = KORSAK_COND_INIT;
static KORSAK_THREAD_LOCAL enum callback g_callback;

static enum state g_state;
/* Set with STOPPING, so korsak_power_stopping need not lock g_mu before then. */
static korsak_atomic_u32 g_stopping;
static unsigned g_holders;
static unsigned g_event_waiters;
static bool g_event_busy;
/* An OS prepare waits for g_mu or the current event. Backends deliver their
 * events one at a time, so a flag is enough. */
static korsak_atomic_u32 g_prepare_waiting;
static bool g_wiped;
static uint64_t g_generation;
static korsak_config g_config;
static struct korsak_block* g_blocks;
static struct korsak_block* g_unreleased;
static korsak_atomic_u32 g_caps;
static korsak_sanitize_result g_last_result;
static uint32_t g_memory_caps;
static uint32_t g_power_caps;
static bool g_preparing_at_start;
/* Lower bound of sleep-inclusive time minus awake time, sampled at init
 * and just before on_resume. Growth means the system suspended since.
 * A failed sample invalidates it: neither zero nor an older sample is a safe
 * bound once clock offsets can start negative (Linux time namespaces) or
 * jitter by a tick (Windows GetTickCount64). */
static int64_t g_offset_base;
static bool g_offset_valid;

#ifndef _WIN32
_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "fork flag must be lock-free");

/* Linux lock order: g_inhibit -> g_mu. g_inhibit covers the
 * blocking Inhibit call so fork cannot inherit the reply's transient fd.
 * Neither lock spans a callback or a thread join. */
static korsak_mutex g_inhibit = KORSAK_MUTEX_INIT;
static pthread_cond_t g_ready = PTHREAD_COND_INITIALIZER;
static pthread_once_t g_atfork_once = PTHREAD_ONCE_INIT;
static int g_atfork_error;
static _Atomic bool g_forked;
static int g_inhibitor_fd = -1;
static bool g_thread_ready;
static bool g_power_updating;
static uint32_t g_reported_caps;

static bool forked(void) {
  return atomic_load_explicit(&g_forked, memory_order_relaxed);
}

static void fork_prepare(void) {
  if (!forked()) {
    korsak_mutex_lock(&g_inhibit);
    korsak_mutex_lock(&g_mu);
  }
}

static void fork_parent(void) {
  if (!forked()) {
    korsak_mutex_unlock(&g_mu);
    korsak_mutex_unlock(&g_inhibit);
  }
}

static void fork_child(void) {
  if (forked()) {
    return;
  }
  /* fork_prepare holds g_inhibit and g_mu, so state is stable here. A child
   * forked while Korsak is OFF owns no thread, bus or fd and stays usable. */
  if (g_state == OFF) {
    korsak_mutex_unlock(&g_mu);
    korsak_mutex_unlock(&g_inhibit);
    return;
  }
  if (g_inhibitor_fd >= 0) {
    close(g_inhibitor_fd);
  }
  /* The child inherits private anonymous mappings without their locks.
   * Discard inherited pages without copying them when Linux permits it. */
  for (const struct korsak_block* block = g_blocks; block;
       block = block->next) {
    if (!block->wipe_on_fork &&
        madvise(block->base, block->map_len, MADV_DONTNEED) != 0 &&
        mmap(block->base, block->map_len, PROT_READ | PROT_WRITE,
             MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) {
      volatile unsigned char* bytes = block->base;
      for (size_t i = 0; i < block->map_len; ++i) {
        bytes[i] = 0;
      }
    }
  }
  /* Child entry points check the flag before touching inherited locks. */
  atomic_store_explicit(&g_forked, true, memory_order_relaxed);
}

static void register_atfork(void) {
  g_atfork_error = pthread_atfork(fork_prepare, fork_parent, fork_child);
}

void korsak_power_inhibit_begin(void) {
  /* The reply owns an fd until it is unref'd. Keep fork out of the entire
   * handoff, including the interval before the duplicate is published. */
  korsak_mutex_lock(&g_inhibit);
}

void korsak_power_inhibit_end(void) { korsak_mutex_unlock(&g_inhibit); }

#else
static bool forked(void) { return false; }
#endif

/* Caller holds g_mu. */
static void wipe_registry(void) {
  for (const struct korsak_block* block = g_blocks; block;
       block = block->next) {
    korsak_mem_zero(block);
  }
}

/* Caller holds g_mu. Shutdown's caller has stopped accessing managed memory,
 * so once admitted callbacks finish, every path that can release the OS delay
 * during STOPPING wipes first. The repeat wipe is cheap and leaves no window
 * before shutdown reaches its own. */
static void wipe_if_stopping(void) {
  if (g_state != STOPPING) {
    return;
  }
  while (g_event_busy) {
    korsak_cond_wait(&g_event_done, &g_mu);
  }
  wipe_registry();
}

static void publish_caps(void) {
  uint32_t caps = g_memory_caps | g_power_caps;
  if (g_state == ACTIVE || g_state == TRANSITION) {
    korsak_atomic_store(&g_caps, caps);
  } else if (g_state == STOPPING) {
    /* Teardown may only withdraw capabilities, never advertise one that
     * a backend acquired after shutdown began. */
    korsak_atomic_store(&g_caps, korsak_atomic_load(&g_caps) & caps);
  }
}

#ifndef _WIN32
static void set_inhibitor(int fd) {
  if (g_inhibitor_fd >= 0) {
    close(g_inhibitor_fd);
  }
  g_inhibitor_fd = fd;
  g_power_caps &= ~KORSAK_CAP_SUSPEND_DELAY;
  if (fd >= 0) {
    g_power_caps |= KORSAK_CAP_SUSPEND_DELAY;
  }
}

void korsak_power_set_inhibitor(int fd) {
  korsak_mutex_lock(&g_mu);
  set_inhibitor(fd);
  publish_caps();
  korsak_mutex_unlock(&g_mu);
}

void korsak_power_set_updating(bool updating) {
  korsak_mutex_lock(&g_mu);
  g_power_updating = updating;
  korsak_mutex_unlock(&g_mu);
}

#endif

void korsak_power_set_events(bool available) {
  korsak_mutex_lock(&g_mu);
  if (available) {
    g_power_caps |= KORSAK_CAP_POWER_EVENTS;
  } else {
    g_power_caps &= ~KORSAK_CAP_POWER_EVENTS;
#ifndef _WIN32
    wipe_if_stopping();
    set_inhibitor(-1);
#endif
  }
  publish_caps();
  korsak_mutex_unlock(&g_mu);
}

#ifndef _WIN32
bool korsak_power_ready(void) {
  korsak_mutex_lock(&g_mu);
  g_thread_ready = true;
  pthread_cond_signal(&g_ready);
  while (g_state == STARTING) {
    pthread_cond_wait(&g_ready, &g_mu);
  }
  bool active = g_state == ACTIVE || g_state == TRANSITION;
  korsak_mutex_unlock(&g_mu);
  return active;
}

bool korsak_power_stopping(void) {
  /* An application's wipe can hold g_mu. If the event thread waited for it
   * here with PrepareForSleep unread, that application's RESUME could run
   * before korsak_power_prepare claims priority. */
  if (!korsak_atomic_load(&g_stopping)) return false;
  korsak_mutex_lock(&g_mu);
  /* The event loop closes the inhibitor as it exits. */
  wipe_if_stopping();
  bool stopping = g_state == STOPPING;
  korsak_mutex_unlock(&g_mu);
  return stopping;
}

#endif

/* Bracket the difference between sleep-inclusive and awake time.
 * An upper sample is conservative after a wipe, a lower sample at baseline. */
static bool sample_offset(bool upper, int64_t* offset) {
  for (int attempt = 0; attempt < 4; ++attempt) {
    uint64_t a, b, c;
    if (!korsak_clock_usec(!upper, &a) || !korsak_clock_usec(upper, &b) ||
        !korsak_clock_usec(!upper, &c)) {
      return false;
    }
    if (c - a <= 1000u || attempt == 3) {
      *offset = upper ? (int64_t)b - (int64_t)a : (int64_t)a - (int64_t)b;
      return true;
    }
  }
  return false;
}

/* Caller holds g_mu. */
static bool suspended_since_base(int64_t threshold_usec) {
  int64_t now;
  if (!g_offset_valid || !sample_offset(true, &now)) {
    return true;
  }
  return now - g_offset_base > threshold_usec;
}

/* Caller holds g_mu. */
static void rebase_offset(void) {
  g_offset_valid = sample_offset(false, &g_offset_base);
}

static uint32_t quiesce_budget(uint64_t delay_usec, uint64_t start_mono) {
  const uint64_t margin_usec = 50000;
  uint64_t now;
  if (delay_usec <= margin_usec || !korsak_clock_usec(false, &now)) {
    return 0;
  }
  uint64_t elapsed = now - start_mono;
  uint64_t available = delay_usec - margin_usec;
  if (elapsed >= available) {
    return 0;
  }
  uint64_t ms = (available - elapsed) / 1000u;
  return ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
}

/* Caller holds g_mu. Application events also yield to a waiting OS prepare.
 * Never wait during init, because a failed init does not drain waiters. */
static bool must_wait(bool app) {
  return (g_state == ACTIVE || g_state == TRANSITION) &&
         (g_event_busy || (app && korsak_atomic_load(&g_prepare_waiting)));
}

/* Caller holds g_mu. Shutdown closes admission and drains waiters before OFF,
 * so a later instance or a reusable fork child has no inherited waiters. */
static void wait_for_event(bool app) {
  if (!must_wait(app)) {
    return;
  }
  ++g_event_waiters;
  do {
    korsak_cond_wait(&g_event_done, &g_mu);
  } while (must_wait(app));
  if (--g_event_waiters == 0 && g_state == STOPPING) {
    korsak_cond_broadcast(&g_event_done);
  }
}

#ifndef _WIN32
/* Caller holds g_mu and owns the event window or has waited for it. */
static void report_caps(void) {
  uint32_t caps = korsak_atomic_load(&g_caps);
  korsak_caps_fn callback = g_config.on_caps_change;
  if (g_state != ACTIVE || g_power_updating || !callback ||
      caps == g_reported_caps) {
    return;
  }
  g_reported_caps = caps;
  void* user = g_config.user;
  bool event_busy = g_event_busy;
  g_event_busy = true;
  korsak_mutex_unlock(&g_mu);

  g_callback = ACTIVE_CALLBACK;
  callback(user, caps);
  g_callback = NO_CALLBACK;
  korsak_mutex_lock(&g_mu);
  g_event_busy = event_busy;
  if (!event_busy) {
    korsak_cond_broadcast(&g_event_done);
  }
}

void korsak_power_report(void) {
  korsak_mutex_lock(&g_mu);
  /* A needless wait for an application callback would leave a sleep signal
   * unread, and its budget would omit that time. */
  if (g_config.on_caps_change &&
      korsak_atomic_load(&g_caps) != g_reported_caps) {
    wait_for_event(false);
    report_caps();
  }
  korsak_mutex_unlock(&g_mu);
}
#endif

/* Caller holds g_mu. The event remains serialized while it is unlocked. */
static bool quiesce(uint32_t budget) {
  bool uncertain =
      g_state == TRANSITION && g_last_result == KORSAK_SANITIZE_UNKNOWN;
  g_event_busy = true;
  g_state = TRANSITION;
  korsak_config config = g_config;
  korsak_mutex_unlock(&g_mu);
  g_callback = QUIESCE_CALLBACK;
  bool quiesced = config.on_quiesce(config.user, budget);
  g_callback = NO_CALLBACK;
  korsak_mutex_lock(&g_mu);

  korsak_sanitize_result result = KORSAK_SANITIZE_FAILED;
  if (quiesced) {
    wipe_registry();
    /* OK only if the system has not suspended since the last awake
     * baseline, which also covers a suspend that happened while this
     * notification was still queued behind a slow callback. */
    if (!suspended_since_base(50000)) {
      result = KORSAK_SANITIZE_OK;
    }
    g_wiped = true;
  }
  if (!uncertain) g_last_result = result;
  g_event_busy = false;
  korsak_cond_broadcast(&g_event_done);
  return quiesced;
}

void korsak_power_prepare(uint64_t delay_usec, uint64_t start_mono, bool wake) {
  /* Without priority, an application RESUME could rebuild secrets just before
   * sleep. Set the flag before locking, because the application's wipe can hold
   * g_mu and its RESUME could lock g_mu again first. Waiters cannot run before
   * this function records the OS hold, because it keeps g_mu or sets
   * g_event_busy until then. */
  korsak_atomic_store(&g_prepare_waiting, 1);
  korsak_mutex_lock(&g_mu);
  wait_for_event(false);
  korsak_atomic_store(&g_prepare_waiting, 0);
  korsak_cond_broadcast(&g_event_done);
  if (g_state == OFF || g_state == STOPPING) {
    /* Returning can release the OS delay. */
    wipe_if_stopping();
    korsak_mutex_unlock(&g_mu);
    return;
  }
  if (g_state == STARTING) {
    /* Activation stays closed until the matching resume. */
    g_preparing_at_start = true;
  } else if (!(g_holders & OS_HOLD)) {
    g_holders |= OS_HOLD;
    if (!g_wiped) {
      (void)quiesce(quiesce_budget(delay_usec, start_mono));
    }
    if (wake) g_last_result = KORSAK_SANITIZE_UNKNOWN;
  } else if (wake && !g_wiped && g_blocks) {
    /* The application refused the sleep that just ended. Ask again, because
     * the hold continues into the next sleep with the secrets in memory. */
    g_last_result = KORSAK_SANITIZE_UNKNOWN;
    (void)quiesce(quiesce_budget(delay_usec, start_mono));
#ifdef _WIN32
  } else if (!g_wiped && g_blocks) {
    /* Windows may send no resume event after an aborted suspend, so this can be
     * a new sleep. After a refusal, an extra on_quiesce call for a duplicate
     * event is safer than secrets that stay in memory. */
    (void)quiesce(quiesce_budget(delay_usec, start_mono));
#endif
  }
  /* Shutdown may have begun during quiesce, even one the app refused. */
  wipe_if_stopping();
#ifndef _WIN32
  /* A shared wipe has already made the registry safe. In particular,
   * logind must not wait out its delay when the app is holding it. */
  set_inhibitor(-1);
  publish_caps();
#endif
  korsak_mutex_unlock(&g_mu);
}

/* Caller holds g_mu. Open allocation and admit the callback atomically. */
static void resume(void) {
  korsak_sanitize_result result = g_last_result;
  /* Secrets may be repopulated from here on, so this is the new baseline. */
  rebase_offset();
  g_state = ACTIVE;
  g_wiped = false;
  g_event_busy = true;
  korsak_config config = g_config;
  korsak_mutex_unlock(&g_mu);

  g_callback = ACTIVE_CALLBACK;
  config.on_resume(config.user, result);
  g_callback = NO_CALLBACK;
  korsak_mutex_lock(&g_mu);
#ifndef _WIN32
  report_caps();
#endif
  g_event_busy = false;
  korsak_cond_broadcast(&g_event_done);
}

static bool power_resume(bool backend_lost) {
  korsak_mutex_lock(&g_mu);
  wait_for_event(false);
  bool handled = false;
  if (g_state == STARTING) {
    g_preparing_at_start = false;
    handled = true;
  } else if ((g_state == ACTIVE || g_state == TRANSITION) &&
             (!backend_lost || (g_holders & OS_HOLD))) {
    bool had_os_hold = (g_holders & OS_HOLD) != 0;
    g_holders &= ~(unsigned)OS_HOLD;
    if (backend_lost || (!had_os_hold && !g_holders)) {
      g_last_result = KORSAK_SANITIZE_UNKNOWN;
    }
    if (g_holders == 0) {
      resume();
    }
    handled = true;
  }
  korsak_mutex_unlock(&g_mu);
  return handled;
}

bool korsak_power_resume(void) { return power_resume(false); }

#ifndef _WIN32
void korsak_power_lost(void) { (void)power_resume(true); }
#endif

korsak_status korsak_notify(korsak_event event, uint32_t budget_ms) {
  if (forked() || g_callback != NO_CALLBACK) {
    return KORSAK_ERR_STATE;
  }
  if (event != KORSAK_EVENT_SUSPEND && event != KORSAK_EVENT_RESUME) {
    return KORSAK_ERR_INVALID;
  }

  korsak_mutex_lock(&g_mu);
  wait_for_event(true);
  korsak_status status = KORSAK_ERR_STATE;
  if (g_state == ACTIVE || g_state == TRANSITION) {
    bool app_holds = (g_holders & APP_HOLD) != 0;
    if (event == KORSAK_EVENT_SUSPEND && !app_holds) {
      bool quiesced = g_wiped || quiesce(budget_ms);
      if (g_state != STOPPING) {
        if (quiesced) {
          g_holders |= APP_HOLD;
          status = KORSAK_OK;
        } else {
          if (g_holders == 0) {
            g_state = ACTIVE;
          }
          status = KORSAK_ERR_QUIESCE_REFUSED;
        }
      }
    } else if (event == KORSAK_EVENT_RESUME && app_holds) {
      g_holders &= ~(unsigned)APP_HOLD;
      if (g_holders == 0) {
        resume();
      }
      status = KORSAK_OK;
    }
  }
  korsak_mutex_unlock(&g_mu);
  return status;
}

static korsak_status release_block(struct korsak_block* block);

static korsak_status probe_memory(uint32_t* caps) {
  struct korsak_block* block = calloc(1, sizeof(*block));
  if (!block) {
    return KORSAK_ERR_NOMEM;
  }
#ifdef _WIN32
  *caps = korsak_mem_map(1, block) == KORSAK_OK ? KORSAK_CAP_LOCK : 0;
#else
  *caps = korsak_mem_probe(block);
#endif
  return release_block(block);
}

korsak_status korsak_init(const korsak_config* config) {
  if (forked() || g_callback != NO_CALLBACK) {
    return KORSAK_ERR_STATE;
  }
  if (!config || !config->on_quiesce || !config->on_resume ||
      config->flags != 0 || (config->required_caps & ~KORSAK_ALL_CAPS) != 0) {
    return KORSAK_ERR_INVALID;
  }
#ifndef _WIN32
  if (pthread_once(&g_atfork_once, register_atfork) != 0 ||
      g_atfork_error != 0) {
    return KORSAK_ERR_BACKEND;
  }
#endif

  korsak_mutex_lock(&g_mu);
  if (g_state != OFF) {
    korsak_mutex_unlock(&g_mu);
    return KORSAK_ERR_STATE;
  }
  g_state = STARTING;
  korsak_atomic_store(&g_stopping, 0);
  ++g_generation;
  g_config = *config;
  g_holders = 0;
  g_wiped = false;
  g_preparing_at_start = false;
#ifndef _WIN32
  g_thread_ready = false;
#endif
  korsak_mutex_unlock(&g_mu);

  uint32_t memory_caps;
  korsak_status status = probe_memory(&memory_caps);
  uint32_t possible = KORSAK_CAP_POWER_EVENTS;
#ifndef _WIN32
  possible |= KORSAK_CAP_SUSPEND_DELAY;
#endif
  if (status == KORSAK_OK &&
      (config->required_caps & ~(possible | memory_caps))) {
    status = KORSAK_ERR_UNSUPPORTED;
  }
  if (status == KORSAK_OK && !korsak_power_start()) {
    status = KORSAK_ERR_BACKEND;
  }
  if (status == KORSAK_OK) {
    korsak_mutex_lock(&g_mu);
#ifndef _WIN32
    while (!g_thread_ready) {
      pthread_cond_wait(&g_ready, &g_mu);
    }
#endif
    uint32_t caps = memory_caps | g_power_caps;
    if ((g_config.required_caps & caps) == g_config.required_caps) {
      g_memory_caps = memory_caps;
      rebase_offset();
      if (g_preparing_at_start && (caps & KORSAK_CAP_POWER_EVENTS)) {
        g_state = TRANSITION;
        g_holders = OS_HOLD;
        g_last_result = KORSAK_SANITIZE_UNKNOWN;
      } else {
        g_state = ACTIVE;
        g_last_result = KORSAK_SANITIZE_NONE;
      }
      publish_caps();
#ifndef _WIN32
      g_reported_caps = caps;
#endif
      status = KORSAK_OK;
    } else {
      g_state = STOPPING;
      korsak_atomic_store(&g_stopping, 1);
      status = KORSAK_ERR_UNSUPPORTED;
    }
#ifndef _WIN32
    pthread_cond_signal(&g_ready);
#endif
    korsak_mutex_unlock(&g_mu);

    if (status != KORSAK_OK) {
      (void)korsak_power_stop();
    }
  }

  if (status != KORSAK_OK) {
    korsak_mutex_lock(&g_mu);
    g_config = (korsak_config){0};
    g_state = OFF;
    korsak_mutex_unlock(&g_mu);
  }
  return status;
}

static korsak_status alloc_admission(void) {
  if (g_state == TRANSITION || g_callback == QUIESCE_CALLBACK) {
    return KORSAK_ERR_SUSPENDING;
  }
  /* Shutdown waits before tearing down the registry. A callback admitted
   * while active retains its allocation access until it returns. */
  return (g_state == ACTIVE || g_callback == ACTIVE_CALLBACK)
             ? KORSAK_OK
             : KORSAK_ERR_STATE;
}

static korsak_status release_block(struct korsak_block* block) {
  if (block->map_len == 0 || korsak_mem_unmap(block)) {
    free(block);
    return KORSAK_OK;
  }
  /* Keep failed mappings owned, but never make them available to callers. */
  korsak_mutex_lock(&g_mu);
  block->next = g_unreleased;
  g_unreleased = block;
  korsak_mutex_unlock(&g_mu);
  return KORSAK_ERR_BACKEND;
}

korsak_status korsak_alloc(size_t size, void** out) {
  if (out) {
    *out = NULL;
  }
  if (forked()) {
    return KORSAK_ERR_STATE;
  }
  if (!out || size == 0) {
    return KORSAK_ERR_INVALID;
  }

  korsak_mutex_lock(&g_mu);
  korsak_status status = alloc_admission();
  uint64_t generation = g_generation;
  korsak_mutex_unlock(&g_mu);
  if (status != KORSAK_OK) {
    return status;
  }

  struct korsak_block* block = malloc(sizeof(*block));
  if (!block) {
    return KORSAK_ERR_NOMEM;
  }
  *block = (struct korsak_block){0};
  status = korsak_mem_map(size, block);
  if (status == KORSAK_OK) {
    korsak_mutex_lock(&g_mu);
    status = generation == g_generation ? alloc_admission() : KORSAK_ERR_STATE;
    if (status == KORSAK_OK) {
      block->next = g_blocks;
      g_blocks = block;
      *out = block->base;
    }
    korsak_mutex_unlock(&g_mu);
  }
  if (status != KORSAK_OK) {
    (void)release_block(block);
  }
  return status;
}

korsak_status korsak_free(void* ptr) {
  if (!ptr) {
    return KORSAK_OK;
  }
  if (forked()) {
    return KORSAK_ERR_STATE;
  }

  korsak_mutex_lock(&g_mu);
  if (g_state != ACTIVE && g_state != TRANSITION && g_callback == NO_CALLBACK) {
    korsak_mutex_unlock(&g_mu);
    return KORSAK_ERR_STATE;
  }
  struct korsak_block** entry = &g_blocks;
  while (*entry && (*entry)->base != ptr) {
    entry = &(*entry)->next;
  }
  struct korsak_block* block = *entry;
  if (!block) {
    korsak_mutex_unlock(&g_mu);
    return KORSAK_ERR_INVALID;
  }
  *entry = block->next;
  korsak_mem_zero(block);
  korsak_mutex_unlock(&g_mu);
  return release_block(block);
}

korsak_status korsak_shutdown(void) {
  if (forked() || g_callback != NO_CALLBACK) {
    return KORSAK_ERR_STATE;
  }
  korsak_mutex_lock(&g_mu);
  if (g_state != ACTIVE && g_state != TRANSITION) {
    korsak_mutex_unlock(&g_mu);
    return KORSAK_ERR_STATE;
  }
  g_state = STOPPING;
  korsak_atomic_store(&g_stopping, 1);
  korsak_cond_broadcast(&g_event_done);
  while (g_event_busy || g_event_waiters != 0) {
    korsak_cond_wait(&g_event_done, &g_mu);
  }
  wipe_if_stopping(); /* before the backend releases the OS delay */
  korsak_mutex_unlock(&g_mu);

  korsak_status status = korsak_power_stop() ? KORSAK_OK : KORSAK_ERR_BACKEND;

  korsak_mutex_lock(&g_mu);
  struct korsak_block* blocks = g_blocks;
  struct korsak_block* unreleased = g_unreleased;
  g_blocks = NULL;
  g_unreleased = NULL;
  korsak_mutex_unlock(&g_mu);

  while (blocks || unreleased) {
    struct korsak_block* block;
    if (blocks) {
      block = blocks;
      blocks = block->next;
    } else {
      block = unreleased;
      unreleased = block->next;
    }
    if (release_block(block) != KORSAK_OK) {
      status = KORSAK_ERR_BACKEND;
    }
  }

  korsak_mutex_lock(&g_mu);
  g_memory_caps = 0;
  g_config = (korsak_config){0};
  korsak_atomic_store(&g_caps, 0);
  g_last_result = KORSAK_SANITIZE_NONE; /* never report a previous instance */
  g_state = OFF;
  korsak_mutex_unlock(&g_mu);
  return status;
}

uint32_t korsak_capabilities(void) {
  return forked() ? 0 : korsak_atomic_load(&g_caps);
}

korsak_sanitize_result korsak_last_sanitize(void) {
  if (forked()) {
    return KORSAK_SANITIZE_NONE;
  }
  /* D14: detect a suspend that bypassed Korsak lazily, at no idle cost.
   * Leave memory untouched because the application has not quiesced. */
  korsak_mutex_lock(&g_mu);
  if (g_state == ACTIVE && suspended_since_base(1000000)) {
    g_last_result = KORSAK_SANITIZE_UNKNOWN;
  }
  korsak_sanitize_result result = g_last_result;
  korsak_mutex_unlock(&g_mu);
  return result;
}

const char* korsak_strerror(korsak_status status) {
  switch (status) {
    case KORSAK_OK:
      return "Success";
    case KORSAK_ERR_INVALID:
      return "Invalid argument or allocation";
    case KORSAK_ERR_NOMEM:
      return "Memory or address space exhausted";
    case KORSAK_ERR_STATE:
      return "Operation unavailable in the current library state";
    case KORSAK_ERR_SUSPENDING:
      return "Power transition in progress";
    case KORSAK_ERR_LOCK:
      return "Could not lock memory";
    case KORSAK_ERR_NODUMP:
      return "Could not exclude memory from dumps";
    case KORSAK_ERR_BACKEND:
      return "Operating system backend failure";
    case KORSAK_ERR_UNSUPPORTED:
      return "Required capability unavailable";
    case KORSAK_ERR_QUIESCE_REFUSED:
      return "Application refused to quiesce";
    default:
      return "Unknown Korsak status";
  }
}
