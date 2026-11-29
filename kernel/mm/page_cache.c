#include "kernel/mm/page_cache.h"
/* SELFHOST SH5c: tcc's __atomic_*_n macros + __ATOMIC_* orders come from
 * its <stdatomic.h>; see kernel/arch/x86_64/tlb_shootdown.c. */
#include <stdatomic.h>
#include "kernel/mm/pmm.h"
#include "kernel/mm/kheap.h"
#include "kernel/lib/spinlock.h"
#include "kernel/lib/string.h"
#include "kernel/lib/kprintf.h"
#include "kernel/boot_info.h"

#ifndef __SCHED_YIELD_DECLARED
void sched_yield(void);
#define __SCHED_YIELD_DECLARED
#endif

#define PAGE_CACHE_BUCKETS 1024

typedef struct page_cache_entry {
    struct ofd *ofd;
    uint64_t    offset;
    uint64_t    phys;
    int         dirty;
    volatile int ready;
    struct page_cache_entry *next;
} page_cache_entry_t;

static page_cache_entry_t *cache_buckets[PAGE_CACHE_BUCKETS];
static spinlock_t cache_lock = SPINLOCK_UNLOCKED;

static uint32_t hash_page(struct ofd *ofd, uint64_t offset) {
    return ((uint32_t)((uintptr_t)ofd ^ offset)) % PAGE_CACHE_BUCKETS;
}

#ifndef PAGE_CACHE_READY_SPINS
#define PAGE_CACHE_READY_SPINS 100000u
#endif

static int page_cache_wait_ready(page_cache_entry_t *entry) {
    if (!entry) return 0;
    for (uint32_t i = 0; i < PAGE_CACHE_READY_SPINS; i++) {
        if (__atomic_load_n(&entry->ready, __ATOMIC_ACQUIRE)) return 1;
        /* Yield every 256 iterations so a live filler can make progress; otherwise
         * keep the CPU busy with a short pause. */
        if ((i & 0xFF) == 0) {
            sched_yield();
        } else {
            __asm__ volatile ("pause");
        }
    }
    kprintf("[page_cache] WARN: ready timeout on entry ofd=%p off=%llu\n",
            (void *)entry->ofd, (unsigned long long)entry->offset);
    return 0;
}

/* Remove a stale cache entry and release its backing frame. */
static void page_cache_drop(struct ofd *file, uint64_t offset, uint64_t phys) {
    uint32_t h = hash_page(file, offset);
    spinlock_acquire(&cache_lock);
    page_cache_entry_t **pp = &cache_buckets[h];
    while (*pp) {
        if ((*pp)->ofd == file && (*pp)->offset == offset) {
            page_cache_entry_t *e = *pp;
            *pp = e->next;
            spinlock_release(&cache_lock);
            kfree(e);
            if (phys) pmm_free_frame(phys);
            return;
        }
        pp = &(*pp)->next;
    }
    spinlock_release(&cache_lock);
}

uint64_t page_cache_get(struct ofd *file, uint64_t offset) {
    if (!file) return 0;
    uint32_t h = hash_page(file, offset);
    spinlock_acquire(&cache_lock);
    page_cache_entry_t *curr = cache_buckets[h];
    while (curr) {
        if (curr->ofd == file && curr->offset == offset) {
            uint64_t phys = curr->phys;
            page_cache_entry_t *entry = curr;
            spinlock_release(&cache_lock);
            if (!page_cache_wait_ready(entry)) {
                page_cache_drop(file, offset, phys);
                return 0;
            }
            return phys;
        }
        curr = curr->next;
    }
    spinlock_release(&cache_lock);
    return 0;
}

void page_cache_put(struct ofd *file, uint64_t offset, uint64_t phys) {
    if (!file) return;
    uint32_t h = hash_page(file, offset);

    spinlock_acquire(&cache_lock);
    page_cache_entry_t *curr = cache_buckets[h];
    while (curr) {
        if (curr->ofd == file && curr->offset == offset) {
            curr->phys = phys;
            curr->ready = 1;
            spinlock_release(&cache_lock);
            return;
        }
        curr = curr->next;
    }
    spinlock_release(&cache_lock);

    page_cache_entry_t *entry = kmalloc(sizeof(*entry));
    if (!entry) return;

    entry->ofd = file;
    entry->offset = offset;
    entry->phys = phys;
    entry->dirty = 0;
    entry->ready = 1;

    spinlock_acquire(&cache_lock);
    curr = cache_buckets[h];
    while (curr) {
        if (curr->ofd == file && curr->offset == offset) {
            curr->phys = phys;
            curr->ready = 1;
            spinlock_release(&cache_lock);
            kfree(entry);
            return;
        }
        curr = curr->next;
    }

    entry->next = cache_buckets[h];
    cache_buckets[h] = entry;
    spinlock_release(&cache_lock);
}

int page_cache_get_or_alloc(struct ofd *file, uint64_t offset,
                            uint64_t *phys_out,
                            void (*fill_fn)(uint64_t phys, void *arg),
                            void *fill_arg) {
    if (!file || !phys_out) return -1;

    uint32_t h = hash_page(file, offset);
    spinlock_acquire(&cache_lock);

    page_cache_entry_t *curr = cache_buckets[h];
    while (curr) {
        if (curr->ofd == file && curr->offset == offset) {
            uint64_t phys = curr->phys;
            page_cache_entry_t *entry = curr;
            spinlock_release(&cache_lock);
            if (!page_cache_wait_ready(entry)) {
                page_cache_drop(file, offset, phys);
                return -1;
            }
            if (pmm_inc_frame_ref(phys) != 0) return -1;
            *phys_out = phys;
            return 0;
        }
        curr = curr->next;
    }
    spinlock_release(&cache_lock);

    page_cache_entry_t *entry = kmalloc(sizeof(*entry));
    if (!entry) return -1;

    uint64_t phys = pmm_alloc_frame();
    if (!phys) {
        kfree(entry);
        return -1;
    }

    spinlock_acquire(&cache_lock);
    curr = cache_buckets[h];
    while (curr) {
        if (curr->ofd == file && curr->offset == offset) {
            uint64_t existing = curr->phys;
            page_cache_entry_t *existing_entry = curr;
            spinlock_release(&cache_lock);
            kfree(entry);
            pmm_free_frame(phys);
            if (!page_cache_wait_ready(existing_entry)) {
                page_cache_drop(file, offset, existing);
                return -1;
            }
            if (pmm_inc_frame_ref(existing) != 0) return -1;
            *phys_out = existing;
            return 0;
        }
        curr = curr->next;
    }

    entry->ofd = file;
    entry->offset = offset;
    entry->phys = phys;
    entry->dirty = 0;
    entry->ready = 0;
    entry->next = cache_buckets[h];
    cache_buckets[h] = entry;
    spinlock_release(&cache_lock);

    if (fill_fn) fill_fn(phys, fill_arg);
    __atomic_store_n(&entry->ready, 1, __ATOMIC_RELEASE);

    if (pmm_inc_frame_ref(phys) != 0) {
        spinlock_acquire(&cache_lock);
        page_cache_entry_t **pp = &cache_buckets[h];
        while (*pp) {
            if (*pp == entry) {
                *pp = entry->next;
                break;
            }
            pp = &(*pp)->next;
        }
        spinlock_release(&cache_lock);
        kfree(entry);
        pmm_free_frame(phys);
        return -1;
    }

    *phys_out = phys;
    return 0;
}

void page_cache_invalidate(struct ofd *file) {
    if (!file) return;

    page_cache_entry_t *to_free = NULL;
    spinlock_acquire(&cache_lock);
    for (int i = 0; i < PAGE_CACHE_BUCKETS; i++) {
        page_cache_entry_t **curr = &cache_buckets[i];
        while (*curr) {
            page_cache_entry_t *entry = *curr;
            if (entry->ofd == file) {
                *curr = entry->next;
                entry->next = to_free;
                to_free = entry;
            } else {
                curr = &entry->next;
            }
        }
    }
    spinlock_release(&cache_lock);

    while (to_free) {
        page_cache_entry_t *next = to_free->next;
        kfree(to_free);
        to_free = next;
    }
}

/*
 * page_cache_mark_dirty() — A6.
 *
 * The dirty flag existed and page_cache_flush() honoured it, but nothing in
 * the tree ever set it: `dirty` was assigned 0 in two places and tested in
 * one.  Writeback was therefore a no-op by construction, which is the real
 * reason file-backed MAP_SHARED could not be supported.
 */
int page_cache_mark_dirty(struct ofd *file, uint64_t offset) {
    if (!file) return -1;
    uint64_t page_off = offset & ~0xFFFULL;
    spinlock_acquire(&cache_lock);
    for (int i = 0; i < PAGE_CACHE_BUCKETS; i++) {
        for (page_cache_entry_t *curr = cache_buckets[i]; curr; curr = curr->next) {
            if (curr->ofd == file && curr->offset == page_off) {
                curr->dirty = 1;
                spinlock_release(&cache_lock);
                return 0;
            }
        }
    }
    spinlock_release(&cache_lock);
    return -1;
}

/*
 * page_cache_flush_range() — A6.  msync() must not write back the whole
 * file when the caller asked for one page.
 */
int page_cache_flush_range(struct ofd *file, uint64_t start, uint64_t end) {
    if (!file || start >= end)
        return -1;

    /*
     * Keep the OFD alive during writeback. The caller normally owns a
     * reference too, but this function may yield while performing I/O.
     */
    vfs_ofd_get(file);

    struct vnode *vn = file->vn;
    uint64_t hhdm = boot_get_hhdm_offset();
    int failed = 0;

    if (!vn || !vn->ops || !vn->ops->write) {
        vfs_ofd_put(file);
        return -1;
    }

    /*
     * Never invoke filesystem write operations while holding cache_lock.
     * Pick one dirty entry, pin its frame, clear dirty before I/O, and
     * revalidate the entry afterwards.
     *
     * Clearing dirty before I/O matters: if another CPU marks the entry
     * dirty during the write, that new dirty state must remain set.
     */
    for (uint32_t bucket = 0; bucket < PAGE_CACHE_BUCKETS; bucket++) {
        uint64_t last_offset = 0;
        int have_last = 0;

        for (;;) {
            uint64_t selected_offset = 0;
            uint64_t selected_phys = 0;
            int found = 0;

            spinlock_acquire(&cache_lock);

            page_cache_entry_t *selected = NULL;

            for (page_cache_entry_t *curr = cache_buckets[bucket];
                 curr;
                 curr = curr->next) {

                if (curr->ofd != file ||
                    !curr->dirty ||
                    curr->offset < start ||
                    curr->offset >= end ||
                    !__atomic_load_n(&curr->ready, __ATOMIC_ACQUIRE)) {
                    continue;
                }

                if (have_last && curr->offset <= last_offset)
                    continue;

                if (!selected || curr->offset < selected->offset)
                    selected = curr;
            }

            if (selected) {
                selected_offset = selected->offset;
                selected_phys = selected->phys;

                if (pmm_inc_frame_ref(selected_phys) == 0) {
                    selected->dirty = 0;
                    found = 1;
                } else {
                    failed = 1;
                }
            }

            spinlock_release(&cache_lock);

            if (!selected)
                break;

            last_offset = selected_offset;
            have_last = 1;

            if (!found)
                continue;

            void *page = (void *)(uintptr_t)(hhdm + selected_phys);

            int64_t written =
                vn->ops->write(vn, selected_offset, page, 4096);

            if (written != 4096) {
                failed = 1;

                /*
                 * Restore dirty only if this exact cache entry still
                 * exists. A concurrent mark_dirty remains preserved too.
                 */
                spinlock_acquire(&cache_lock);

                for (page_cache_entry_t *curr = cache_buckets[bucket];
                     curr;
                     curr = curr->next) {
                    if (curr->ofd == file &&
                        curr->offset == selected_offset &&
                        curr->phys == selected_phys) {
                        curr->dirty = 1;
                        break;
                    }
                }

                spinlock_release(&cache_lock);
            }

            /* Drop the temporary writeback pin. */
            pmm_free_frame(selected_phys);
        }
    }

    vfs_ofd_put(file);
    return failed ? -1 : 0;
}

void page_cache_flush(struct ofd *file) {
    if (!file)
        return;

    if (page_cache_flush_range(file, 0, UINT64_MAX) != 0) {
        kprintf("[page_cache] flush failed for ofd=%p\n", (void *)file);
    }
}