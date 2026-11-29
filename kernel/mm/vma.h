#ifndef AURALITE_MM_VMA_H
#define AURALITE_MM_VMA_H

#include <stdint.h>
#include <stddef.h>
#include "kernel/fs/vfs.h"

/* VMA flags */
#define VMA_ANON     (1 << 0)   /* anonymous (zero-fill on fault) */
#define VMA_FILE     (1 << 1)   /* file-backed (read from ofd on fault) */
#define VMA_SHARED   (1 << 2)   /* MAP_SHARED — share physical frames */
#define VMA_READ     (1 << 3)   /* PROT_READ */
#define VMA_WRITE    (1 << 4)   /* PROT_WRITE */
#define VMA_EXEC     (1 << 5)   /* PROT_EXEC */
#define VMA_SHMEM    (1 << 6)   /* anonymous shared memory (shmid-based) */
#define VMA_LOCKED   (1 << 7)   /* mlock'd — do not evict (advisory) */

#define USER_MMAP_BASE 0x0000400000000000ULL
#define USER_MMAP_MAX  0x0000700000000000ULL

typedef struct vma {
    uint64_t    va_start;   /* page-aligned, inclusive */
    uint64_t    va_end;     /* page-aligned, exclusive */
    uint32_t    flags;      /* VMA_* */
    struct ofd  *file;      /* file-backed fields (ignored for VMA_ANON) */
    uint64_t    file_off;   /* offset into backing object at va_start */
    int         shmid;      /* backing shmem object id for VMA_SHMEM */
    struct vma  *next;      /* sorted list linkage */
} vma_t;

/*
 * VMA lifecycle and list management.
 *
 * vma_find() and all list-mutating operations require caller-side
 * synchronization. For a live address_space list, hold its vma_lock; a
 * detached scratch list may instead be protected by exclusive ownership.
 * These functions do not acquire a lock themselves.
 */
vma_t  *vma_alloc(void);
void    vma_free(vma_t *v);
vma_t  *vma_find(vma_t *list, uint64_t va);
int     vma_insert(vma_t **list_head, uint64_t start, uint64_t end,
                   uint32_t flags, struct ofd *file, uint64_t file_off);
int     vma_insert_shmem(vma_t **list_head, uint64_t start, uint64_t end,
                         uint32_t flags, int shmid);

/* The caller must hold the owning address_space::vma_lock.
 * Checks both VMA reservations and already-present page-table mappings. */
int vma_range_is_free(vma_t *list, uint64_t start, uint64_t end);

/* First-fit page-aligned range allocator.
 * Searches [hint, max), then wraps to [min, hint).
 * The caller must hold the owning address-space VMA lock.
 * Returns zero when no suitable range exists. */
uint64_t vma_find_free_range(vma_t *list, uint64_t hint, uint64_t len,
                             uint64_t min, uint64_t max);

/* Clone a complete VMA record, preserving backing identity and offset.
 * The caller must serialize the destination list (normally its owning
 * address_space::vma_lock; a detached scratch list may be exclusively owned). */
int     vma_clone_entry(vma_t **list_head, const vma_t *source);

/*
 * Remove [start, end) from the VMA list.
 * The operation is transactional: on error the original list is unchanged.
 * The caller must hold the owning address_space::vma_lock.
 * Returns 0 on success, -EINVAL for invalid input/backing, or -ENOMEM.
 */
int     vma_remove_range(vma_t **list_head, uint64_t start, uint64_t end);

/* Free an entire detached/unpublished list, or call while holding the
 * owning address_space::vma_lock.  Final address-space destruction may call
 * this without the lock after the last address_space reference is gone. */
void    vma_free_all(vma_t **list_head);
int     handle_user_page_fault(uint64_t cr2, uint64_t err_code);

#endif /* AURALITE_MM_VMA_H */
