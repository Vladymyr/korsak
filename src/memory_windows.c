#include "internal.h"

#include <windows.h>

static korsak_status map_pages(size_t size, struct korsak_block* block) {
  SYSTEM_INFO system;
  GetSystemInfo(&system);
  size_t page = system.dwPageSize;
  size_t remainder = size % page;
  size_t padding = remainder == 0 ? 0 : page - remainder;
  if (size > SIZE_MAX - padding) {
    return KORSAK_ERR_NOMEM;
  }

  size_t length = size + padding;
  void* base =
      VirtualAlloc(NULL, length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!base) {
    return KORSAK_ERR_NOMEM;
  }
  block->base = base;
  block->map_len = length;
  return KORSAK_OK;
}

korsak_status korsak_mem_map(size_t size, struct korsak_block* block) {
  korsak_status status = map_pages(size, block);
  if (status != KORSAK_OK) {
    return status;
  }
  /* A working-set quota failure is a lock failure. Leave the host
   * process's working-set policy under the application's control. */
  return VirtualLock(block->base, block->map_len) ? KORSAK_OK : KORSAK_ERR_LOCK;
}

uint32_t korsak_mem_probe(void) {
  struct korsak_block block = {0};
  korsak_status status = korsak_mem_map(1, &block);
  if (block.base) {
    (void)korsak_mem_unmap(&block);
  }
  return status == KORSAK_OK ? KORSAK_CAP_LOCK : 0;
}

void korsak_mem_zero(const struct korsak_block* block) {
  SecureZeroMemory(block->base, block->map_len);
}

bool korsak_mem_unmap(const struct korsak_block* block) {
  /* Releasing the reservation also unlocks the pages. */
  return VirtualFree(block->base, 0, MEM_RELEASE) != 0;
}
