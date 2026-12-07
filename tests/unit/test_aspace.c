/* test_aspace.c — adversarial host tests for address_space_t.
 *
 * Scope:
 *   - address_space_init() validation and complete field initialization;
 *   - reference transitions, saturation, dead-object handling and snapshots;
 *   - aggregate diagnostics across many independent objects;
 *   - VMA metadata ownership/aliasing for CLONE_VM vs independent spaces;
 *   - deterministic model-based reference-accounting stress;
 *   - pthread contention against the hosted implementation of aspace.c.
 *
 * This is deliberately a host test of the real kernel/mm/aspace.c translation
 * unit. It does NOT test allocator/paging-dependent address_space_create() /
 * address_space_release(), IRQ masking, scheduler/reaper lifetime, page-table
 * teardown, PCID reuse, TLB shootdowns, or fork's PTE/VMA/SHM snapshot.
 * Those require kernel/QEMU tests.
 *
 * Build through the repository Makefile with pthread support:
 *   make build/test_aspace HOST_CC="cc -pthread"
 *   ./build/test_aspace
 */

#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "kernel/mm/aspace.h"
#include "kernel/mm/vma.h"

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

#define STRESS_SPACE_COUNT 128u
#define STRESS_THREAD_COUNT 8u
#define STRESS_REF_ITERS 65536u
#define STRESS_VMA_ITERS 32768u
#define MODEL_ITERS 65536u

static int tests_run;
static int tests_failed;
static int checks_failed;

#define CHECK(expr) do { \
    if (!(expr)) { \
        printf("      FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        checks_failed++; \
    } \
} while (0)

#define CHECK_EQ_I(actual, expected) do { \
    long long _a = (long long)(actual); \
    long long _e = (long long)(expected); \
    if (_a != _e) { \
        printf("      FAIL %s:%d: %s = %lld, expected %lld\n", \
               __FILE__, __LINE__, #actual, _a, _e); \
        checks_failed++; \
    } \
} while (0)

#define CHECK_EQ_U64(actual, expected) do { \
    unsigned long long _a = (unsigned long long)(actual); \
    unsigned long long _e = (unsigned long long)(expected); \
    if (_a != _e) { \
        printf("      FAIL %s:%d: %s = %llu, expected %llu\n", \
               __FILE__, __LINE__, #actual, _a, _e); \
        checks_failed++; \
    } \
} while (0)

#define RUN(test_fn) do { \
    int _before = checks_failed; \
    printf("[ RUN      ] %s\n", #test_fn); \
    test_fn(); \
    tests_run++; \
    if (checks_failed == _before) { \
        printf("[       OK ] %s\n", #test_fn); \
    } else { \
        printf("[  FAILED  ] %s (%d new check failure(s))\n", \
               #test_fn, checks_failed - _before); \
        tests_failed++; \
    } \
    /* Never hide a leaked object by resetting diagnostics between tests. */ \
    CHECK_EQ_U64(aspace_live_spaces(), 0); \
    CHECK_EQ_U64(aspace_shared_spaces(), 0); \
} while (0)

#define PAGE_SIZE 0x1000ULL
#define SPACE_A   0x001234000ULL
#define SPACE_B   0x005678000ULL
#define SPACE_C   0x009ABC000ULL

/* Test-only lock helpers. These verify the lock embedded in address_space_t
 * can serialize host threads; they do not validate kernel IRQ-save behavior. */
static void test_lock(spinlock_t *lock) {
    while (__sync_lock_test_and_set(&lock->locked, 1)) {
        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED))
            sched_yield();
    }
}

static void test_unlock(spinlock_t *lock) {
    __sync_lock_release(&lock->locked);
}

static void init_test_vma(vma_t *v, uint64_t start, uint64_t end,
                          uint32_t flags, uint64_t file_off) {
    v->va_start = start;
    v->va_end = end;
    v->flags = flags;
    v->file = NULL;
    v->file_off = file_off;
    v->shmid = 0;
    v->next = NULL;
}

static void set_vma_list(address_space_t *as, vma_t *head) {
    test_lock(&as->vma_lock);
    as->vma_list = head;
    test_unlock(&as->vma_lock);
}

static void check_clean_object(const address_space_t *as) {
    CHECK_EQ_U64(address_space_refs(as), 0);
}

static void test_invalid_initialization_is_non_destructive(void) {
    address_space_t as;
    address_space_t before;
    uint64_t live_before = aspace_live_spaces();

    memset(&as, 0xA5, sizeof(as));
    memcpy(&before, &as, sizeof(as));

    CHECK_EQ_I(address_space_init(NULL, SPACE_A), -1);
    CHECK_EQ_I(address_space_init(&as, 0), -1);
    CHECK_EQ_I(address_space_init(&as, PAGE_SIZE - 1), -1);
    CHECK_EQ_I(address_space_init(&as, PAGE_SIZE + 1), -1);
    CHECK_EQ_I(address_space_init(&as, SPACE_A + 0x321), -1);

    /* Invalid calls must return before touching caller-owned storage. */
    CHECK(memcmp(&as, &before, sizeof(as)) == 0);
    CHECK_EQ_U64(aspace_live_spaces(), live_before);
    CHECK_EQ_U64(aspace_shared_spaces(), 0);
}

static void test_initialization_boundaries_and_all_fields(void) {
    static const uint64_t roots[] = {
        PAGE_SIZE,
        2 * PAGE_SIZE,
        SPACE_A,
        0x000FFFFFFFFFF000ULL,
        UINT64_MAX & ~(PAGE_SIZE - 1)
    };

    for (size_t i = 0; i < ARRAY_LEN(roots); ++i) {
        address_space_t as;
        memset(&as, 0xCC, sizeof(as));

        CHECK_EQ_I(address_space_init(&as, roots[i]), 0);
        CHECK_EQ_U64(as.pml4_phys, roots[i]);
        CHECK_EQ_U64(as.refs, 1);
        CHECK_EQ_I(as.vma_lock.locked, 0);
        CHECK(as.vma_list == NULL);
        CHECK_EQ_U64(as.mmap_next, 0);
        CHECK(as.shm_attachments == NULL);
        CHECK_EQ_U64(address_space_refs(&as), 1);
        CHECK_EQ_U64(aspace_live_spaces(), 1);
        CHECK_EQ_U64(aspace_shared_spaces(), 0);

        CHECK_EQ_I(address_space_put(&as), 1);
        check_clean_object(&as);
        CHECK_EQ_U64(aspace_live_spaces(), 0);
    }
}

static void test_null_dead_and_saturated_get(void) {
    address_space_t as;
    address_space_t saturated_as;
    uint32_t refs_after = UINT32_MAX;

    CHECK_EQ_I(address_space_get(NULL), -1);
    CHECK_EQ_I(address_space_put(NULL), 0);

    CHECK_EQ_I(address_space_init(&as, SPACE_A), 0);
    CHECK_EQ_I(address_space_put_snapshot(&as, &refs_after), 1);
    CHECK_EQ_U64(refs_after, 0);
    CHECK_EQ_I(address_space_get(&as), -1);
    CHECK_EQ_U64(address_space_refs(&as), 0);

    /* Inject the otherwise impractical near-overflow state while the object
     * is quiescent. Restore the real one-owner state before any put operation.
     * Diagnostics are intentionally not inspected during this injection. */
    CHECK_EQ_I(address_space_init(&saturated_as, SPACE_B), 0);
    saturated_as.refs = UINT32_MAX - 1u;
    CHECK_EQ_I(address_space_get(&saturated_as), 0);
    CHECK_EQ_U64(address_space_refs(&saturated_as), UINT32_MAX);
    CHECK_EQ_I(address_space_get(&saturated_as), -1);
    CHECK_EQ_U64(address_space_refs(&saturated_as), UINT32_MAX);
    saturated_as.refs = 1;
    CHECK_EQ_U64(address_space_refs(&saturated_as), 1);
    CHECK_EQ_I(address_space_put(&saturated_as), 1);
}

static void test_reference_state_machine_and_shared_diagnostics(void) {
    address_space_t a, b, c;
    uint64_t live0 = aspace_live_spaces();
    uint64_t shared0 = aspace_shared_spaces();
    uint64_t last0 = aspace_last_puts();

    CHECK_EQ_I(address_space_init(&a, SPACE_A), 0);
    CHECK_EQ_I(address_space_init(&b, SPACE_B), 0);
    CHECK_EQ_I(address_space_init(&c, SPACE_C), 0);
    CHECK_EQ_U64(aspace_live_spaces(), live0 + 3);
    CHECK_EQ_U64(aspace_shared_spaces(), shared0);

    /* 1 -> 2 enters the shared-space set exactly once. */
    CHECK_EQ_I(address_space_get(&a), 0);
    CHECK_EQ_U64(address_space_refs(&a), 2);
    CHECK_EQ_U64(aspace_shared_spaces(), shared0 + 1);

    /* 2 -> 3 does not count the same object twice. */
    CHECK_EQ_I(address_space_get(&a), 0);
    CHECK_EQ_I(address_space_get(&a), 0);
    CHECK_EQ_U64(address_space_refs(&a), 4);
    CHECK_EQ_U64(aspace_shared_spaces(), shared0 + 1);

    /* Another object's 1 -> 2 transition increments independently. */
    CHECK_EQ_I(address_space_get(&b), 0);
    CHECK_EQ_U64(aspace_shared_spaces(), shared0 + 2);

    CHECK_EQ_I(address_space_put(&a), 0); /* 4 -> 3 */
    CHECK_EQ_I(address_space_put(&a), 0); /* 3 -> 2 */
    CHECK_EQ_U64(aspace_shared_spaces(), shared0 + 2);
    CHECK_EQ_I(address_space_put(&a), 0); /* 2 -> 1 */
    CHECK_EQ_U64(aspace_shared_spaces(), shared0 + 1);

    CHECK_EQ_I(address_space_put(&b), 0); /* 2 -> 1 */
    CHECK_EQ_U64(aspace_shared_spaces(), shared0);

    CHECK_EQ_I(address_space_put(&a), 1); /* 1 -> 0 */
    CHECK_EQ_I(address_space_put(&b), 1);
    CHECK_EQ_I(address_space_put(&c), 1);
    CHECK_EQ_U64(aspace_live_spaces(), live0);
    CHECK_EQ_U64(aspace_shared_spaces(), shared0);
    CHECK_EQ_U64(aspace_last_puts(), last0 + 3);
}

static void test_put_snapshot_outputs_and_double_put_diagnostics(void) {
    address_space_t as;
    uint32_t refs_after = UINT32_MAX;
    uint64_t double0 = aspace_double_puts();
    uint64_t last0 = aspace_last_puts();

    CHECK_EQ_I(address_space_put_snapshot(NULL, &refs_after), 0);
    CHECK_EQ_U64(refs_after, 0);

    CHECK_EQ_I(address_space_init(&as, SPACE_A), 0);

    /* Optional output pointer is supported. */
    CHECK_EQ_I(address_space_get(&as), 0);
    CHECK_EQ_I(address_space_put_snapshot(&as, NULL), 0);
    CHECK_EQ_U64(address_space_refs(&as), 1);

    refs_after = UINT32_MAX;
    CHECK_EQ_I(address_space_put_snapshot(&as, &refs_after), 1);
    CHECK_EQ_U64(refs_after, 0);
    CHECK_EQ_U64(aspace_last_puts(), last0 + 1);

    /* Dead caller-owned storage remains addressable in this host test. */
    refs_after = UINT32_MAX;
    CHECK_EQ_I(address_space_put_snapshot(&as, &refs_after), 0);
    CHECK_EQ_U64(refs_after, 0);
    CHECK_EQ_U64(aspace_double_puts(), double0 + 1);
    CHECK_EQ_U64(aspace_live_spaces(), 0);
    CHECK_EQ_U64(aspace_shared_spaces(), 0);
    CHECK_EQ_U64(aspace_untracked_puts(), 0);
}

static void test_multiple_objects_and_diagnostic_reset(void) {
    address_space_t spaces[64];
    uint64_t last0 = aspace_last_puts();
    for (size_t i = 0; i < ARRAY_LEN(spaces); ++i) {
        uint64_t root = 0x01000000ULL + (uint64_t)i * PAGE_SIZE;
        CHECK_EQ_I(address_space_init(&spaces[i], root), 0);
        CHECK_EQ_I(address_space_get(&spaces[i]), 0);
        CHECK_EQ_I(address_space_get(&spaces[i]), 0);
        CHECK_EQ_U64(address_space_refs(&spaces[i]), 3);
    }
    CHECK_EQ_U64(aspace_live_spaces(), ARRAY_LEN(spaces));
    CHECK_EQ_U64(aspace_shared_spaces(), ARRAY_LEN(spaces));

    for (size_t i = 0; i < ARRAY_LEN(spaces); ++i) {
        CHECK_EQ_I(address_space_put(&spaces[i]), 0);
        CHECK_EQ_I(address_space_put(&spaces[i]), 0);
        CHECK_EQ_I(address_space_put(&spaces[i]), 1);
    }

    CHECK_EQ_U64(aspace_live_spaces(), 0);
    CHECK_EQ_U64(aspace_shared_spaces(), 0);
    CHECK_EQ_U64(aspace_last_puts(), last0 + ARRAY_LEN(spaces));

    /* Reset is legal only after all objects have reached zero references. */
    CHECK_EQ_U64(aspace_live_spaces(), 0);
    aspace_reset();
    CHECK_EQ_U64(aspace_live_spaces(), 0);
    CHECK_EQ_U64(aspace_shared_spaces(), 0);
    CHECK_EQ_U64(aspace_last_puts(), 0);
    CHECK_EQ_U64(aspace_double_puts(), 0);
    CHECK_EQ_U64(aspace_untracked_puts(), 0);

    /* Recreate a double-put event to prove reset did not disable diagnostics. */
    address_space_t dead;
    CHECK_EQ_I(address_space_init(&dead, SPACE_B), 0);
    CHECK_EQ_I(address_space_put(&dead), 1);
    CHECK_EQ_I(address_space_put(&dead), 0);
    CHECK_EQ_U64(aspace_double_puts(), 1);
}

static void test_independent_vma_metadata_and_shared_aliasing(void) {
    address_space_t parent, child;
    address_space_t *leader_as;
    address_space_t *worker_as;
    vma_t parent_first, parent_second, child_first;

    CHECK_EQ_I(address_space_init(&parent, SPACE_A), 0);
    CHECK_EQ_I(address_space_init(&child, SPACE_B), 0);
    CHECK_EQ_I(address_space_get(&parent), 0); /* CLONE_VM sibling */

    leader_as = &parent;
    worker_as = &parent;
    CHECK(leader_as == worker_as);
    CHECK(&leader_as->vma_lock == &worker_as->vma_lock);

    init_test_vma(&parent_first, USER_MMAP_BASE,
                  USER_MMAP_BASE + 0x2000, VMA_ANON | VMA_READ, 0);
    init_test_vma(&parent_second, USER_MMAP_BASE + 0x4000,
                  USER_MMAP_BASE + 0x6000, VMA_ANON | VMA_WRITE, 0x4000);
    init_test_vma(&child_first, USER_MMAP_BASE,
                  USER_MMAP_BASE + 0x1000, VMA_ANON | VMA_READ, 0);
    parent_first.next = &parent_second;

    set_vma_list(leader_as, &parent_first);
    set_vma_list(&child, &child_first);
    CHECK(worker_as->vma_list == &parent_first);
    CHECK(worker_as->vma_list->next == &parent_second);
    CHECK(child.vma_list == &child_first);
    CHECK(child.vma_list != parent.vma_list);

    test_lock(&leader_as->vma_lock);
    worker_as->mmap_next = USER_MMAP_BASE + 0x100000;
    CHECK_EQ_U64(leader_as->mmap_next, USER_MMAP_BASE + 0x100000);
    worker_as->mmap_next += 0x3000;
    CHECK_EQ_U64(leader_as->mmap_next, USER_MMAP_BASE + 0x103000);
    CHECK_EQ_I(worker_as->vma_lock.locked, 1);
    test_unlock(&worker_as->vma_lock);
    CHECK_EQ_I(leader_as->vma_lock.locked, 0);

    /* Independent fork-like address spaces must not alias metadata or lock. */
    CHECK(&parent != &child);
    CHECK(&parent.vma_lock != &child.vma_lock);
    CHECK(parent.vma_list != child.vma_list);
    CHECK(parent.mmap_next != child.mmap_next);
    CHECK(parent.shm_attachments == NULL);
    CHECK(child.shm_attachments == NULL);

    /* SHM attachment ownership follows the address-space object: every
     * CLONE_VM TCB sees the same list head, while a fork-created object has
     * independent storage. The host test checks the ownership shape only;
     * sysv_lock serialization and real nattch accounting are kernel/QEMU
     * responsibilities. */
    struct shm_attach *parent_attach_token =
        (struct shm_attach *)(void *)&parent_first;
    struct shm_attach *child_attach_token =
        (struct shm_attach *)(void *)&child_first;
    parent.shm_attachments = parent_attach_token;
    child.shm_attachments = child_attach_token;
    CHECK(worker_as->shm_attachments == parent_attach_token);
    CHECK(leader_as->shm_attachments == parent_attach_token);
    CHECK(child.shm_attachments == child_attach_token);
    CHECK(parent.shm_attachments != child.shm_attachments);

    test_lock(&parent.vma_lock);
    parent_first.va_end = USER_MMAP_BASE + 0x3000;
    parent.mmap_next += 0x1000;
    test_unlock(&parent.vma_lock);
    CHECK_EQ_U64(parent_first.va_end, USER_MMAP_BASE + 0x3000);
    CHECK_EQ_U64(child_first.va_end, USER_MMAP_BASE + 0x1000);
    CHECK_EQ_U64(child.mmap_next, 0);

    CHECK_EQ_I(address_space_put(&parent), 0);
    CHECK_EQ_I(address_space_put(&parent), 1);
    CHECK_EQ_I(address_space_put(&child), 1);
}

static uint32_t model_prng(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void test_deterministic_reference_model_stress(void) {
    address_space_t spaces[STRESS_SPACE_COUNT];
    uint32_t model[STRESS_SPACE_COUNT];
    uint32_t rng = 0xC001D00Du;
    uint64_t last0 = aspace_last_puts();
    uint64_t max_shared = 0;

    for (size_t i = 0; i < STRESS_SPACE_COUNT; ++i) {
        CHECK_EQ_I(address_space_init(&spaces[i],
                     0x02000000ULL + (uint64_t)i * PAGE_SIZE), 0);
        model[i] = 1;
    }

    for (uint32_t step = 0; step < MODEL_ITERS; ++step) {
        uint32_t r = model_prng(&rng);
        size_t idx = (size_t)(r % STRESS_SPACE_COUNT);

        if ((r & 3u) != 0 || model[idx] == 1) {
            CHECK_EQ_I(address_space_get(&spaces[idx]), 0);
            model[idx]++;
        } else {
            uint32_t after = UINT32_MAX;
            CHECK_EQ_I(address_space_put_snapshot(&spaces[idx], &after), 0);
            model[idx]--;
            CHECK_EQ_U64(after, model[idx]);
        }

        if ((step & 0xFFu) == 0) {
            uint64_t expected_shared = 0;
            for (size_t j = 0; j < STRESS_SPACE_COUNT; ++j) {
                CHECK_EQ_U64(address_space_refs(&spaces[j]), model[j]);
                if (model[j] > 1)
                    expected_shared++;
            }
            CHECK_EQ_U64(aspace_shared_spaces(), expected_shared);
            if (expected_shared > max_shared)
                max_shared = expected_shared;
        }
    }

    CHECK(max_shared > 0);
    for (size_t i = 0; i < STRESS_SPACE_COUNT; ++i) {
        while (model[i] > 1) {
            CHECK_EQ_I(address_space_put(&spaces[i]), 0);
            model[i]--;
        }
        CHECK_EQ_U64(address_space_refs(&spaces[i]), 1);
        CHECK_EQ_I(address_space_put(&spaces[i]), 1);
    }

    CHECK_EQ_U64(aspace_live_spaces(), 0);
    CHECK_EQ_U64(aspace_shared_spaces(), 0);
    CHECK_EQ_U64(aspace_last_puts(), last0 + STRESS_SPACE_COUNT);
}

typedef struct ref_stress_ctx {
    address_space_t *spaces;
    size_t space_count;
    unsigned thread_id;
    unsigned iterations;
    volatile int *ready;
    volatile int *start;
    volatile int *errors;
} ref_stress_ctx_t;

static void wait_for_start(volatile int *start) {
    while (__sync_val_compare_and_swap(start, 0, 0) == 0)
        sched_yield();
}

static void *ref_stress_worker(void *opaque) {
    ref_stress_ctx_t *ctx = (ref_stress_ctx_t *)opaque;

    __sync_fetch_and_add(ctx->ready, 1);
    wait_for_start(ctx->start);

    for (unsigned i = 0; i < ctx->iterations; ++i) {
        size_t index = ((size_t)i * 33u +
                        (size_t)ctx->thread_id * 17u) % ctx->space_count;
        address_space_t *as = &ctx->spaces[index];
        uint32_t after = UINT32_MAX;

        if (address_space_get(as) != 0) {
            __sync_fetch_and_add(ctx->errors, 1);
            continue;
        }
        if (address_space_put_snapshot(as, &after) != 0 || after == 0) {
            __sync_fetch_and_add(ctx->errors, 1);
        }
        if ((i & 0x3FFu) == 0 && address_space_refs(as) == 0)
            __sync_fetch_and_add(ctx->errors, 1);
    }
    return NULL;
}

static void test_pthread_reference_contention(void) {
    address_space_t spaces[STRESS_SPACE_COUNT];
    pthread_t threads[STRESS_THREAD_COUNT];
    ref_stress_ctx_t ctx[STRESS_THREAD_COUNT];
    volatile int ready = 0;
    volatile int start = 0;
    volatile int errors = 0;
    unsigned created = 0;

    for (size_t i = 0; i < STRESS_SPACE_COUNT; ++i) {
        CHECK_EQ_I(address_space_init(&spaces[i],
                     0x04000000ULL + (uint64_t)i * PAGE_SIZE), 0);
    }

    for (unsigned i = 0; i < STRESS_THREAD_COUNT; ++i) {
        ctx[i].spaces = spaces;
        ctx[i].space_count = ARRAY_LEN(spaces);
        ctx[i].thread_id = i;
        ctx[i].iterations = STRESS_REF_ITERS;
        ctx[i].ready = &ready;
        ctx[i].start = &start;
        ctx[i].errors = &errors;
        int rc = pthread_create(&threads[i], NULL, ref_stress_worker, &ctx[i]);
        if (rc != 0) {
            printf("      pthread_create(worker %u) failed: %d\n", i, rc);
            break;
        }
        created++;
    }

    while ((unsigned)__sync_val_compare_and_swap(&ready, 0, 0) < created)
        sched_yield();
    __sync_lock_test_and_set(&start, 1);

    for (unsigned i = 0; i < created; ++i)
        CHECK_EQ_I(pthread_join(threads[i], NULL), 0);

    CHECK_EQ_U64(created, STRESS_THREAD_COUNT);
    CHECK_EQ_I(errors, 0);

    for (size_t i = 0; i < ARRAY_LEN(spaces); ++i) {
        CHECK_EQ_U64(address_space_refs(&spaces[i]), 1);
        CHECK_EQ_I(address_space_put(&spaces[i]), 1);
    }
    CHECK_EQ_U64(aspace_live_spaces(), 0);
    CHECK_EQ_U64(aspace_shared_spaces(), 0);
}

typedef struct vma_lock_ctx {
    address_space_t *as;
    unsigned iterations;
    volatile int *ready;
    volatile int *start;
    volatile int *errors;
} vma_lock_ctx_t;

static void *vma_lock_worker(void *opaque) {
    vma_lock_ctx_t *ctx = (vma_lock_ctx_t *)opaque;

    __sync_fetch_and_add(ctx->ready, 1);
    wait_for_start(ctx->start);

    for (unsigned i = 0; i < ctx->iterations; ++i) {
        test_lock(&ctx->as->vma_lock);
        ctx->as->mmap_next++;
        test_unlock(&ctx->as->vma_lock);
    }
    (void)ctx->errors;
    return NULL;
}

static void test_pthread_vma_lock_contention(void) {
    address_space_t as;
    pthread_t threads[STRESS_THREAD_COUNT];
    vma_lock_ctx_t ctx[STRESS_THREAD_COUNT];
    volatile int ready = 0;
    volatile int start = 0;
    volatile int errors = 0;
    unsigned created = 0;
    CHECK_EQ_I(address_space_init(&as, SPACE_A), 0);

    for (unsigned i = 0; i < STRESS_THREAD_COUNT; ++i) {
        ctx[i].as = &as;
        ctx[i].iterations = STRESS_VMA_ITERS;
        ctx[i].ready = &ready;
        ctx[i].start = &start;
        ctx[i].errors = &errors;
        int rc = pthread_create(&threads[i], NULL, vma_lock_worker, &ctx[i]);
        if (rc != 0) {
            printf("      pthread_create(vma worker %u) failed: %d\n", i, rc);
            break;
        }
        created++;
    }

    while ((unsigned)__sync_val_compare_and_swap(&ready, 0, 0) < created)
        sched_yield();
    __sync_lock_test_and_set(&start, 1);

    for (unsigned i = 0; i < created; ++i)
        CHECK_EQ_I(pthread_join(threads[i], NULL), 0);

    CHECK_EQ_U64(created, STRESS_THREAD_COUNT);
    CHECK_EQ_I(errors, 0);
    CHECK_EQ_U64(as.mmap_next, (uint64_t)created * STRESS_VMA_ITERS);
    CHECK_EQ_I(as.vma_lock.locked, 0);
    CHECK_EQ_I(address_space_put(&as), 1);
}

int main(void) {
    /* The helper is legal here: a fresh process has no live address spaces. */
    aspace_reset();

    printf("=== AuraLite address_space adversarial host tests ===\n");
    printf("threads=%u, spaces=%u, ref_iters/thread=%u, vma_iters/thread=%u\n\n",
           STRESS_THREAD_COUNT, STRESS_SPACE_COUNT,
           STRESS_REF_ITERS, STRESS_VMA_ITERS);

    RUN(test_invalid_initialization_is_non_destructive);
    RUN(test_initialization_boundaries_and_all_fields);
    RUN(test_null_dead_and_saturated_get);
    RUN(test_reference_state_machine_and_shared_diagnostics);
    RUN(test_put_snapshot_outputs_and_double_put_diagnostics);
    RUN(test_multiple_objects_and_diagnostic_reset);
    RUN(test_independent_vma_metadata_and_shared_aliasing);
    RUN(test_deterministic_reference_model_stress);
    RUN(test_pthread_reference_contention);
    RUN(test_pthread_vma_lock_contention);

    printf("\n=== Results: %d tests, %d failed, %d failed checks ===\n",
           tests_run, tests_failed, checks_failed);
    printf("live_spaces=%" PRIu64 ", shared_spaces=%" PRIu64 ", "
           "last_puts=%" PRIu64 ", double_puts=%" PRIu64 "\n",
           aspace_live_spaces(), aspace_shared_spaces(),
           aspace_last_puts(), aspace_double_puts());

    if (aspace_live_spaces() != 0 || aspace_shared_spaces() != 0) {
        printf("[  FAILED  ] final address_space accounting is not clean\n");
        tests_failed++;
    }

    return (tests_failed == 0 && checks_failed == 0) ? 0 : 1;
}
