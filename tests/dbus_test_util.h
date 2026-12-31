/*
 * dbus_test_util.h — sd-bus helpers for driving python-dbusmock logind in
 * tests.
 */
#ifndef KORSAK_TESTS_DBUS_TEST_UTIL_H_
#define KORSAK_TESTS_DBUS_TEST_UTIL_H_

#include "test_util.h"

#include <systemd/sd-bus.h>

static inline sd_bus* dbus_test_open_system(void) {
  sd_bus* bus = NULL;
  int r = sd_bus_open_system(&bus);
  TEST_ASSERT_MSG(r >= 0 && bus != NULL, "sd_bus_open_system failed: %s",
                  strerror(-r));
  TEST_ASSERT(sd_bus_set_method_call_timeout(bus, 2000000u) >= 0);
  return bus;
}

static inline int dbus_test_set_delay_max_usec(sd_bus* bus, uint64_t usec) {
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message* m = NULL;
  sd_bus_message* reply = NULL;

  int r = sd_bus_message_new_method_call(
      bus, &m, "org.freedesktop.login1", "/org/freedesktop/login1",
      "org.freedesktop.DBus.Mock", "AddProperty");
  if (r < 0) {
    return r;
  }
  r = sd_bus_message_append(m, "ssv", "org.freedesktop.login1.Manager",
                            "InhibitDelayMaxUSec", "t", usec);
  if (r < 0) {
    sd_bus_message_unref(m);
    return r;
  }

  r = sd_bus_call(bus, m, 2000000u, &err, &reply);
  sd_bus_message_unref(m);
  sd_bus_message_unref(reply);

  if (r >= 0) {
    sd_bus_error_free(&err);
    return 0;
  }

  /* If property already exists, update it via UpdateProperties. */
  bool exists =
      (err.name != NULL && strstr(err.name, "PropertyExists") != NULL);
  sd_bus_error_free(&err);
  if (!exists) {
    return r;
  }

  m = NULL;
  reply = NULL;
  r = sd_bus_message_new_method_call(
      bus, &m, "org.freedesktop.login1", "/org/freedesktop/login1",
      "org.freedesktop.DBus.Mock", "UpdateProperties");
  if (r < 0) {
    return r;
  }
  r = sd_bus_message_append(m, "s", "org.freedesktop.login1.Manager");
  if (r >= 0) {
    r = sd_bus_message_open_container(m, 'a', "{sv}");
  }
  if (r >= 0) {
    r = sd_bus_message_open_container(m, 'e', "sv");
  }
  if (r >= 0) {
    r = sd_bus_message_append(m, "sv", "InhibitDelayMaxUSec", "t", usec);
  }
  if (r >= 0) {
    r = sd_bus_message_close_container(m);
  }
  if (r >= 0) {
    r = sd_bus_message_close_container(m);
  }
  if (r < 0) {
    sd_bus_message_unref(m);
    return r;
  }

  r = sd_bus_call(bus, m, 2000000u, &err, &reply);
  sd_bus_message_unref(m);
  sd_bus_message_unref(reply);
  sd_bus_error_free(&err);
  return r >= 0 ? 0 : r;
}

/* Emit only the signal, for a wake that overlaps the next sleep. */
static inline int dbus_test_emit_sleep_signal(sd_bus* bus, bool active) {
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message* m = NULL;
  sd_bus_message* reply = NULL;

  int r = sd_bus_message_new_method_call(
      bus, &m, "org.freedesktop.login1", "/org/freedesktop/login1",
      "org.freedesktop.DBus.Mock", "EmitSignal");
  if (r < 0) {
    return r;
  }
  r = sd_bus_message_append(m, "sss", "org.freedesktop.login1.Manager",
                            "PrepareForSleep", "b");
  if (r >= 0) {
    r = sd_bus_message_open_container(m, 'a', "v");
  }
  if (r >= 0) {
    int bval = active ? 1 : 0;
    r = sd_bus_message_append(m, "v", "b", bval);
  }
  if (r >= 0) {
    r = sd_bus_message_close_container(m);
  }
  if (r < 0) {
    sd_bus_message_unref(m);
    return r;
  }

  r = sd_bus_call(bus, m, 2000000u, &err, &reply);
  sd_bus_message_unref(m);
  sd_bus_message_unref(reply);
  sd_bus_error_free(&err);
  return r >= 0 ? 0 : r;
}

static inline int dbus_test_count_korsak_inhibitors(sd_bus* bus,
                                                    int* count_out) {
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message* reply = NULL;
  int count = 0;

  int r = sd_bus_call_method(
      bus, "org.freedesktop.login1", "/org/freedesktop/login1",
      "org.freedesktop.login1.Manager", "ListInhibitors", &err, &reply, "");
  if (r < 0) {
    sd_bus_error_free(&err);
    return r;
  }

  r = sd_bus_message_enter_container(reply, 'a', "(ssssuu)");
  if (r < 0) {
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return r;
  }

  for (;;) {
    const char* what = NULL;
    const char* who = NULL;
    const char* why = NULL;
    const char* mode = NULL;
    uint32_t uid = 0;
    uint32_t pid = 0;

    r = sd_bus_message_read(reply, "(ssssuu)", &what, &who, &why, &mode, &uid,
                            &pid);
    if (r < 0) {
      break;
    }
    if (r == 0) {
      break;
    }
    if (strcmp(what, "sleep") == 0 && strcmp(who, "korsak") == 0 &&
        strcmp(mode, "delay") == 0) {
      count++;
    }
  }

  if (r >= 0) {
    r = sd_bus_message_exit_container(reply);
  }
  sd_bus_message_unref(reply);
  sd_bus_error_free(&err);
  if (r < 0) {
    return r;
  }
  *count_out = count;
  return 0;
}

static inline bool dbus_test_wait_inhibitor(sd_bus* bus, bool expected_held,
                                            uint32_t timeout_ms) {
  uint64_t deadline = test_now_ns() + (uint64_t)timeout_ms * 1000000ULL;
  for (;;) {
    int count = -1;
    int r = dbus_test_count_korsak_inhibitors(bus, &count);
    if (r >= 0) {
      if (count == (expected_held ? 1 : 0)) {
        return true;
      }
    }
    if (test_now_ns() >= deadline) {
      return false;
    }
    test_sleep_ms(5u);
  }
}

static inline int dbus_test_name_has_owner(sd_bus* bus, const char* name,
                                           bool* owned_out) {
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message* reply = NULL;
  int owned = 0;

  int r = sd_bus_call_method(bus, "org.freedesktop.DBus",
                             "/org/freedesktop/DBus", "org.freedesktop.DBus",
                             "NameHasOwner", &err, &reply, "s", name);
  if (r < 0) {
    sd_bus_error_free(&err);
    return r;
  }
  r = sd_bus_message_read(reply, "b", &owned);
  sd_bus_message_unref(reply);
  sd_bus_error_free(&err);
  if (r < 0) {
    return r;
  }
  *owned_out = (owned != 0);
  return 0;
}

static inline int dbus_test_get_name_owner(sd_bus* bus, const char* name,
                                           char* buf, size_t buf_len) {
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message* reply = NULL;
  const char* owner = NULL;

  int r = sd_bus_call_method(bus, "org.freedesktop.DBus",
                             "/org/freedesktop/DBus", "org.freedesktop.DBus",
                             "GetNameOwner", &err, &reply, "s", name);
  if (r < 0) {
    sd_bus_error_free(&err);
    return r;
  }
  r = sd_bus_message_read(reply, "s", &owner);
  if (r >= 0 && owner != NULL) {
    size_t n = strlen(owner);
    if (n + 1u > buf_len) {
      r = -ENOBUFS;
    } else {
      memcpy(buf, owner, n + 1u);
    }
  }
  sd_bus_message_unref(reply);
  sd_bus_error_free(&err);
  return r >= 0 ? 0 : r;
}

static inline bool dbus_test_wait_name_owner(sd_bus* bus, const char* name,
                                             bool expected_owned,
                                             uint32_t timeout_ms) {
  uint64_t deadline = test_now_ns() + (uint64_t)timeout_ms * 1000000ULL;
  for (;;) {
    bool owned = false;
    int r = dbus_test_name_has_owner(bus, name, &owned);
    if (r >= 0 && owned == expected_owned) {
      return true;
    }
    if (test_now_ns() >= deadline) {
      return false;
    }
    test_sleep_ms(10u);
  }
}

static inline int dbus_test_send_spoofed_prepare_for_sleep(sd_bus* bus,
                                                           const char* dest,
                                                           bool active) {
  sd_bus_message* sig = NULL;
  int r = sd_bus_message_new_signal(bus, &sig, "/org/freedesktop/login1",
                                    "org.freedesktop.login1.Manager",
                                    "PrepareForSleep");
  if (r < 0) {
    return r;
  }
  if (dest != NULL) {
    r = sd_bus_message_set_destination(sig, dest);
    if (r < 0) {
      sd_bus_message_unref(sig);
      return r;
    }
  }
  int bval = active ? 1 : 0;
  r = sd_bus_message_append(sig, "b", bval);
  if (r < 0) {
    sd_bus_message_unref(sig);
    return r;
  }
  r = sd_bus_send(bus, sig, NULL);
  sd_bus_message_unref(sig);
  if (r < 0) {
    return r;
  }
  r = sd_bus_flush(bus);
  return r >= 0 ? 0 : r;
}

static inline int dbus_test_set_preparing_for_sleep(sd_bus* bus, bool value) {
  sd_bus_message* m = NULL;
  sd_bus_message* reply = NULL;
  sd_bus_error err = SD_BUS_ERROR_NULL;
  int r = sd_bus_message_new_method_call(
      bus, &m, "org.freedesktop.login1", "/org/freedesktop/login1",
      "org.freedesktop.DBus.Mock", "UpdateProperties");
  if (r >= 0)
    r = sd_bus_message_append(m, "s", "org.freedesktop.login1.Manager");
  if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
  if (r >= 0) r = sd_bus_message_open_container(m, 'e', "sv");
  if (r >= 0)
    r = sd_bus_message_append(m, "sv", "PreparingForSleep", "b", (int)value);
  if (r >= 0) r = sd_bus_message_close_container(m);
  if (r >= 0) r = sd_bus_message_close_container(m);
  if (r >= 0) r = sd_bus_call(bus, m, 2000000u, &err, &reply);
  sd_bus_message_unref(m);
  sd_bus_message_unref(reply);
  sd_bus_error_free(&err);
  return r;
}

/* Like logind, emit the signal and then change PreparingForSleep, with no other
 * request in between. A restarted mock needs the method again. */
static inline int dbus_test_emit_prepare_for_sleep(sd_bus* bus, bool active) {
  int r = sd_bus_call_method(
      bus, "org.freedesktop.login1", "/org/freedesktop/login1",
      "org.freedesktop.DBus.Mock", "AddMethod", NULL, NULL, "sssss",
      "org.freedesktop.login1.Manager", "TestSleep", "b", "",
      "self.EmitSignal('org.freedesktop.login1.Manager', 'PrepareForSleep', "
      "'b', [args[0]]); "
      "self.props['org.freedesktop.login1.Manager']['PreparingForSleep'] = "
      "args[0]");
  if (r >= 0) {
    r = sd_bus_call_method(bus, "org.freedesktop.login1",
                           "/org/freedesktop/login1",
                           "org.freedesktop.login1.Manager", "TestSleep", NULL,
                           NULL, "b", (int)active);
  }
  return r < 0 ? r : 0;
}

#endif  // KORSAK_TESTS_DBUS_TEST_UTIL_H_
