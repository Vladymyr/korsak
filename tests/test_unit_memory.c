/*
 * test_unit_memory.c — Unit tests for secure allocation, alignment, zero-fill,
 * invalid/double free, /proc/self/smaps Locked + VmFlags(dd), RLIMIT_MEMLOCK
 * exhaustion, fork() child handling, and concurrent alloc/free stress.
 */
#define _DEFAULT_SOURCE 1 /* MADV_WIPEONFORK */
#include "korsak.h"
#include "test_util.h"

#include <sys/mman.h>

#include <ctype.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define KORSAK_TEST_UNDER_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define KORSAK_TEST_UNDER_SANITIZER 1
#else
#define KORSAK_TEST_UNDER_SANITIZER 0
#endif
#else
#define KORSAK_TEST_UNDER_SANITIZER 0
#endif

static bool dummy_quiesce(void* user, uint32_t timeout_ms) {
  (void)user;
  (void)timeout_ms;
  return true;
}

static void dummy_resume(void* user, korsak_sanitize_result result) {
  (void)user;
  (void)result;
}

static korsak_config make_cfg(void) {
  korsak_config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.on_quiesce = dummy_quiesce;
  cfg.on_resume = dummy_resume;
  return cfg;
}

static size_t get_page_size(void) {
  long ps = sysconf(_SC_PAGESIZE);
  TEST_ASSERT(ps > 0);
  return (size_t)ps;
}

static bool running_under_valgrind(void) {
  const char* lp = getenv("LD_PRELOAD");
  return (lp != NULL && strstr(lp, "vgpreload") != NULL);
}

static void test_alloc_edge_cases_and_properties(void) {
  size_t pagesize = get_page_size();
  korsak_config cfg = make_cfg();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  /* Invalid arguments. */
  void* p = (void*)(uintptr_t)0xdeadbeefu;
  TEST_ASSERT_STATUS(korsak_alloc(0u, &p), KORSAK_ERR_INVALID);
  TEST_ASSERT(p == NULL);

  TEST_ASSERT_STATUS(korsak_alloc(64u, NULL), KORSAK_ERR_INVALID);

  /* Overflowing sizes (page rounding must overflow-check -> ERR_NOMEM). */
  size_t overflow_sizes[] = {
      SIZE_MAX,
      SIZE_MAX - 1u,
      SIZE_MAX - (pagesize - 1u),
      SIZE_MAX - pagesize + 2u,
  };
  for (size_t i = 0; i < sizeof(overflow_sizes) / sizeof(overflow_sizes[0]);
       i++) {
    p = (void*)(uintptr_t)0x1234u;
    TEST_ASSERT_STATUS(korsak_alloc(overflow_sizes[i], &p), KORSAK_ERR_NOMEM);
    TEST_ASSERT(p == NULL);
  }

  /* Valid sizes: page-aligned, zero-filled, writable, freeable. */
  size_t valid_sizes[] = {1u,
                          7u,
                          16u,
                          64u,
                          pagesize - 1u,
                          pagesize,
                          pagesize + 1u,
                          pagesize * 4u,
                          65536u,
                          256u * 1024u};
  for (size_t i = 0; i < sizeof(valid_sizes) / sizeof(valid_sizes[0]); i++) {
    size_t sz = valid_sizes[i];
    p = NULL;
    TEST_ASSERT_STATUS(korsak_alloc(sz, &p), KORSAK_OK);
    TEST_ASSERT(p != NULL);
    TEST_ASSERT_MSG(((uintptr_t)p % pagesize) == 0u,
                    "pointer %p not aligned to %zu", p, pagesize);
    TEST_ASSERT_MSG(test_is_all_zero(p, sz),
                    "allocation of size %zu was not zero-filled", sz);

    test_fill_pattern(p, sz, (uint8_t)(i + 1u));
    TEST_ASSERT(test_check_pattern(p, sz, (uint8_t)(i + 1u)));

    TEST_ASSERT_STATUS(korsak_free(p), KORSAK_OK);
  }

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void test_free_invalid_and_double(void) {
  korsak_config cfg = make_cfg();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  /* NULL is a no-op returning KORSAK_OK. */
  TEST_ASSERT_STATUS(korsak_free(NULL), KORSAK_OK);

  /* Stack pointer. */
  char stack_buf[32];
  memset(stack_buf, 0x5A, sizeof(stack_buf));
  TEST_ASSERT_STATUS(korsak_free(stack_buf), KORSAK_ERR_INVALID);
  TEST_ASSERT(stack_buf[0] == 0x5A);

  /* malloc pointer. */
  void* heap_buf = malloc(128u);
  TEST_ASSERT(heap_buf != NULL);
  memset(heap_buf, 0x3C, 128u);
  TEST_ASSERT_STATUS(korsak_free(heap_buf), KORSAK_ERR_INVALID);
  TEST_ASSERT(((unsigned char*)heap_buf)[0] == 0x3C);
  free(heap_buf);

  /* Unmapped bogus address: must not be dereferenced. */
  TEST_ASSERT_STATUS(korsak_free((void*)(uintptr_t)0x0000deadbeef0000ULL),
                     KORSAK_ERR_INVALID);

  /* Valid allocation: interior pointer rejected, double free rejected. */
  void* p = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(256u, &p), KORSAK_OK);
  TEST_ASSERT(p != NULL);
  TEST_ASSERT_STATUS(korsak_free((char*)p + 1), KORSAK_ERR_INVALID);
  TEST_ASSERT_STATUS(korsak_free((char*)p + 64), KORSAK_ERR_INVALID);
  TEST_ASSERT_STATUS(korsak_free(p), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_free(p), KORSAK_ERR_INVALID);

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

struct smaps_info {
  bool found;
  unsigned long locked_kb;
  bool has_dd_flag, wipe;
};

static bool line_has_token(const char* s, const char* tok) {
  size_t tlen = strlen(tok);
  while (*s != '\0') {
    while (*s != '\0' && isspace((unsigned char)*s)) {
      s++;
    }
    const char* start = s;
    while (*s != '\0' && !isspace((unsigned char)*s)) {
      s++;
    }
    if ((size_t)(s - start) == tlen && memcmp(start, tok, tlen) == 0) {
      return true;
    }
  }
  return false;
}

static struct smaps_info inspect_smaps_for_addr(uintptr_t addr) {
  struct smaps_info info;
  memset(&info, 0, sizeof(info));

  FILE* f = fopen("/proc/self/smaps", "r");
  TEST_ASSERT_MSG(f != NULL, "failed to open /proc/self/smaps: %s",
                  strerror(errno));

  char line[512];
  bool in_target = false;
  while (fgets(line, sizeof(line), f) != NULL) {
    unsigned long long start = 0, end = 0;
    char perms[8];
    if (sscanf(line, "%llx-%llx %7s", &start, &end, perms) == 3 &&
        strchr(line, '-') != NULL && line[0] != ' ') {
      if (in_target) {
        break;
      }
      if ((uintptr_t)start <= addr && addr < (uintptr_t)end) {
        in_target = true;
        info.found = true;
      }
      continue;
    }
    if (!in_target) {
      continue;
    }
    if (strncmp(line, "Locked:", 7u) == 0) {
      unsigned long kb = 0;
      if (sscanf(line + 7, "%lu", &kb) == 1) {
        info.locked_kb = kb;
      }
    } else if (strncmp(line, "VmFlags:", 8u) == 0) {
      info.wipe = line_has_token(line + 8, "wf");
      if (line_has_token(line + 8, "dd")) {
        info.has_dd_flag = true;
      }
    }
  }

  fclose(f);
  return info;
}

static void test_smaps_locked_and_nodump(void) {
  if (running_under_valgrind()) {
    printf("  [SKIP] /proc/self/smaps Locked/VmFlags check under Valgrind\n");
    return;
  }

  size_t pagesize = get_page_size();
  korsak_config cfg = make_cfg();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  size_t alloc_sz = pagesize * 2u;
  void* p = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(alloc_sz, &p), KORSAK_OK);
  TEST_ASSERT(p != NULL);
  test_fill_pattern(p, alloc_sz, 0x42u);

  struct smaps_info info = inspect_smaps_for_addr((uintptr_t)p);
  TEST_ASSERT_MSG(info.found, "allocation VMA %p not found in /proc/self/smaps",
                  p);
#if !KORSAK_TEST_UNDER_SANITIZER
  unsigned long expected_kb = (unsigned long)(alloc_sz / 1024u);
  TEST_ASSERT_MSG(info.locked_kb >= expected_kb,
                  "Locked: %lu kB < expected %lu kB", info.locked_kb,
                  expected_kb);
#else
  printf(
      "  [NOTE] skipping Locked: kB check under sanitizer (libsanitizer stubs "
      "mlock)\n");
#endif
#ifdef MADV_WIPEONFORK
  if (madvise(p, alloc_sz, MADV_WIPEONFORK) == 0) TEST_ASSERT(info.wipe);
#endif
  TEST_ASSERT_MSG(info.has_dd_flag,
                  "VmFlags missing 'dd' (MADV_DONTDUMP) for %p", p);

  TEST_ASSERT_STATUS(korsak_free(p), KORSAK_OK);

  /* After free, the mapping should be unmapped. */
  struct smaps_info after = inspect_smaps_for_addr((uintptr_t)p);
  TEST_ASSERT_MSG(!after.found, "VMA %p still present after korsak_free", p);

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

#if !KORSAK_TEST_UNDER_SANITIZER
static size_t count_proc_maps_lines(void) {
  FILE* f = fopen("/proc/self/maps", "r");
  TEST_ASSERT(f != NULL);
  size_t n = 0;
  char line[512];
  while (fgets(line, sizeof(line), f) != NULL) {
    n++;
  }
  fclose(f);
  return n;
}
#endif

static void test_rlimit_memlock_exhaustion(void) {
#if KORSAK_TEST_UNDER_SANITIZER
  printf(
      "  [SKIP] RLIMIT_MEMLOCK test skipped under sanitizer (libsanitizer "
      "stubs mlock)\n");
  return;
#else
  if (geteuid() == 0) {
    printf("  [SKIP] RLIMIT_MEMLOCK test skipped as root (CAP_IPC_LOCK)\n");
    return;
  }
  if (running_under_valgrind()) {
    printf("  [SKIP] RLIMIT_MEMLOCK subprocess test skipped under Valgrind\n");
    return;
  }

  size_t pagesize = get_page_size();

  /* Subcase 1: init succeeds, then lower RLIMIT_MEMLOCK -> alloc fails with
   * KORSAK_ERR_LOCK and leaks no mappings. */
  pid_t pid = fork();
  TEST_ASSERT(pid >= 0);
  if (pid == 0) {
    korsak_config cfg = make_cfg();
    if (korsak_init(&cfg) != KORSAK_OK) {
      _exit(10);
    }

    struct rlimit rl;
    rl.rlim_cur = (rlim_t)pagesize;
    rl.rlim_max = (rlim_t)pagesize;
    if (setrlimit(RLIMIT_MEMLOCK, &rl) != 0) {
      _exit(11);
    }

    /* Warm up fopen/stdio before counting maps. */
    size_t maps_before = count_proc_maps_lines();

    for (int i = 0; i < 8; i++) {
      void* p = (void*)(uintptr_t)0xbeefu;
      korsak_status st = korsak_alloc(pagesize * 16u, &p);
      if (st != KORSAK_ERR_LOCK || p != NULL) {
        fprintf(stderr, "child: expected ERR_LOCK+NULL, got %d (%s), p=%p\n",
                (int)st, korsak_strerror(st), p);
        _exit(12);
      }
    }

    size_t maps_after = count_proc_maps_lines();
    /* Allow zero growth (strict rollback of mmap on mlock failure). */
    if (maps_after > maps_before) {
      fprintf(stderr, "child: mapping leak detected (%zu -> %zu)\n",
              maps_before, maps_after);
      _exit(13);
    }

    /* Under MCL_FUTURE, mmap reports the same limit before mlock can. */
    void* p = (void*)(uintptr_t)0xbeefu;
    if (mlockall(MCL_FUTURE) != 0) {
      _exit(15);
    }
    korsak_status st = korsak_alloc(pagesize * 16u, &p);
    if (munlockall() != 0 || st != KORSAK_ERR_LOCK || p != NULL) {
      fprintf(stderr, "child: MCL_FUTURE gave %d (%s), p=%p\n", (int)st,
              korsak_strerror(st), p);
      _exit(16);
    }

    if (korsak_shutdown() != KORSAK_OK) {
      _exit(14);
    }
    _exit(0);
  }

  int status = 0;
  TEST_ASSERT(waitpid(pid, &status, 0) == pid);
  TEST_ASSERT_MSG(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                  "RLIMIT_MEMLOCK subcase 1 failed (status=0x%x, exit=%d)",
                  status, WIFEXITED(status) ? WEXITSTATUS(status) : -1);

  /* Subcase 2: RLIMIT_MEMLOCK=0 before init -> required_caps=LOCK fails with
   * ERR_UNSUPPORTED; init without required_caps clears CAP_LOCK and alloc
   * still fails with ERR_LOCK (never silently returns unlocked memory). */
  pid = fork();
  TEST_ASSERT(pid >= 0);
  if (pid == 0) {
    struct rlimit rl;
    rl.rlim_cur = 0;
    rl.rlim_max = 0;
    if (setrlimit(RLIMIT_MEMLOCK, &rl) != 0) {
      _exit(20);
    }

    korsak_config cfg = make_cfg();
    cfg.required_caps = KORSAK_CAP_LOCK;
    if (korsak_init(&cfg) != KORSAK_ERR_UNSUPPORTED) {
      _exit(21);
    }

    cfg.required_caps = 0u;
    if (korsak_init(&cfg) != KORSAK_OK) {
      _exit(22);
    }
    if ((korsak_capabilities() & KORSAK_CAP_LOCK) != 0u) {
      _exit(23);
    }
    void* p = (void*)(uintptr_t)0x1u;
    if (korsak_alloc(pagesize, &p) != KORSAK_ERR_LOCK || p != NULL) {
      _exit(24);
    }
    if (korsak_shutdown() != KORSAK_OK) {
      _exit(25);
    }
    _exit(0);
  }

  status = 0;
  TEST_ASSERT(waitpid(pid, &status, 0) == pid);
  TEST_ASSERT_MSG(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                  "RLIMIT_MEMLOCK subcase 2 failed (status=0x%x, exit=%d)",
                  status, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
#endif
}

enum injection { NORMAL, DENY_DUMP, SUSPEND, RESTART };
static enum injection action;
static void* rejected;
static bool reject_wipe;
static bool reject_discard, reject_remap, remapped;
static _Thread_local bool unmergeable, small_pages;
void* __real_mmap(void*, size_t, int, int, int, off_t);
__attribute__((used)) void* __wrap_mmap(void* base, size_t len, int prot,
                                        int flags, int fd, off_t offset) {
  if (flags & MAP_FIXED) {
    remapped = true;
    if (reject_remap) return MAP_FAILED;
  }
  return __real_mmap(base, len, prot, flags, fd, offset);
}

int __real_madvise(void*, size_t, int);
__attribute__((used)) int __wrap_madvise(void* addr, size_t len, int advice) {
#ifdef MADV_UNMERGEABLE
  if (advice == MADV_UNMERGEABLE) unmergeable = true;
#endif
#ifdef MADV_NOHUGEPAGE
  if (advice == MADV_NOHUGEPAGE) small_pages = true;
#endif
  if (advice == MADV_DONTDUMP && action != NORMAL) {
    enum injection current = action;
    action = NORMAL;
    rejected = addr;
    if (current == DENY_DUMP) {
      errno = EINVAL;
      return -1;
    }
    if (current == SUSPEND) {
      TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 0), KORSAK_OK);
    } else {
      korsak_config cfg = make_cfg();
      TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
      TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
    }
  }
#ifdef MADV_WIPEONFORK
  if (reject_wipe && advice == MADV_WIPEONFORK) {
    errno = EINVAL;
    return -1;
  }
#endif
  if (reject_discard && advice == MADV_DONTNEED) {
    errno = EINVAL;
    return -1;
  }
  return __real_madvise(addr, len, advice);
}

static void check_fork_child(void) {
  korsak_config cfg = make_cfg();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_SUSPEND, 0), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_notify(KORSAK_EVENT_RESUME, 0), KORSAK_OK);
  unmergeable = small_pages = false;
  void* parent_buf = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(4096u, &parent_buf), KORSAK_OK);
  TEST_ASSERT(parent_buf != NULL);
#ifdef MADV_UNMERGEABLE
  TEST_ASSERT(unmergeable);
#endif
#ifdef MADV_NOHUGEPAGE
  TEST_ASSERT(small_pages);
#endif
  test_fill_pattern(parent_buf, 4096u, 0x77u);

  pid_t pid = fork();
  TEST_ASSERT(pid >= 0);
  if (pid == 0) {
    if (reject_discard && !remapped) _exit(38);
    if (korsak_init(NULL) != KORSAK_ERR_STATE ||
        korsak_last_sanitize() != KORSAK_SANITIZE_NONE ||
        korsak_notify(KORSAK_EVENT_SUSPEND, 0) != KORSAK_ERR_STATE)
      _exit(37);
    if (korsak_free(NULL) != KORSAK_OK) {
      _exit(35);
    }
    void* cp = (void*)(uintptr_t)0x1234u;
    if (korsak_alloc(64u, &cp) != KORSAK_ERR_STATE || cp != NULL) {
      _exit(30);
    }
    if (korsak_free(parent_buf) != KORSAK_ERR_STATE) {
      _exit(31);
    }
    if (korsak_shutdown() != KORSAK_ERR_STATE) {
      _exit(32);
    }
    if (korsak_init(&cfg) != KORSAK_ERR_STATE) {
      _exit(33);
    }
    if (korsak_capabilities() != 0u) {
      _exit(34);
    }
    if (!test_is_all_zero(parent_buf, 4096u)) {
      _exit(36);
    }
    _exit(0);
  }

  int status = 0;
  TEST_ASSERT(waitpid(pid, &status, 0) == pid);
  TEST_ASSERT_MSG(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                  "fork child test failed (status=0x%x, exit=%d)", status,
                  WIFEXITED(status) ? WEXITSTATUS(status) : -1);

  /* Parent remains completely functional. */
  TEST_ASSERT(test_check_pattern(parent_buf, 4096u, 0x77u));
  void* parent_buf2 = NULL;
  TEST_ASSERT_STATUS(korsak_alloc(256u, &parent_buf2), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_free(parent_buf2), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_free(parent_buf), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void test_fork_child_returns_err_state(void) {
  check_fork_child();
  reject_wipe = true;
  check_fork_child();
  reject_discard = true;
  check_fork_child();
  reject_remap = true;
  check_fork_child();
  reject_remap = false;
  reject_discard = false;
  reject_wipe = false;
}

static void test_fork_after_shutdown(void) {
  korsak_config cfg = make_cfg();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);

  pid_t pid = fork();
  TEST_ASSERT(pid >= 0);
  if (pid == 0) {
    TEST_ASSERT_STATUS(korsak_free(NULL), KORSAK_OK);
    TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
    void* p = NULL;
    TEST_ASSERT_STATUS(korsak_alloc(64u, &p), KORSAK_OK);
    TEST_ASSERT(p != NULL);
    TEST_ASSERT(test_is_all_zero(p, 64u));
    test_fill_pattern(p, 64u, 0x31u);
    TEST_ASSERT_STATUS(korsak_free(p), KORSAK_OK);
    TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
    TEST_ASSERT_STATUS(korsak_free(NULL), KORSAK_OK);
    _exit(0);
  }

  int status;
  pid_t waited;
  do {
    waited = waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  TEST_ASSERT(waited == pid);
  TEST_ASSERT_MSG(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                  "fork after shutdown failed (status=0x%x)", status);
  TEST_ASSERT_EQ_U32(korsak_capabilities(), 0u);
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

struct stress_arg {
  int tid;
  int iters;
};

static void* stress_worker(void* arg) {
  struct stress_arg* a = (struct stress_arg*)arg;
  size_t sizes[4] = {32u, 4096u, 5000u, 16384u};

  for (int i = 0; i < a->iters; i++) {
    size_t sz = sizes[(size_t)(i + a->tid) % 4u];
    void* p = NULL;
    korsak_status st = korsak_alloc(sz, &p);
    TEST_ASSERT_STATUS(st, KORSAK_OK);
    TEST_ASSERT(p != NULL);
    TEST_ASSERT(test_is_all_zero(p, sz));

    uint8_t seed = (uint8_t)((a->tid * 17 + i) & 0xff);
    test_fill_pattern(p, sz, seed);
    TEST_ASSERT(test_check_pattern(p, sz, seed));

    (void)korsak_capabilities();
    (void)korsak_last_sanitize();

    TEST_ASSERT_STATUS(korsak_free(p), KORSAK_OK);
    if ((i % 16) == 0) {
      TEST_ASSERT_STATUS(korsak_free(NULL), KORSAK_OK);
    }
  }
  return NULL;
}

static void test_concurrent_alloc_free_stress(void) {
  enum { NTHREADS = 8, ITERS = 100 };
  korsak_config cfg = make_cfg();
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);

  pthread_t threads[NTHREADS];
  struct stress_arg args[NTHREADS];
  for (int i = 0; i < NTHREADS; i++) {
    args[i].tid = i;
    args[i].iters = ITERS;
    TEST_ASSERT(pthread_create(&threads[i], NULL, stress_worker, &args[i]) ==
                0);
  }
  for (int i = 0; i < NTHREADS; i++) {
    TEST_ASSERT(pthread_join(threads[i], NULL) == 0);
  }

  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void test_nodump_probe(void) {
  korsak_config cfg = make_cfg();
  cfg.required_caps = KORSAK_CAP_NODUMP;
  action = DENY_DUMP;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_ERR_UNSUPPORTED);
  TEST_ASSERT(action == NORMAL);
  cfg.required_caps = 0;
  action = DENY_DUMP;
  TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
  TEST_ASSERT(!(korsak_capabilities() & KORSAK_CAP_NODUMP));
  TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
}

static void test_mapping_rollback(void) {
  korsak_config cfg = make_cfg();
  const korsak_status errors[] = {KORSAK_OK, KORSAK_ERR_NODUMP,
                                  KORSAK_ERR_SUSPENDING, KORSAK_ERR_STATE};
  for (enum injection mode = DENY_DUMP; mode <= RESTART; mode++) {
    TEST_ASSERT_STATUS(korsak_init(&cfg), KORSAK_OK);
    action = mode;
    void* out;
    TEST_ASSERT_STATUS(korsak_alloc(64, &out), errors[mode]);
    TEST_ASSERT(action == NORMAL && out == NULL);
    if (!running_under_valgrind())
      TEST_ASSERT(!inspect_smaps_for_addr((uintptr_t)rejected).found);
    TEST_ASSERT_STATUS(korsak_shutdown(), KORSAK_OK);
  }
}

int main(void) {
  test_run("rlimit_memlock_exhaustion", test_rlimit_memlock_exhaustion);
  test_run("alloc_edge_cases_and_properties",
           test_alloc_edge_cases_and_properties);
  test_run("free_invalid_and_double", test_free_invalid_and_double);
  test_run("smaps_locked_and_nodump", test_smaps_locked_and_nodump);
  test_run("fork_child_returns_err_state", test_fork_child_returns_err_state);
  test_run("nodump_probe", test_nodump_probe);
  test_run("mapping_rollback", test_mapping_rollback);
  test_run("fork_after_shutdown", test_fork_after_shutdown);
  test_run("concurrent_alloc_free_stress", test_concurrent_alloc_free_stress);
  return 0;
}
