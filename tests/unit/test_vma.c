#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../../kernel/mm/slab.h"
#include "../../kernel/mm/vma.h"
#include "../../kernel/lib/spinlock.h"

static int fail_after = -1;
static int alloc_count = 0;

slab_cache_t *slab_create(const char *name, uint64_t object_size, uint64_t align) {
    (void)name; (void)object_size; (void)align;
    return (slab_cache_t *)1;
}

void *slab_alloc(slab_cache_t *cache) {
    (void)cache;
    if (fail_after >= 0 && alloc_count >= fail_after) return NULL;
    alloc_count++;
    return calloc(1, sizeof(vma_t));
}

void slab_free(slab_cache_t *cache, void *ptr) {
    (void)cache;
    free(ptr);
}

uint64_t page_cache_get(struct ofd *file, uint64_t offset) { (void)file; (void)offset; return 0; }
void page_cache_put(struct ofd *file, uint64_t offset, uint64_t phys) { (void)file; (void)offset; (void)phys; }
int page_cache_get_or_alloc(struct ofd *file, uint64_t offset, uint64_t *phys_out,
                            void (*fill_fn)(uint64_t phys, void *arg), void *fill_arg) {
    (void)file; (void)offset; (void)phys_out; (void)fill_fn; (void)fill_arg; return -1;
}
uint64_t pmm_alloc_frame(void) { return 0; }
int pmm_inc_frame_ref(uint64_t phys) { (void)phys; return 0; }
int64_t vfs_read_at_phys(struct ofd *ofd, uint64_t off, uint64_t phys, uint64_t len) {
    (void)ofd; (void)off; (void)phys; (void)len; return 0;
}
void vfs_ofd_get(struct ofd *o) { if (o) o->refcount++; }
void vfs_ofd_put(struct ofd *o) { if (o) o->refcount--; }
static struct ofd fake_ofd;
uint64_t boot_get_hhdm_offset(void) { return 0; }
void paging_map(uint64_t virt, uint64_t phys, uint64_t flags) { (void)virt; (void)phys; (void)flags; }
uint64_t paging_get_phys(uint64_t virt) {
    (void)virt;
    return 0;
}
void kprintf(const char *fmt, ...) { (void)fmt; }
void spinlock_init(spinlock_t *lock) { (void)lock; }
uint64_t spinlock_acquire_irqsave(spinlock_t *lock) { (void)lock; return 0; }
void spinlock_release_irqrestore(spinlock_t *lock, uint64_t flags) { (void)lock; (void)flags; }
struct tcb *sched_current(void) { return NULL; }
/* Minimal backing-object refcounts let this host test verify that a partial
 * fork-style VMA clone can be rolled back without leaking file or SHMEM refs. */
static int fake_shmem_refs;
int shmem_valid(int shmid) { return shmid > 0; }

int shmem_get(int shmid) {
    if (!shmem_valid(shmid)) return -1;
    fake_shmem_refs++;
    return 0;
}

/* The page-fault paths are compiled from vma.c but are not exercised by
 * these metadata/lifetime tests. Supply inert host stubs for their backends. */
int shmem_get_or_alloc(int shmid, uint64_t offset, uint64_t *phys_out) {
    (void)shmid; (void)offset; (void)phys_out;
    return -1;
}

void pmm_free_frame(uint64_t phys) { (void)phys; }

int page_cache_mark_dirty(struct ofd *file, uint64_t offset) {
    (void)file; (void)offset;
    return 0;
}

int paging_map_if_absent(uint64_t virt, uint64_t phys, uint64_t flags) {
    (void)virt; (void)phys; (void)flags;
    return 0;
}

uint64_t paging_get_flags(uint64_t virt) { (void)virt; return 0; }
int paging_protect(uint64_t virt, uint64_t flags) {
    (void)virt; (void)flags;
    return 0;
}

void shmem_put(int shmid) {
    (void)shmid;
    assert(fake_shmem_refs > 0);
    fake_shmem_refs--;
}

uint64_t shmem_size(int shmid) {
    return shmem_valid(shmid) ? 0x100000 : 0;
}

#include "../../kernel/mm/vma.c"

static void free_list(vma_t *v) {
    vma_free_all(&v);
}

static void reset_alloc(void) {
    fail_after = -1;
    alloc_count = 0;
    vma_init();
}

static void test_split_middle_range(void) {
    reset_alloc();
    vma_t *head = NULL;
    assert(vma_insert(&head, 0x1000, 0x5000, VMA_FILE | VMA_READ, &fake_ofd, 0) == 0);
    vma_remove_range(&head, 0x2000, 0x4000);
    assert(head);
    assert(head->va_start == 0x1000 && head->va_end == 0x2000);
    assert(head->file_off == 0);
    assert(head->next);
    assert(head->next->va_start == 0x4000 && head->next->va_end == 0x5000);
    assert(head->next->file_off == 0x3000);
    assert(head->next->next == NULL);
    free_list(head);
    assert(fake_ofd.refcount == 0);
}

static void test_oom_keeps_original_vma(void) {
    reset_alloc();
    vma_t *head = NULL;
    assert(vma_insert(&head, 0x1000, 0x5000, VMA_FILE | VMA_READ, &fake_ofd, 0) == 0);
    fail_after = alloc_count;
    vma_remove_range(&head, 0x2000, 0x4000);
    assert(head);
    assert(head->va_start == 0x1000 && head->va_end == 0x5000);
    assert(head->next == NULL);
    assert(fake_ofd.refcount == 1);
    free_list(head);
    assert(fake_ofd.refcount == 0);
}

static void test_fork_vma_clone_partial_oom_rolls_back_backing_refs(void) {
    reset_alloc();
    fake_ofd.refcount = 0;
    fake_shmem_refs = 0;

    vma_t *parent = NULL;
    vma_t *child = NULL;
    assert(vma_insert(&parent, 0x1000, 0x2000,
                      VMA_FILE | VMA_READ, &fake_ofd, 0x5000) == 0);
    assert(vma_insert_shmem(&parent, 0x3000, 0x5000,
                            VMA_SHARED | VMA_READ | VMA_WRITE, 17) == 0);
    assert(fake_ofd.refcount == 1);
    assert(fake_shmem_refs == 1);

    /* Permit the first destination node, then fail the second allocation.
     * This is the failure shape when do_fork() has cloned some VMAs already. */
    fail_after = alloc_count + 1;
    assert(vma_clone_entry(&child, parent) == 0);
    assert(vma_clone_entry(&child, parent->next) != 0);
    assert(child != NULL && child->next == NULL);
    assert(child->file_off == 0x5000);
    assert(fake_ofd.refcount == 2);
    assert(fake_shmem_refs == 1);

    /* Roll back the unpublished child list, just as address_space_release()
     * does for a failed fork snapshot. */
    vma_free_all(&child);
    assert(child == NULL);
    assert(fake_ofd.refcount == 1);
    assert(fake_shmem_refs == 1);
    assert(parent && parent->next);
    assert(parent->next->shmid == 17);

    fail_after = -1;
    free_list(parent);
    assert(fake_ofd.refcount == 0);
    assert(fake_shmem_refs == 0);
}

static void test_fork_vma_clone_preserves_backing_identity(void) {
    reset_alloc();
    fake_ofd.refcount = 0;
    fake_shmem_refs = 0;

    vma_t *parent = NULL;
    vma_t *child = NULL;
    assert(vma_insert(&parent, 0x1000, 0x2000,
                      VMA_FILE | VMA_READ, &fake_ofd, 0x9000) == 0);
    assert(vma_insert_shmem(&parent, 0x3000, 0x4000,
                            VMA_SHARED | VMA_READ, 23) == 0);

    assert(vma_clone_entry(&child, parent) == 0);
    assert(vma_clone_entry(&child, parent->next) == 0);
    assert(child && child->next);
    assert(child->file == &fake_ofd);
    assert(child->file_off == 0x9000);
    assert(child->next->shmid == 23);
    assert(child->next->flags & VMA_SHMEM);
    assert(fake_ofd.refcount == 2);
    assert(fake_shmem_refs == 2);

    free_list(child);
    free_list(parent);
    assert(fake_ofd.refcount == 0);
    assert(fake_shmem_refs == 0);
}

int main(void) {
    test_split_middle_range();
    test_oom_keeps_original_vma();
    test_fork_vma_clone_partial_oom_rolls_back_backing_refs();
    test_fork_vma_clone_preserves_backing_identity();
    return 0;
}
