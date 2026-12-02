#ifndef AURALITE_AURAFS_ADMISSION_H
#define AURALITE_AURAFS_ADMISSION_H
#include <stdint.h>
#include <stdatomic.h> /* tcc supplies __ATOMIC_* and _n spellings here */

/* Reader primitive retained; AuraFS public open/init/snapshot/audit/sync/read/write
 * now all use exclusive admission (including public truncate/stat/readdir).
 * Not an all-operation mutex, fairness primitive, authorization boundary or
 * complete FS operation gate.
 * BSS initialized, never reset with bm. No spin waiting over device I/O. */
#define AURAFS_ADMISSION_WRITER 0x80000000U
#define AURAFS_ADMISSION_READERS 0x7fffffffU
struct aurafs_admission { uint32_t state; };
static inline int aurafs_admission_enter(struct aurafs_admission *g) {
    uint32_t value = __atomic_load_n(&g->state, __ATOMIC_RELAXED);
    for (;;) {
        if (value >= AURAFS_ADMISSION_READERS) return -1;
        if (__atomic_compare_exchange_n(&g->state, &value, value + 1, 0,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
    }
}
static inline int aurafs_admission_leave(struct aurafs_admission *g) {
    uint32_t value = __atomic_load_n(&g->state, __ATOMIC_RELAXED);
    for (;;) {
        if (!value || value >= AURAFS_ADMISSION_WRITER) return -1;
        if (__atomic_compare_exchange_n(&g->state, &value, value - 1, 0,
                                         __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 0;
    }
}
static inline int aurafs_admission_exclusive(struct aurafs_admission *g) {
    uint32_t zero = 0;
    return __atomic_compare_exchange_n(&g->state, &zero, AURAFS_ADMISSION_WRITER, 0,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED) ? 0 : -1;
}
static inline int aurafs_admission_end_exclusive(struct aurafs_admission *g) {
    uint32_t writer = AURAFS_ADMISSION_WRITER;
    return __atomic_compare_exchange_n(&g->state, &writer, 0, 0,
                                       __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -1;
}
#endif
