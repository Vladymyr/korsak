#ifndef KORSAK_SRC_INTERNAL_H_
#define KORSAK_SRC_INTERNAL_H_

#include "korsak.h"

struct korsak_block {
  void* base;
  size_t map_len;
  struct korsak_block* next;
#ifndef _WIN32
  bool wipe_on_fork;
#endif
};

korsak_status korsak_mem_map(size_t size, struct korsak_block* block);
void korsak_mem_zero(const struct korsak_block* block);
bool korsak_mem_unmap(const struct korsak_block* block);

/* Start/stop are serialized by the core. An unavailable notification source
 * leaves POWER_EVENTS clear; false from start means a backend setup error. */
bool korsak_power_start(void);
bool korsak_power_stop(void);
void korsak_power_set_events(bool available);
void korsak_power_prepare(uint64_t delay_usec, uint64_t start_mono, bool wake);
bool korsak_power_resume(void);

#ifndef _WIN32
uint32_t korsak_mem_probe(struct korsak_block* block);
bool korsak_owner_changed(const char* current, const char* name,
                          const char* old_owner, const char* new_owner);
bool korsak_power_ready(void);
bool korsak_power_stopping(void);
void korsak_power_set_inhibitor(int fd);
/* Defer reports until the backend finishes a multi-step capability update. */
void korsak_power_set_updating(bool updating);
void korsak_power_report(void);
void korsak_power_inhibit_begin(void);
void korsak_power_inhibit_end(void);
void korsak_power_lost(void);
#endif

#endif  // KORSAK_SRC_INTERNAL_H_
