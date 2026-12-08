/* aspace.h — reference-counted user address-space object.
 *
 * The object is the sole owner of its PML4 root and address-space-wide
 * metadata.  G1b.3 removes the TCB's duplicate PML4 mirror: all runtime
 * consumers obtain the root from this object.
 */
#ifndef AURALITE_MM_ASPACE_H
#define AURALITE_MM_ASPACE_H

#include <stdint.h>
#include "kernel/lib/spinlock.h"

struct vma;
struct shm_attach;

typedef struct address_space {
    uint64_t pml4_phys;              /* physical PML4 root; never zero */
    uint32_t refs;                   /* TCB / transient owners */

    /* Address-space-wide metadata.  All VMA-list edits and VA reservations
     * must be serialized by vma_lock. */
    spinlock_t vma_lock;
    struct vma *vma_list;
    uint64_t mmap_next;

    /* SysV SHM attachments are address-space-owned.  sysv_lock protects
     * this list; each entry represents one mapping in this address space. */
    struct shm_attach *shm_attachments;
} address_space_t;

/* Low-level initializer for fresh caller-owned storage (also used by host
 * unit tests).  pml4_phys must be nonzero and page-aligned.  The initialized
 * object starts with one reference; caller retains responsibility for storage. */
int address_space_init(address_space_t *as, uint64_t pml4_phys);

/* Runtime constructor/destructor.  The constructor allocates the object and
 * transfers its initial reference to the first TCB.  Every TCB sharing this
 * address space takes one additional reference.  The last release destroys
 * user page tables, VMA backing references, and object storage.  Returns the
 * number of page-table/data frames reclaimed; refs_after is optional. */
address_space_t *address_space_create(uint64_t pml4_phys);
uint64_t address_space_release(address_space_t *as, uint32_t *refs_after);

/* Acquire a reference.  Returns 0 on success, -1 for NULL, dead, or saturated
 * objects.  The caller must already hold a reference while acquiring another. */
int address_space_get(address_space_t *as);

/* Low-level reference drop for unit tests.  Runtime owners must use
 * address_space_release(), which also destroys the object on the final put. */
int address_space_put(address_space_t *as);

/* Atomically drop a reference and snapshot the resulting count.  This avoids
 * a racy second read when another CPU may perform the final release. */
int address_space_put_snapshot(address_space_t *as, uint32_t *refs_after);

/* Diagnostic snapshot.  Returns zero for NULL. */
uint32_t address_space_refs(const address_space_t *as);

/* Object-based diagnostics retained for the boot accounting line/tests. */
uint64_t aspace_shared_spaces(void);
uint64_t aspace_untracked_puts(void); /* always zero: no PML4-keyed ref table */
uint64_t aspace_last_puts(void);
uint64_t aspace_double_puts(void);
uint64_t aspace_live_spaces(void);
void     aspace_reset(void);          /* test helper; requires no live objects */

#endif /* AURALITE_MM_ASPACE_H */
