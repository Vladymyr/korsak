/*
 * test_unit_zeroize.c — Security test verifying compiler-resistant zeroization
 * on korsak_free() and korsak_shutdown(), designed to survive -O3 -flto.
 *
 * Linked with --wrap=munmap against korsak_static, this test intercepts
 * munmap() right before the kernel
 * unmaps the pages and inspects every byte through a volatile alias pointer to
 * prove the compiler/LTO did not elide zeroization before munmap().
 */
#include "korsak.h"
#include "test_util.h"

#include <pthread.h>
#include <unistd.h>

static bool dummy_quiesce(void* user, uint32_t timeout_ms) {
  (void)user;
  (void)timeout_ms;
  return true;
}

static void dummy_resume(void* user, korsak_sanitize_result result) {
  (void)user;
  (void)result;
}

extern int __real_munmap(void* addr, size_t len);

enum { MAX_WATCH = 16 };

struct watch_entry {
  void* addr;
  size_t map_len;
  bool active;
  bool verified;
  bool all_zero;
};

static pthread_mutex_t g_watch_mu = PTHREAD_MUTEX_INITIALIZER;
static struct watch_entry g_watch[MAX_WATCH];
static bool fail_probe;
static void* failed_mapping;

static void watch_reset(void) {
  pthread_mutex_lock(&g_watch_mu);
  memset(g_watch, 0, sizeof(g_watch));
  pthread_mutex_unlock(&g_watch_mu);
}

static size_t watch_add(void* addr, size_t size) {
  long page_size = sysconf(_SC_PAGESIZE);
  TEST_ASSERT(page_size > 0);
  size_t page = (size_t)page_size;
  size_t map_len = ((size + page - 1u) / page) * page;

  /* White-box check of the actual mmap extent, including page padding. */
  test_fill_pattern(addr, map_len, 0xA1u);
  pthread_mutex_lock(&g_watch_mu);
  for (size_t i = 0; i < MAX_WATCH; i++) {
    if (!g_watch[i].active) {
      g_watch[i].addr = addr;
      g_watch[i].map_len = map_len;
      g_watch[i].active = true;
      g_watch[i].verified = false;
      g_watch[i].all_zero = false;
      pthread_mutex_unlock(&g_watch_mu);
      return i;
    }
  }
  pthread_mutex_unlock(&g_watch_mu);
  TEST_FAIL("watch table full");
}

static void watch_assert_zeroed(size_t idx) {
  pthread_mutex_lock(&g_watch_mu);
  bool verified = g_watch[idx].verified;
  bool all_zero = g_watch[idx].all_zero;
  pthread_mutex_unlock(&g_watch_mu);

  TEST_ASSERT_MSG(verified, "munmap was not observed for watched slot %zu",
                  idx);
  TEST_ASSERT_MSG(
      all_zero,
      "ZEROIZATION ELIDED: non-zero secret bytes observed in memory "
      "immediately before munmap() on slot %zu",
      idx);
}

__attribute__((used)) int __wrap_munmap(void* addr, size_t len) {
  pthread_mutex_lock(&g_watch_mu);
  if (fail_probe) {
    fail_probe = false;
    failed_mapping = addr;
    pthread_mutex_unlock(&g_watch_mu);
    return -1;
  }
  if (addr == failed_mapping) {
    failed_mapping = NULL;
  }
  for (size_t i = 0; i < MAX_WATCH; i++) {
    if (g_watch[i].active && !g_watch[i].verified && g_watch[i].addr == addr) {
      TEST_ASSERT_EQ_SIZE(len, g_watch[i].map_len);
      g_watch[i].verified = true;
      g_watch[i].all_zero = test_is_all_zero(addr, len);
      break;
    }
  }
  pthread_mutex_unlock(&g_watch_mu);
  return __real_munmap(addr, len);
}

static void test_zeroize_on_free_and_shutdown(void) {
  korsak_config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.on_quiesce = dummy_quiesce;
  cfg.on_resume = dummy_resume;

  fail_probe = true;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_BACKEND);
  TEST_ASSERT(failed_mapping != NULL);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  watch_reset();

  /* 1. Verify korsak_free() zeroizes across small and multi-page buffers. */
  size_t free_sizes[3] = {64u, 4096u, 32768u};
  for (size_t i = 0; i < 3u; i++) {
    void* p = NULL;
    TEST_ASSERT_STATUS(korsak_alloc(free_sizes[i], &p), KORSAK_OK);
    TEST_ASSERT(p != NULL);
    size_t slot = watch_add(p, free_sizes[i]);
    TEST_ASSERT_STATUS(korsak_free(p), KORSAK_OK);
    watch_assert_zeroed(slot);
  }

  /* 2. Verify korsak_shutdown() zeroizes all remaining allocations. */
  void* rem1 = NULL;
  void* rem2 = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(512u, &rem1), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_alloc(16384u, &rem2), KORSAK_OK);
  size_t s1 = watch_add(rem1, 512u);
  size_t s2 = watch_add(rem2, 16384u);

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);

  TEST_ASSERT(failed_mapping == NULL);
  watch_assert_zeroed(s1);
  watch_assert_zeroed(s2);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_alloc(64, &rem1), KORSAK_OK);
  test_fill_pattern(rem1, 64, 5);
  fail_probe = true;
  TEST_ASSERT_STATUS(korsak_free(rem1), KORSAK_ERR_BACKEND);
  TEST_ASSERT(test_is_all_zero(rem1, 64));
  TEST_ASSERT_STATUS(korsak_free(rem1), KORSAK_ERR_INVALID);
  fail_probe = true;
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_ERR_BACKEND);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  TEST_ASSERT(!failed_mapping);
}

int main(void) {
  test_run("zeroize_on_free_and_shutdown", test_zeroize_on_free_and_shutdown);
  return 0;
}
