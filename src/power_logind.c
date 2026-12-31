#include "internal.h"
#include "platform.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#define LOGIN_NAME "org.freedesktop.login1"
#define LOGIN_PATH "/org/freedesktop/login1"
#define LOGIN_MANAGER "org.freedesktop.login1.Manager"
#define DBUS_NAME "org.freedesktop.DBus"
#define DBUS_PATH "/org/freedesktop/DBus"

/* If the application closed its standard descriptors, stray output must not
 * reach the inhibitor or the eventfd, where any write means shutdown. */
enum { MIN_FD = 3 };

enum power_event { NO_EVENT, PREPARE, RESUME, OWNER_CHANGED };

struct logind {
  sd_bus* bus;
  sd_bus_slot* owner_slot;
  sd_bus_slot* sleep_slot;
  char owner[256]; /* D-Bus names are limited to 255 bytes. */
  uint64_t delay_usec;
  bool inhibited;
  bool sleeping;      /* From sleep preparation until the matching wake. */
  uint64_t retry_at;  /* Next check with logind, 0 if none is scheduled. */
  unsigned retry_sec; /* Last backoff between checks, 0 if none is needed. */
  unsigned matches;
  enum power_event pending;
};

static pthread_t g_thread;
static int g_wakeup_fd = -1;

static bool set_owner(struct logind* logind, const char* owner) {
  size_t length = strlen(owner);
  if (length >= sizeof(logind->owner) || (length != 0 && owner[0] != ':')) {
    return false;
  }
  memcpy(logind->owner, owner, length + 1);
  return true;
}

static bool resolve_owner(struct logind* logind) {
  sd_bus_error error = SD_BUS_ERROR_NULL;
  sd_bus_message* reply = NULL;
  const char* owner;
  int rc = sd_bus_call_method(logind->bus, DBUS_NAME, DBUS_PATH, DBUS_NAME,
                              "GetNameOwner", &error, &reply, "s", LOGIN_NAME);
  logind->owner[0] = 0;
  bool resolved =
      rc < 0 ? sd_bus_error_has_name(&error, SD_BUS_ERROR_NAME_HAS_NO_OWNER) > 0
             : sd_bus_message_has_signature(reply, "s") > 0 &&
                   sd_bus_message_read(reply, "s", &owner) > 0 &&
                   owner[0] == ':' && sd_bus_service_name_is_valid(owner) > 0 &&
                   set_owner(logind, owner);
  sd_bus_error_free(&error);
  sd_bus_message_unref(reply);
  return resolved;
}

bool korsak_owner_changed(const char* current, const char* name,
                          const char* old_owner, const char* new_owner) {
  return strcmp(name, LOGIN_NAME) == 0 && strcmp(old_owner, current) == 0 &&
         strcmp(new_owner, current) != 0;
}

static int owner_changed(sd_bus_message* msg, void* userdata,
                         sd_bus_error* error) {
  (void)error;
  struct logind* logind = userdata;
  const char* sender = sd_bus_message_get_sender(msg);
  const char* name;
  const char* old_owner;
  const char* new_owner;
  if (sender && strcmp(sender, DBUS_NAME) == 0 &&
      sd_bus_message_has_signature(msg, "sss") > 0 &&
      sd_bus_message_read(msg, "sss", &name, &old_owner, &new_owner) > 0 &&
      korsak_owner_changed(logind->owner, name, old_owner, new_owner) &&
      set_owner(logind, new_owner)) {
    logind->pending = OWNER_CHANGED;
  }
  return 0;
}

static int prepare_for_sleep(sd_bus_message* msg, void* userdata,
                             sd_bus_error* error) {
  (void)error;
  struct logind* logind = userdata;
  const char* sender = sd_bus_message_get_sender(msg);
  int preparing;
  if (sender && logind->owner[0] != '\0' &&
      strcmp(sender, logind->owner) == 0 &&
      sd_bus_message_has_signature(msg, "b") > 0 &&
      sd_bus_message_read(msg, "b", &preparing) > 0) {
    logind->pending = preparing ? PREPARE : RESUME;
  }
  return 0;
}

static void acquire_inhibitor(struct logind* logind) {
  sd_bus_message* reply = NULL;
  int fd = -1;
  int borrowed;

  korsak_power_inhibit_begin();
  int rc = sd_bus_call_method(
      logind->bus, logind->owner, LOGIN_PATH, LOGIN_MANAGER, "Inhibit", NULL,
      &reply, "ssss", "sleep", "korsak", "Zeroizing sensitive memory", "delay");
  if (rc >= 0 && sd_bus_message_read(reply, "h", &borrowed) > 0) {
    fd = fcntl(borrowed, F_DUPFD_CLOEXEC, MIN_FD);
  }
  sd_bus_message_unref(reply);
  korsak_power_set_inhibitor(fd);
  korsak_power_inhibit_end();
  logind->inhibited = fd >= 0;
}

static bool connect_owner(struct logind* logind) {
  logind->delay_usec = 5000000;
  if (logind->owner[0] == '\0') {
    return false;
  }
  uint64_t delay;
  int rc = sd_bus_get_property_trivial(logind->bus, logind->owner, LOGIN_PATH,
                                       LOGIN_MANAGER, "InhibitDelayMaxUSec",
                                       NULL, 't', &delay);
  if (rc >= 0) {
    logind->delay_usec = delay;
  } else if (rc == -ETIMEDOUT || rc == -ECONNRESET || rc == -ENOTCONN ||
             rc == -EPIPE || rc == -ECONNABORTED || rc == -ESHUTDOWN ||
             rc == -ENETDOWN) {
    return false;
  }
  if (korsak_power_stopping()) return false;
  acquire_inhibitor(logind);
  /* Also clears a stale bit if the bus closed during the calls above. */
  korsak_power_set_events(sd_bus_is_open(logind->bus) > 0);
  return !korsak_power_stopping();
}

static bool read_sleep_state(struct logind* logind, int* preparing) {
  return sd_bus_get_property_trivial(logind->bus, logind->owner, LOGIN_PATH,
                                     LOGIN_MANAGER, "PreparingForSleep", NULL,
                                     'b', preparing) >= 0;
}

static bool monitor_owner(struct logind* logind, bool wake) {
  if (!logind->owner[0]) {
    return true; /* Keep watching for NameOwnerChanged. */
  }
  /* Check before and after Inhibit. A new inhibitor cannot delay sleep
   * already in progress. */
  int preparing;
  if (!read_sleep_state(logind, &preparing)) {
    return false;
  }
  uint64_t delay_usec = 0;
  uint64_t start_mono = 0;
  if (!preparing && !logind->inhibited) {
    bool timed = korsak_clock_usec(false, &start_mono);
    if (korsak_power_stopping() || !connect_owner(logind) ||
        !read_sleep_state(logind, &preparing)) {
      return false;
    }
    /* logind refuses a delay lock once it prepares a sleep. A sleep that
     * started since then waits for the new inhibitor. */
    if (timed && logind->inhibited) delay_usec = logind->delay_usec;
  }
  logind->sleeping = preparing != 0;
  if (preparing) {
    /* Init takes an OS hold before opening allocation. During recovery,
     * quiesce with zero budget unless this call took the inhibitor. The
     * matching wake re-arms and resumes. Prepare first: it claims priority over
     * an application RESUME before it waits for the core lock. */
    korsak_power_prepare(delay_usec, start_mono, wake);
    korsak_power_set_events(true);
    logind->inhibited = false;
  } else if (wake) {
    (void)korsak_power_resume();
  }
  return true;
}

static int wait_events(sd_bus* bus, int wakeup_fd, unsigned retry_sec,
                       uint64_t limit);

static int installed(sd_bus_message* msg, void* userdata, sd_bus_error* error) {
  (void)error;
  if (sd_bus_message_is_method_error(msg, NULL) > 0) return -EIO;
  struct logind* logind = userdata;
  logind->matches++;
  return 0;
}

/* Drive authentication, Hello and both match acknowledgements against one
 * deadline. Synchronous AddMatch can wait through the whole bus handshake. */
static bool drive_setup(struct logind* logind, uint64_t limit,
                        unsigned matches) {
  for (;;) {
    uint64_t now;
    if (!korsak_clock_usec(false, &now) || now >= limit ||
        korsak_power_stopping())
      return false;
    int ready = sd_bus_is_ready(logind->bus);
    if (ready < 0) return false;
    if (ready && logind->matches == matches) return true;
    int rc = sd_bus_process(logind->bus, NULL);
    if (rc < 0 || (!rc && wait_events(logind->bus, g_wakeup_fd, 0, limit) <= 0))
      return false;
  }
}

static bool start_monitor(struct logind* logind, bool startup) {
  uint64_t now;
  if (!korsak_clock_usec(false, &now)) return false;
  uint64_t limit = now + 2000000;
  if (sd_bus_open_system(&logind->bus) < 0 ||
      sd_bus_set_method_call_timeout(logind->bus, 2000000) < 0 ||
      !drive_setup(logind, limit, 0) ||
      sd_bus_add_match_async(
          logind->bus, &logind->owner_slot,
          "type='signal',sender='" DBUS_NAME "',path='" DBUS_PATH "',"
          "interface='" DBUS_NAME "',member='NameOwnerChanged',"
          "arg0='" LOGIN_NAME "'",
          owner_changed, installed, logind) < 0 ||
      sd_bus_add_match_async(
          logind->bus, &logind->sleep_slot,
          "type='signal',sender='" LOGIN_NAME "',path='" LOGIN_PATH "',"
          "interface='" LOGIN_MANAGER "',member='PrepareForSleep'",
          prepare_for_sleep, installed, logind) < 0 ||
      !drive_setup(logind, limit, 2) || !resolve_owner(logind) ||
      korsak_power_stopping()) {
    return false;
  }
  logind->pending = NO_EVENT;
  if (!monitor_owner(logind, false)) return false;
  if (!startup || !logind->owner[0]) return true;
  /* The property snapshot supersedes signals queued before its reply.
   * A changed owner invalidates the snapshot and the inhibitor together. */
  uint64_t queued;
  if (sd_bus_get_n_queued_read(logind->bus, &queued) < 0) return false;
  for (uint64_t i = 0; i < queued; i++) {
    if (korsak_power_stopping() || sd_bus_process(logind->bus, NULL) <= 0 ||
        logind->pending == OWNER_CHANGED)
      return false;
    logind->pending = NO_EVENT;
  }
  return true;
}

static void stop_monitor(struct logind* logind) {
  korsak_power_set_events(false);
  sd_bus_slot_unref(logind->owner_slot);
  sd_bus_slot_unref(logind->sleep_slot);
  if (logind->bus) {
    int fd = sd_bus_get_fd(logind->bus);
    if (fd >= 0) (void)shutdown(fd, SHUT_RDWR);
    sd_bus_close_unref(logind->bus);
  }
  *logind = (struct logind){0};
}

static void dispatch_event(struct logind* logind) {
  enum power_event event = logind->pending;
  logind->pending = NO_EVENT;
  logind->retry_at = 0;
  logind->retry_sec = 0;
  if ((event == RESUME || event == OWNER_CHANGED) && korsak_power_stopping()) {
    return;
  }
  switch (event) {
    case NO_EVENT:
      break;
    case PREPARE: {
      /* Without a held delay lock logind does not wait: no budget. */
      uint64_t start_mono = 0;
      bool timed = korsak_clock_usec(false, &start_mono);
      korsak_power_prepare(timed && logind->inhibited ? logind->delay_usec : 0,
                           start_mono, false);
      logind->inhibited = false;
      logind->sleeping = true;
      break;
    }
    case RESUME:
      korsak_power_set_updating(true);
      if (!monitor_owner(logind, true)) {
        stop_monitor(logind);
        korsak_power_lost();
      }
      korsak_power_set_updating(false);
      break;
    case OWNER_CHANGED:
      korsak_power_set_updating(true);
      korsak_power_set_events(false);
      logind->inhibited = false;
      korsak_power_lost();
      if (korsak_power_stopping() || !monitor_owner(logind, false)) {
        stop_monitor(logind);
      }
      korsak_power_set_updating(false);
      break;
  }
}

/* 1: bus or retry ready, 0: shutdown, negative: bus or wait failure. */
static int wait_events(sd_bus* bus, int wakeup_fd, unsigned retry_sec,
                       uint64_t limit) {
  struct pollfd fds[] = {{.fd = wakeup_fd, .events = POLLIN}, {.fd = -1}};
  uint64_t deadline;
  if (bus) {
    int fd = sd_bus_get_fd(bus);
    int events = sd_bus_get_events(bus);
    if (fd < 0 || events < 0 || sd_bus_get_timeout(bus, &deadline) < 0) {
      return -EIO;
    }
    if (deadline > limit) deadline = limit;
    fds[1].fd = fd;
    fds[1].events = (short)events;
  } else {
    deadline = UINT64_MAX;
  }
  for (;;) {
    struct timespec timeout;
    struct timespec* timeout_arg = NULL;
    if (!bus) {
      timeout = (struct timespec){.tv_sec = (time_t)retry_sec};
      timeout_arg = &timeout;
    } else if (deadline != UINT64_MAX) {
      uint64_t now;
      if (!korsak_clock_usec(false, &now)) {
        return -errno;
      }
      uint64_t remaining = deadline > now ? deadline - now : 0;
      timeout.tv_sec = (time_t)(remaining / 1000000u);
      timeout.tv_nsec = (long)(remaining % 1000000u) * 1000L;
      timeout_arg = &timeout;
    }
    int rc = ppoll(fds, sizeof(fds) / sizeof(*fds), timeout_arg, NULL);
    if (rc >= 0) {
      return fds[0].revents ? 0 : 1;
    }
    if (errno != EINTR) {
      return -errno;
    }
  }
}

static unsigned next_backoff(unsigned sec) {
  if (sec == 0) {
    return 1;
  }
  return sec < 30 ? sec * 2 : 60;
}

/* Without an inhibitor, either Inhibit failed or a sleep is pending. Another
 * attempt gives the next sleep a delay, and sleep_cancelled() finds a sleep
 * that ends without a signal. Set limit to the next check. Return true when it
 * is due. */
static bool check_due(struct logind* logind, uint64_t* limit) {
  *limit = UINT64_MAX;
  if (!logind->owner[0] || logind->inhibited) {
    logind->retry_at = 0;
    logind->retry_sec = 0;
    return false;
  }
  uint64_t now;
  if (!korsak_clock_usec(false, &now)) {
    return false;
  }
  if (logind->retry_at == 0) {
    logind->retry_sec = next_backoff(logind->retry_sec);
    logind->retry_at = now + logind->retry_sec * UINT64_C(1000000);
  }
  if (now < logind->retry_at) {
    *limit = logind->retry_at;
    return false;
  }
  logind->retry_at = 0;
  return true;
}

/* systemd 257 and later can cancel a pending sleep without a wake signal. When
 * a sleep ends normally, logind sends the signal before it clears the property,
 * so the signal is in the queue once the reply arrives. */
static bool sleep_cancelled(struct logind* logind) {
  int preparing;
  uint64_t queued;
  return read_sleep_state(logind, &preparing) && !preparing &&
         sd_bus_get_n_queued_read(logind->bus, &queued) >= 0 && queued == 0;
}

static void check_sleep(struct logind* logind) {
  if (!sleep_cancelled(logind)) return;
  korsak_power_set_updating(true);
  if (monitor_owner(logind, true)) {
    logind->retry_sec = 0;
  } else {
    /* The queue can now hold the signal of a new sleep. Keep the hold and check
     * again. If the bus is gone, the next sd_bus_process() ends the hold. */
    logind->inhibited = false;
  }
  korsak_power_set_updating(false);
  korsak_power_report();
}

static void* power_main(void* arg) {
  (void)arg;
  const int wakeup_fd = g_wakeup_fd;
  struct logind logind = {0};
  if (!start_monitor(&logind, true)) {
    stop_monitor(&logind);
  }

  if (korsak_power_ready()) {
    unsigned retry_sec = 1;
    while (!korsak_power_stopping()) {
      if (!logind.bus) {
        if (wait_events(NULL, wakeup_fd, retry_sec, UINT64_MAX) == 0 ||
            korsak_power_stopping()) {
          break;
        }
        korsak_power_set_updating(true);
        if (start_monitor(&logind, false)) {
          retry_sec = 1;
        } else {
          stop_monitor(&logind);
          retry_sec = next_backoff(retry_sec);
        }
        korsak_power_set_updating(false);
        korsak_power_report();
        continue;
      }

      int rc = sd_bus_process(logind.bus, NULL);
      if (rc > 0) {
        if (logind.pending != NO_EVENT) {
          dispatch_event(&logind);
          korsak_power_report();
        }
        continue;
      }
      if (rc == 0) {
        uint64_t limit;
        if (check_due(&logind, &limit)) {
          if (logind.sleeping) {
            check_sleep(&logind);
            continue;
          }
          korsak_power_set_updating(true);
          if (!monitor_owner(&logind, false)) {
            stop_monitor(&logind);
          }
          korsak_power_set_updating(false);
          korsak_power_report();
          continue;
        }
        rc = wait_events(logind.bus, wakeup_fd, 0, limit);
        if (rc == 0) {
          break;
        }
      }
      if (rc < 0) {
        stop_monitor(&logind);
        korsak_power_lost();
        korsak_power_report();
      }
    }
  }
  stop_monitor(&logind);
  return NULL;
}

/* The application's signals belong to its own threads. Block them before the
 * thread exists, so no signal can reach it first. Synchronous faults stay
 * unblocked because the kernel kills the process without running a crash
 * handler when they are blocked. */
static int start_thread(void) {
  static const int faults[] = {SIGSEGV, SIGBUS,  SIGFPE,
                               SIGILL,  SIGTRAP, SIGSYS};
  sigset_t blocked;
  sigset_t previous;
  sigfillset(&blocked);
  for (size_t i = 0; i < sizeof(faults) / sizeof(*faults); ++i) {
    sigdelset(&blocked, faults[i]);
  }
  int rc = pthread_sigmask(SIG_SETMASK, &blocked, &previous);
  if (rc == 0) {
    rc = pthread_create(&g_thread, NULL, power_main, NULL);
    (void)pthread_sigmask(SIG_SETMASK, &previous, NULL);
  }
  return rc;
}

bool korsak_power_start(void) {
  g_wakeup_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (g_wakeup_fd >= 0 && g_wakeup_fd < MIN_FD) {
    int fd = g_wakeup_fd;
    g_wakeup_fd = fcntl(fd, F_DUPFD_CLOEXEC, MIN_FD);
    close(fd);
  }
  if (g_wakeup_fd < 0) {
    return false;
  }
  if (start_thread() == 0) {
    return true;
  }
  close(g_wakeup_fd);
  g_wakeup_fd = -1;
  return false;
}

bool korsak_power_stop(void) {
  uint64_t wake = 1;
  while (write(g_wakeup_fd, &wake, sizeof(wake)) < 0 && errno == EINTR) {
  }
  pthread_join(g_thread, NULL);
  close(g_wakeup_fd);
  g_wakeup_fd = -1;
  return true;
}
