#ifndef AURALITE_ARCH_X86_64_MPROTECT_H
#define AURALITE_ARCH_X86_64_MPROTECT_H

#include <stdint.h>
#include "kernel/mm/vma.h"

/* Caller must hold the owning address-space vma_lock. */
int  mprotect_update_vma_range(vma_t **list_head,
                               uint64_t addr,
                               uint64_t len,
                               uint64_t prot);

/* Caller must hold vma_lock and pass the resulting VMA list. */
void mprotect_remap_present_pages(vma_t *list,
                                  uint64_t addr,
                                  uint64_t len,
                                  uint64_t prot);

#endif /* AURALITE_ARCH_X86_64_MPROTECT_H */
