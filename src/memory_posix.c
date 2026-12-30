#include "internal.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static korsak_status map_pages(size_t size, struct korsak_block* block) {
  long page_size = sysconf(_SC_PAGESIZE);
  if (page_size <= 0) {
    return KORSAK_ERR_BACKEND;
  }

  size_t page = (size_t)page_size;
  size_t remainder = size % page;
  size_t padding = remainder == 0 ? 0 : page - remainder;
  if (size > SIZE_MAX - padding) {
    return KORSAK_ERR_NOMEM;
  }

  size_t length = size + padding;
  void* base = mmap(NULL, length, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (base == MAP_FAILED) {
    /* After mlockall(MCL_FUTURE), mmap itself enforces RLIMIT_MEMLOCK. */
    return errno == EAGAIN ? KORSAK_ERR_LOCK : KORSAK_ERR_NOMEM;
  }
  block->base = base;
  block->map_len = length;
  return base != NULL ? KORSAK_OK : KORSAK_ERR_NOMEM;
}

korsak_status korsak_mem_map(size_t size, struct korsak_block* block) {
  korsak_status status = map_pages(size, block);
  if (status != KORSAK_OK) {
    return status;
  }
#ifdef MADV_UNMERGEABLE
  (void)madvise(block->base, block->map_len, MADV_UNMERGEABLE);
#endif
#ifdef MADV_NOHUGEPAGE
  (void)madvise(block->base, block->map_len, MADV_NOHUGEPAGE);
#endif
  if (madvise(block->base, block->map_len, MADV_DONTDUMP) != 0) {
    return KORSAK_ERR_NODUMP;
  }
#ifdef MADV_WIPEONFORK
  block->wipe_on_fork =
      madvise(block->base, block->map_len, MADV_WIPEONFORK) == 0;
#endif
  if (mlock(block->base, block->map_len) != 0) {
    return KORSAK_ERR_LOCK;
  }
  return KORSAK_OK;
}

uint32_t korsak_mem_probe(struct korsak_block* block) {
  uint32_t caps = 0;
  if (map_pages(1, block) == KORSAK_OK) {
    if (madvise(block->base, block->map_len, MADV_DONTDUMP) == 0) {
      caps |= KORSAK_CAP_NODUMP;
    }
    if (mlock(block->base, block->map_len) == 0) {
      caps |= KORSAK_CAP_LOCK;
    }
  }
  return caps;
}

void korsak_mem_zero(const struct korsak_block* block) {
#ifdef KORSAK_HAVE_EXPLICIT_BZERO
  explicit_bzero(block->base, block->map_len);
#else
  /* The asm takes the pointer as an input and clobbers memory, so the
   * compiler must assume the zeroed bytes are read and cannot drop the
   * memset, even under LTO (a volatile function pointer alone is not
   * guaranteed by the C standard to be called). */
  memset(block->base, 0, block->map_len);
  __asm__ __volatile__("" : : "r"(block->base) : "memory");
#endif
}

bool korsak_mem_unmap(const struct korsak_block* block) {
  return munmap(block->base, block->map_len) == 0;
}
