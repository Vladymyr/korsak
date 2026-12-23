#include "korsak.h"

#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define CHECK(expr)                                                     \
  do {                                                                  \
    if (!(expr)) {                                                      \
      fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
      exit(EXIT_FAILURE);                                               \
    }                                                                   \
  } while (0)

static bool all_zero(const void* memory, size_t size) {
  const volatile unsigned char* bytes = memory;
  for (size_t i = 0; i < size; ++i) {
    if (bytes[i] != 0) {
      return false;
    }
  }
  return true;
}

#ifdef KORSAK_WRAP_VIRTUAL_FREE
static bool g_fail_probe_release;
static void* g_observed;
static size_t g_observed_size;
static unsigned g_release_count;

extern BOOL(WINAPI* __real___imp_VirtualFree)(void*, SIZE_T, DWORD);

static BOOL WINAPI observe_virtual_free(void* memory, SIZE_T size, DWORD type) {
  if (g_fail_probe_release) {
    g_fail_probe_release = false;
    g_observed = memory;
    g_observed_size = 1;
    return FALSE;
  }
  if (memory == g_observed) {
    CHECK(size == 0 && type == MEM_RELEASE);
    CHECK(all_zero(memory, g_observed_size));
    ++g_release_count;
    g_observed = NULL;
  }
  return __real___imp_VirtualFree(memory, size, type);
}

BOOL(WINAPI* __wrap___imp_VirtualFree)
(void*, SIZE_T, DWORD) = observe_virtual_free;
#endif

static bool quiesce(void* user, uint32_t timeout_ms) {
  (void)user;
  (void)timeout_ms;
  return false;
}

static bool accept_quiesce(void* user, uint32_t timeout_ms) {
  (void)user;
  (void)timeout_ms;
  return true;
}

static void resume(void* user, korsak_sanitize_result result) {
  (void)user;
  (void)result;
}

static unsigned WINAPI alloc_worker(void* arg) {
  (void)arg;
  for (unsigned i = 0; i < 250; ++i) {
    void* block;
    CHECK(korsak_alloc(64, &block) == KORSAK_OK);
    CHECK(all_zero(block, 64));
    memset(block, 0xC7, 64);
    CHECK(korsak_free(block) == KORSAK_OK);
  }
  return 0;
}

static void test_concurrent_alloc_free(void) {
  enum { THREAD_COUNT = 4 };
  HANDLE threads[THREAD_COUNT];
  for (size_t i = 0; i < THREAD_COUNT; ++i) {
    threads[i] = (HANDLE)_beginthreadex(NULL, 0, alloc_worker, NULL, 0, NULL);
    CHECK(threads[i] != NULL);
  }
  CHECK(WaitForMultipleObjects(THREAD_COUNT, threads, TRUE, 10000) ==
        WAIT_OBJECT_0);
  for (size_t i = 0; i < THREAD_COUNT; ++i) {
    CHECK(CloseHandle(threads[i]));
  }
}

static void* dirty_allocation(void) {
  void* block = NULL;
  SYSTEM_INFO system;
  GetSystemInfo(&system);
  CHECK(korsak_alloc(64, &block) == KORSAK_OK);
  CHECK(block && (uintptr_t)block % system.dwPageSize == 0);
  CHECK(all_zero(block, 64));
  memset(block, 0xA5, 64);
#ifdef KORSAK_WRAP_VIRTUAL_FREE
  /* Exercise the end of the rounded mapping in addition to the API range. */
  g_observed_size = system.dwPageSize;
  memset(block, 0xA5, g_observed_size);
  g_observed = block;
#endif
  return block;
}

static void test_multipage_wipe(void) {
  SYSTEM_INFO system;
  GetSystemInfo(&system);
  size_t size = 2 * (size_t)system.dwPageSize + 1;
  void* block;
  CHECK(korsak_alloc(size, &block) == KORSAK_OK);
  memset(block, 0xA5, size);
  CHECK(korsak_notify(KORSAK_EVENT_SUSPEND, 1000) == KORSAK_OK);
  CHECK(all_zero(block, size));
  CHECK(korsak_notify(KORSAK_EVENT_RESUME, 0) == KORSAK_OK);
  CHECK(korsak_free(block) == KORSAK_OK);
}

int main(void) {
  korsak_config config = {.on_quiesce = quiesce, .on_resume = resume};
  int unknown;
  void* out = &unknown;
  CHECK(korsak_capabilities() == 0);
  CHECK(korsak_last_sanitize() == KORSAK_SANITIZE_NONE);
  CHECK(korsak_free(NULL) == KORSAK_OK);
  CHECK(korsak_alloc(1, &out) == KORSAK_ERR_STATE && out == NULL);
  CHECK(korsak_shutdown() == KORSAK_ERR_STATE);
  CHECK(korsak_init(NULL) == KORSAK_ERR_INVALID);
  korsak_config invalid = config;
  invalid.on_quiesce = NULL;
  CHECK(korsak_init(&invalid) == KORSAK_ERR_INVALID);
  invalid = config;
  invalid.on_resume = NULL;
  CHECK(korsak_init(&invalid) == KORSAK_ERR_INVALID);
  invalid = config;
  invalid.flags = 1;
  CHECK(korsak_init(&invalid) == KORSAK_ERR_INVALID);
  invalid = config;
  invalid.required_caps = UINT32_C(1) << 31;
  CHECK(korsak_init(&invalid) == KORSAK_ERR_INVALID);

  config.required_caps = KORSAK_CAP_NODUMP;
  CHECK(korsak_init(&config) == KORSAK_ERR_UNSUPPORTED);
  config.required_caps = KORSAK_CAP_SUSPEND_DELAY;
  CHECK(korsak_init(&config) == KORSAK_ERR_UNSUPPORTED);
  CHECK(korsak_capabilities() == 0);
  config.required_caps = KORSAK_CAP_LOCK;
  CHECK(korsak_init(&config) == KORSAK_OK);
  CHECK(korsak_init(&config) == KORSAK_ERR_STATE);
  uint32_t caps = korsak_capabilities();
  CHECK((caps & KORSAK_CAP_LOCK) &&
        (caps & ~(KORSAK_CAP_LOCK | KORSAK_CAP_POWER_EVENTS)) == 0);
  CHECK(korsak_last_sanitize() == KORSAK_SANITIZE_NONE);
  CHECK(korsak_alloc(0, &out) == KORSAK_ERR_INVALID && out == NULL);
  CHECK(korsak_alloc(1, NULL) == KORSAK_ERR_INVALID);
  CHECK(korsak_alloc(SIZE_MAX, &out) == KORSAK_ERR_NOMEM && out == NULL);
  CHECK(korsak_free(&unknown) == KORSAK_ERR_INVALID);

  void* block = dirty_allocation();
  CHECK(korsak_free((unsigned char*)block + 1) == KORSAK_ERR_INVALID);
  CHECK(korsak_free(block) == KORSAK_OK);
  CHECK(korsak_free(block) == KORSAK_ERR_INVALID);
#ifdef KORSAK_WRAP_VIRTUAL_FREE
  CHECK(g_release_count == 1);
#endif
  test_concurrent_alloc_free();
  (void)dirty_allocation();
  CHECK(korsak_shutdown() == KORSAK_OK);
#ifdef KORSAK_WRAP_VIRTUAL_FREE
  CHECK(g_release_count == 2);
  g_fail_probe_release = true;
  CHECK(korsak_init(&config) == KORSAK_ERR_BACKEND);
  CHECK(g_observed != NULL && korsak_capabilities() == 0);
#endif
  CHECK(korsak_capabilities() == 0);
  config.on_quiesce = accept_quiesce;
  CHECK(korsak_init(&config) == KORSAK_OK);
  CHECK(korsak_last_sanitize() == KORSAK_SANITIZE_NONE);
  test_multipage_wipe();
  CHECK(korsak_shutdown() == KORSAK_OK);

#ifdef KORSAK_WRAP_VIRTUAL_FREE
  CHECK(g_observed == NULL && g_release_count == 3);
#endif

  const char* unknown_description = korsak_strerror((korsak_status)999);
  CHECK(unknown_description && *unknown_description);
  for (int code = KORSAK_OK; code <= KORSAK_ERR_QUIESCE_REFUSED; ++code) {
    const char* description = korsak_strerror((korsak_status)code);
    CHECK(description && *description);
    CHECK(strcmp(description, unknown_description) != 0);
  }
  puts("Windows unit tests passed");
  return EXIT_SUCCESS;
}
