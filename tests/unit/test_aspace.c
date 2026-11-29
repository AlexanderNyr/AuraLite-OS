/* test_aspace.c — unit tests for pointer-owned address_space objects
 * and address-space-owned VMA metadata (G1b.1 + G1b.2).
 *
 * These tests intentionally use caller-owned address_space_t storage and
 * address_space_put(), not the runtime address_space_release() destructor.
 * VMA nodes below are small stack-owned records: this file tests which
 * address_space owns the list/lock/mmap cursor without pulling the kernel
 * slab, paging, SHMEM, or filesystem implementations into the host test.
 */

#include <stdint.h>
#include <stdio.h>

#include "kernel/mm/aspace.h"
#include "kernel/mm/vma.h"

static int passed = 0, failed = 0, tn = 0;

#define RUN(f) do { \
    int _failed_before = failed; \
    f(); \
    tn++; \
    if (failed == _failed_before) passed++; \
} while (0)

#define CHECK(c) do { \
    if (!(c)) { \
        printf("  FAIL L%d: %s\n", __LINE__, #c); \
        failed++; \
    } \
} while (0)

#define CHECK_EQ(a, e) do { \
    long long _a = (long long)(a); \
    long long _e = (long long)(e); \
    if (_a != _e) { \
        printf("  FAIL L%d: %s = %lld, want %lld\n", \
               __LINE__, #a, _a, _e); \
        failed++; \
    } \
} while (0)

#define SPACE_A 0x001234000ULL
#define SPACE_B 0x005678000ULL

/* Host-test lock helpers.  They exercise ownership/aliasing of the lock
 * embedded in address_space_t; they do not replace tests for the kernel's
 * IRQ-save spinlock implementation or prove SMP scheduling behaviour. */
static void test_lock(spinlock_t *lock) {
    while (__sync_lock_test_and_set(&lock->locked, 1)) {
    }
}

static void test_unlock(spinlock_t *lock) {
    __sync_lock_release(&lock->locked);
}

static void init_test_vma(vma_t *v, uint64_t start, uint64_t end) {
    v->va_start = start;
    v->va_end = end;
    v->flags = VMA_ANON | VMA_READ | VMA_WRITE;
    v->file = NULL;
    v->file_off = 0;
    v->shmid = 0;
    v->next = NULL;
}

static void set_vma_list(address_space_t *as, vma_t *head) {
    test_lock(&as->vma_lock);
    as->vma_list = head;
    test_unlock(&as->vma_lock);
}

static void test_single_owner(void) {
    address_space_t as;

    CHECK_EQ(address_space_init(&as, SPACE_A), 0);
    CHECK_EQ(as.pml4_phys, SPACE_A);
    CHECK_EQ(address_space_refs(&as), 1);
    CHECK(as.vma_list == NULL);
    CHECK_EQ(as.vma_lock.locked, 0);
    CHECK_EQ(as.mmap_next, 0);
    CHECK(as.shm_attachments == NULL);

    CHECK_EQ(address_space_put(&as), 1); /* exactly one final owner */
    CHECK_EQ(address_space_refs(&as), 0);
    CHECK_EQ(address_space_put(&as), 0); /* duplicate put is refused */
}

static void test_kernel_space_is_not_an_object(void) {
    address_space_t as;
    uint32_t refs_after = 123;

    CHECK_EQ(address_space_init(&as, 0), -1);
    CHECK_EQ(address_space_init(&as, SPACE_A + 1), -1); /* not page-aligned */
    CHECK_EQ(address_space_refs(NULL), 0);
    CHECK_EQ(address_space_get(NULL), -1);
    CHECK_EQ(address_space_put(NULL), 0);
    CHECK_EQ(address_space_put_snapshot(NULL, &refs_after), 0);
    CHECK_EQ(refs_after, 0);
}

static void test_clone_vm_sibling_dies_first(void) {
    address_space_t as;

    CHECK_EQ(address_space_init(&as, SPACE_A), 0);
    CHECK_EQ(address_space_get(&as), 0);
    CHECK_EQ(address_space_get(&as), 0);
    CHECK_EQ(address_space_refs(&as), 3);

    CHECK_EQ(address_space_put(&as), 0); /* worker A exits */
    CHECK_EQ(address_space_refs(&as), 2);
    CHECK_EQ(address_space_put(&as), 0); /* worker B exits */
    CHECK_EQ(address_space_refs(&as), 1);
    CHECK_EQ(address_space_put(&as), 1); /* main thread exits last */
    CHECK_EQ(address_space_refs(&as), 0);
}

static void test_exec_old_space_outlives_its_creator(void) {
    address_space_t old_as, new_as;

    CHECK_EQ(address_space_init(&old_as, SPACE_A), 0);
    CHECK_EQ(address_space_get(&old_as), 0); /* CLONE_VM sibling */
    CHECK_EQ(address_space_init(&new_as, SPACE_B), 0);

    CHECK_EQ(address_space_put(&old_as), 0); /* execing thread leaves old AS */
    CHECK_EQ(address_space_refs(&old_as), 1);
    CHECK_EQ(address_space_refs(&new_as), 1);
    CHECK_EQ(address_space_put(&old_as), 1); /* sibling is last old owner */
    CHECK_EQ(address_space_put(&new_as), 1); /* new image is independent */
}

static void test_put_snapshot_and_diagnostics(void) {
    address_space_t as;
    uint32_t refs_after = UINT32_MAX;
    uint64_t shared_before = aspace_shared_spaces();
    uint64_t last_before = aspace_last_puts();
    uint64_t double_before = aspace_double_puts();
    uint64_t live_before = aspace_live_spaces();

    CHECK_EQ(address_space_init(&as, SPACE_A), 0);
    CHECK_EQ(aspace_live_spaces(), live_before + 1);

    CHECK_EQ(address_space_get(&as), 0);
    CHECK_EQ(aspace_shared_spaces(), shared_before + 1);

    CHECK_EQ(address_space_put_snapshot(&as, &refs_after), 0);
    CHECK_EQ(refs_after, 1);
    CHECK_EQ(aspace_shared_spaces(), shared_before);

    CHECK_EQ(address_space_put_snapshot(&as, &refs_after), 1);
    CHECK_EQ(refs_after, 0);
    CHECK_EQ(aspace_live_spaces(), live_before);
    CHECK_EQ(aspace_last_puts(), last_before + 1);

    /* A put against a dead caller-owned test object is counted and refused. */
    refs_after = UINT32_MAX;
    CHECK_EQ(address_space_put_snapshot(&as, &refs_after), 0);
    CHECK_EQ(refs_after, 0);
    CHECK_EQ(aspace_double_puts(), double_before + 1);
    CHECK_EQ(aspace_untracked_puts(), 0);
}

static void test_object_metadata_is_independent(void) {
    address_space_t a, b;
    vma_t a_vma, b_vma;

    CHECK_EQ(address_space_init(&a, SPACE_A), 0);
    CHECK_EQ(address_space_init(&b, SPACE_B), 0);

    init_test_vma(&a_vma, USER_MMAP_BASE, USER_MMAP_BASE + 0x2000);
    init_test_vma(&b_vma, USER_MMAP_BASE + 0x4000,
                  USER_MMAP_BASE + 0x6000);

    a.mmap_next = USER_MMAP_BASE + 0x10000;
    b.mmap_next = USER_MMAP_BASE + 0x20000;
    set_vma_list(&a, &a_vma);
    set_vma_list(&b, &b_vma);

    CHECK(a.mmap_next != b.mmap_next);
    CHECK(a.vma_list == &a_vma);
    CHECK(b.vma_list == &b_vma);
    CHECK(a.vma_list != b.vma_list);
    CHECK(&a.vma_lock != &b.vma_lock);
    CHECK(a.shm_attachments == NULL && b.shm_attachments == NULL);

    CHECK_EQ(address_space_put(&a), 1);
    CHECK_EQ(address_space_put(&b), 1);
}

static void test_clone_vm_shares_vma_list_lock_and_cursor(void) {
    address_space_t as;
    address_space_t *thread_a_as;
    address_space_t *thread_b_as;
    vma_t first, second;

    CHECK_EQ(address_space_init(&as, SPACE_A), 0);
    CHECK_EQ(address_space_get(&as), 0); /* second TCB with CLONE_VM */

    /* Model the two TCB::aspace pointers.  CLONE_VM shares the object itself,
     * not copies of its VMA-list/cursor fields. */
    thread_a_as = &as;
    thread_b_as = &as;
    CHECK(thread_a_as == thread_b_as);
    CHECK(&thread_a_as->vma_lock == &thread_b_as->vma_lock);

    init_test_vma(&first, USER_MMAP_BASE, USER_MMAP_BASE + 0x2000);
    init_test_vma(&second, USER_MMAP_BASE + 0x4000,
                  USER_MMAP_BASE + 0x6000);
    first.next = &second;

    set_vma_list(thread_a_as, &first);
    CHECK(thread_b_as->vma_list == &first);
    CHECK(thread_b_as->vma_list->next == &second);

    /* A lock taken through one TCB's address_space is the same lock observed
     * through the other TCB's address_space pointer. */
    test_lock(&thread_a_as->vma_lock);
    CHECK_EQ(thread_b_as->vma_lock.locked, 1);
    test_unlock(&thread_b_as->vma_lock);
    CHECK_EQ(thread_a_as->vma_lock.locked, 0);

    /* mmap_next is one shared allocator cursor for all CLONE_VM siblings.
     * Cursor reservations are serialized by the same address-space lock. */
    test_lock(&thread_a_as->vma_lock);
    thread_a_as->mmap_next = USER_MMAP_BASE + 0x100000;
    CHECK_EQ(thread_b_as->mmap_next, USER_MMAP_BASE + 0x100000);
    thread_b_as->mmap_next += 0x3000;
    CHECK_EQ(thread_a_as->mmap_next, USER_MMAP_BASE + 0x103000);
    test_unlock(&thread_b_as->vma_lock);

    CHECK_EQ(address_space_refs(&as), 2);
    CHECK_EQ(address_space_put(&as), 0);
    CHECK_EQ(address_space_put(&as), 1);
}

static void test_fork_spaces_have_independent_vma_metadata(void) {
    address_space_t parent, child;
    vma_t parent_vma, child_vma;

    CHECK_EQ(address_space_init(&parent, SPACE_A), 0);
    CHECK_EQ(address_space_init(&child, SPACE_B), 0);

    init_test_vma(&parent_vma, USER_MMAP_BASE, USER_MMAP_BASE + 0x4000);
    init_test_vma(&child_vma, USER_MMAP_BASE, USER_MMAP_BASE + 0x4000);
    set_vma_list(&parent, &parent_vma);
    set_vma_list(&child, &child_vma);

    parent.mmap_next = USER_MMAP_BASE + 0x8000;
    child.mmap_next = USER_MMAP_BASE + 0x8000;

    CHECK(&parent != &child);
    CHECK(&parent.vma_lock != &child.vma_lock);
    CHECK(parent.vma_list == &parent_vma);
    CHECK(child.vma_list == &child_vma);
    CHECK(parent.vma_list != child.vma_list);

    /* Mutating the parent's list and cursor must not alter the child. */
    test_lock(&parent.vma_lock);
    init_test_vma(&parent_vma, USER_MMAP_BASE, USER_MMAP_BASE + 0x2000);
    parent.mmap_next += 0x4000;
    CHECK_EQ(parent.vma_lock.locked, 1);
    CHECK_EQ(child.vma_lock.locked, 0);
    test_unlock(&parent.vma_lock);

    CHECK_EQ(parent_vma.va_end, USER_MMAP_BASE + 0x2000);
    CHECK_EQ(child_vma.va_end, USER_MMAP_BASE + 0x4000);
    CHECK_EQ(parent.mmap_next, USER_MMAP_BASE + 0xC000);
    CHECK_EQ(child.mmap_next, USER_MMAP_BASE + 0x8000);

    CHECK_EQ(address_space_put(&parent), 1);
    CHECK_EQ(address_space_put(&child), 1);
}

static void test_many_independent_spaces(void) {
    address_space_t spaces[64];

    for (int i = 0; i < 64; i++) {
        CHECK_EQ(address_space_init(&spaces[i],
                 0x01000000ULL + (uint64_t)i * 0x1000ULL), 0);
        CHECK_EQ(address_space_get(&spaces[i]), 0);
        CHECK_EQ(spaces[i].vma_lock.locked, 0);
        CHECK(spaces[i].vma_list == NULL);
        CHECK_EQ(spaces[i].mmap_next, 0);
    }

    for (int i = 0; i < 64; i++) {
        CHECK_EQ(address_space_refs(&spaces[i]), 2);
        CHECK_EQ(address_space_put(&spaces[i]), 0);
        CHECK_EQ(address_space_put(&spaces[i]), 1);
    }
}

int main(void) {
    /* The helper is only legal when no address_space objects are live. */
    aspace_reset();

    printf("=== AuraLite address_space tests (G1b.1 + G1b.2) ===\n\n");
    RUN(test_single_owner);
    RUN(test_kernel_space_is_not_an_object);
    RUN(test_clone_vm_sibling_dies_first);
    RUN(test_exec_old_space_outlives_its_creator);
    RUN(test_put_snapshot_and_diagnostics);
    RUN(test_object_metadata_is_independent);
    RUN(test_clone_vm_shares_vma_list_lock_and_cursor);
    RUN(test_fork_spaces_have_independent_vma_metadata);
    RUN(test_many_independent_spaces);

    printf("\n=== Results: %d/%d passed, %d failed ===\n",
           passed, tn, failed);
    return failed == 0 ? 0 : 1;
}
