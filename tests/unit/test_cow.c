/*
 * test_cow.c — host model tests for the G1b.4 private/shared COW contract.
 *
 * This file deliberately models the PTE/PMM transitions instead of linking
 * privileged paging.c.  It covers the policy that must hold across fork and
 * mprotect; it is not a substitute for the QEMU integration gates.
 *
 * Pinned invariants:
 *   - every private present user mapping becomes COW at fork, including
 *     read-only and PROT_NONE leaves;
 *   - PAGE_FLAG_COW_WRITABLE records permission independently of COW;
 *   - a write fault may resolve only when the current mapping is writable
 *     according to the VMA/PTE snapshot;
 *   - MAP_SHARED mappings are not converted to COW;
 *   - a PROT_NONE leaf remains present and retains its frame.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int passed = 0, failed = 0, tn = 0;
#define RUN(f) do { int b = failed; f(); tn++; if (failed == b) passed++; } while (0)
#define CHECK(c) do { if (!(c)) { printf("  FAIL L%d: %s\n", __LINE__, #c); failed++; } } while (0)
#define CHECK_EQ(a,e) do { \
    long long _a = (long long)(a), _e = (long long)(e); \
    if (_a != _e) { \
        printf("  FAIL L%d: %s=%lld want %lld\n", __LINE__, #a, _a, _e); \
        failed++; \
    } \
} while (0)

/* ---- PTE/VMA constants mirrored from the x86-64 kernel ABI ---- */
#define PAGE_FLAG_PRESENT       (1ULL << 0)
#define PAGE_FLAG_WRITABLE      (1ULL << 1)
#define PAGE_FLAG_USER          (1ULL << 2)
#define PAGE_FLAG_COW           (1ULL << 9)
#define PAGE_FLAG_COW_WRITABLE  (1ULL << 10)
#define PAGE_FLAG_NO_EXEC       (1ULL << 63)
#define PAGE_SIZE_BYTES         4096ULL
#define PAGE_ADDR_MASK          0x000FFFFFFFFFF000ULL
#define PML4_USER_TOP           256

#define VMA_SHARED              (1u << 2)
#define VMA_READ                (1u << 3)
#define VMA_WRITE               (1u << 4)
#define PROT_READ               0x1u
#define PROT_WRITE              0x2u
#define PROT_EXEC               0x4u

#define PML4_INDEX(addr) (((addr) >> 39) & 0x1FF)

/* ---- Mock PMM with reference-counted frames ---- */
#define MOCK_NFRAMES 1024
static uint32_t mock_refcount[MOCK_NFRAMES];
static uint8_t mock_used[MOCK_NFRAMES];
static uint8_t mock_memory[MOCK_NFRAMES][PAGE_SIZE_BYTES];

static void mock_pmm_init(void) {
    memset(mock_refcount, 0, sizeof(mock_refcount));
    memset(mock_used, 0, sizeof(mock_used));
    memset(mock_memory, 0, sizeof(mock_memory));
    mock_used[0] = 1;
    mock_refcount[0] = 1;
}

static uint64_t mock_pmm_alloc_frame(void) {
    for (int i = 1; i < MOCK_NFRAMES; i++) {
        if (!mock_used[i]) {
            mock_used[i] = 1;
            mock_refcount[i] = 1;
            memset(mock_memory[i], 0, PAGE_SIZE_BYTES);
            return (uint64_t)i * PAGE_SIZE_BYTES;
        }
    }
    return 0;
}

static void mock_pmm_free_frame(uint64_t phys) {
    uint64_t idx = phys / PAGE_SIZE_BYTES;
    if (idx == 0 || idx >= MOCK_NFRAMES || !mock_used[idx]) return;
    if (mock_refcount[idx] > 1) {
        mock_refcount[idx]--;
        return;
    }
    mock_refcount[idx] = 0;
    mock_used[idx] = 0;
}

static int mock_pmm_inc_frame_ref(uint64_t phys) {
    uint64_t idx = phys / PAGE_SIZE_BYTES;
    if (idx == 0 || idx >= MOCK_NFRAMES || !mock_used[idx]) return -1;
    mock_refcount[idx]++;
    return 0;
}

static uint32_t mock_pmm_get_frame_refcount(uint64_t phys) {
    uint64_t idx = phys / PAGE_SIZE_BYTES;
    if (idx == 0 || idx >= MOCK_NFRAMES || !mock_used[idx]) return 0;
    return mock_refcount[idx];
}

/*
 * Model of paging_clone_user_space_locked() for one present leaf.
 * has_vma distinguishes normal VMA-backed mappings from bootstrap stack
 * leaves, whose PTE state is the permission source in the kernel.
 */
static int mock_paging_clone_pte(uint64_t *old_pte, uint64_t *new_pte,
                                 int shared, int has_vma,
                                 uint32_t vma_flags) {
    uint64_t opte = *old_pte;
    if (!(opte & PAGE_FLAG_PRESENT)) return 0;

    uint64_t old_phys = opte & PAGE_ADDR_MASK;
    uint64_t flags = opte & ~PAGE_ADDR_MASK;
    if (mock_pmm_inc_frame_ref(old_phys) != 0) return -1;

    if (!shared) {
        int may_write = has_vma
            ? ((vma_flags & VMA_WRITE) != 0)
            : ((flags & (PAGE_FLAG_WRITABLE |
                         PAGE_FLAG_COW_WRITABLE)) != 0);

        flags &= ~PAGE_FLAG_WRITABLE;
        flags |= PAGE_FLAG_COW;
        if (may_write)
            flags |= PAGE_FLAG_COW_WRITABLE;
        else
            flags &= ~PAGE_FLAG_COW_WRITABLE;
        *old_pte = old_phys | flags;
    }

    *new_pte = old_phys | flags;
    return 0;
}

static uint64_t mock_mprotect_pte(uint64_t pte, uint32_t prot) {
    uint64_t flags = PAGE_FLAG_PRESENT;
    if (prot != 0) flags |= PAGE_FLAG_USER;
    if (prot & PROT_WRITE) flags |= PAGE_FLAG_WRITABLE;
    if (!(prot & PROT_EXEC)) flags |= PAGE_FLAG_NO_EXEC;

    if (pte & PAGE_FLAG_COW) {
        flags &= ~PAGE_FLAG_WRITABLE;
        flags |= PAGE_FLAG_COW;
        if (prot & PROT_WRITE)
            flags |= PAGE_FLAG_COW_WRITABLE;
    }
    return (pte & PAGE_ADDR_MASK) | flags;
}

static int mock_paging_handle_cow_fault(uint64_t fault_addr,
                                        uint64_t err_code,
                                        uint64_t *pte,
                                        int has_vma,
                                        uint32_t vma_flags) {
    if ((err_code & 0x3ULL) != 0x3ULL) return 0;
    if (PML4_INDEX(fault_addr & ~(PAGE_SIZE_BYTES - 1ULL)) >= PML4_USER_TOP)
        return 0;
    if (!pte || !(*pte & PAGE_FLAG_PRESENT) ||
        !(*pte & PAGE_FLAG_USER) || !(*pte & PAGE_FLAG_COW) ||
        !(*pte & PAGE_FLAG_COW_WRITABLE))
        return 0;
    if (has_vma && (!(vma_flags & VMA_WRITE) || (vma_flags & VMA_SHARED)))
        return 0;

    uint64_t old_phys = *pte & PAGE_ADDR_MASK;
    uint64_t flags = (*pte & ~PAGE_ADDR_MASK) &
                     ~(PAGE_FLAG_COW | PAGE_FLAG_COW_WRITABLE);
    flags |= PAGE_FLAG_WRITABLE;

    uint32_t refs = mock_pmm_get_frame_refcount(old_phys);
    if (refs <= 1) {
        *pte = old_phys | flags;
        return 1;
    }

    uint64_t new_phys = mock_pmm_alloc_frame();
    if (!new_phys) return 0;
    memcpy(mock_memory[new_phys / PAGE_SIZE_BYTES],
           mock_memory[old_phys / PAGE_SIZE_BYTES], PAGE_SIZE_BYTES);
    *pte = new_phys | flags;
    mock_pmm_free_frame(old_phys);
    return 1;
}

static void test_private_writable_fork_and_copy(void) {
    mock_pmm_init();
    uint64_t frame = mock_pmm_alloc_frame();
    strcpy((char *)mock_memory[frame / PAGE_SIZE_BYTES], "private snapshot");

    uint64_t parent = frame | PAGE_FLAG_PRESENT | PAGE_FLAG_WRITABLE |
                      PAGE_FLAG_USER | PAGE_FLAG_NO_EXEC;
    uint64_t child = 0;
    CHECK_EQ(mock_paging_clone_pte(&parent, &child, 0, 1,
                                   VMA_WRITE), 0);
    CHECK((parent & PAGE_FLAG_COW) != 0);
    CHECK((parent & PAGE_FLAG_COW_WRITABLE) != 0);
    CHECK((parent & PAGE_FLAG_WRITABLE) == 0);
    CHECK((child & PAGE_FLAG_COW) != 0);
    CHECK((child & PAGE_FLAG_COW_WRITABLE) != 0);
    CHECK_EQ(mock_pmm_get_frame_refcount(frame), 2);

    CHECK_EQ(mock_paging_handle_cow_fault(0x100000, 0x3, &child,
                                          1, VMA_WRITE), 1);
    uint64_t child_frame = child & PAGE_ADDR_MASK;
    CHECK(child_frame != frame);
    CHECK((child & PAGE_FLAG_WRITABLE) != 0);
    CHECK((child & PAGE_FLAG_COW) == 0);
    CHECK((child & PAGE_FLAG_COW_WRITABLE) == 0);
    CHECK_EQ(strcmp((char *)mock_memory[child_frame / PAGE_SIZE_BYTES],
                    "private snapshot"), 0);
    CHECK_EQ(mock_pmm_get_frame_refcount(frame), 1);
    CHECK_EQ(mock_pmm_get_frame_refcount(child_frame), 1);
}

static void test_private_read_only_mapping_stays_private(void) {
    mock_pmm_init();
    uint64_t frame = mock_pmm_alloc_frame();
    strcpy((char *)mock_memory[frame / PAGE_SIZE_BYTES], "read only");

    uint64_t parent = frame | PAGE_FLAG_PRESENT | PAGE_FLAG_USER |
                      PAGE_FLAG_NO_EXEC;
    uint64_t child = 0;
    CHECK_EQ(mock_paging_clone_pte(&parent, &child, 0, 1, VMA_READ), 0);
    CHECK((parent & PAGE_FLAG_COW) != 0);
    CHECK((parent & PAGE_FLAG_COW_WRITABLE) == 0);
    CHECK((child & PAGE_FLAG_COW) != 0);
    CHECK((child & PAGE_FLAG_COW_WRITABLE) == 0);

    /* mprotect(PROT_WRITE) grants a future COW write, not direct write. */
    parent = mock_mprotect_pte(parent, PROT_READ | PROT_WRITE);
    CHECK((parent & PAGE_FLAG_COW) != 0);
    CHECK((parent & PAGE_FLAG_COW_WRITABLE) != 0);
    CHECK((parent & PAGE_FLAG_WRITABLE) == 0);
    CHECK_EQ(mock_paging_handle_cow_fault(0x110000, 0x3, &parent,
                                          1, VMA_WRITE), 1);
    CHECK((parent & PAGE_FLAG_WRITABLE) != 0);
    CHECK((parent & PAGE_FLAG_COW) == 0);
    CHECK_EQ(mock_pmm_get_frame_refcount(frame), 1); /* child still owns it */
}

static void test_mprotect_read_none_write_transitions(void) {
    mock_pmm_init();
    uint64_t frame = mock_pmm_alloc_frame();
    strcpy((char *)mock_memory[frame / PAGE_SIZE_BYTES], "protected bytes");

    uint64_t pte = frame | PAGE_FLAG_PRESENT | PAGE_FLAG_USER |
                   PAGE_FLAG_COW | PAGE_FLAG_COW_WRITABLE |
                   PAGE_FLAG_NO_EXEC;

    pte = mock_mprotect_pte(pte, PROT_READ);
    CHECK((pte & PAGE_FLAG_PRESENT) != 0);
    CHECK((pte & PAGE_FLAG_USER) != 0);
    CHECK((pte & PAGE_FLAG_COW) != 0);
    CHECK((pte & PAGE_FLAG_COW_WRITABLE) == 0);
    CHECK((pte & PAGE_FLAG_WRITABLE) == 0);
    CHECK_EQ(mock_paging_handle_cow_fault(0x120000, 0x3, &pte,
                                          1, VMA_READ), 0);

    pte = mock_mprotect_pte(pte, 0); /* PROT_NONE */
    CHECK((pte & PAGE_FLAG_PRESENT) != 0);
    CHECK((pte & PAGE_FLAG_USER) == 0);
    CHECK((pte & PAGE_FLAG_COW) != 0);
    CHECK((pte & PAGE_FLAG_COW_WRITABLE) == 0);
    CHECK_EQ(pte & PAGE_ADDR_MASK, frame);
    CHECK_EQ(mock_paging_handle_cow_fault(0x120000, 0x3, &pte,
                                          1, VMA_WRITE), 0);

    pte = mock_mprotect_pte(pte, PROT_READ);
    CHECK((pte & PAGE_FLAG_USER) != 0);
    CHECK((pte & PAGE_FLAG_COW) != 0);
    CHECK((pte & PAGE_FLAG_COW_WRITABLE) == 0);
    CHECK_EQ(pte & PAGE_ADDR_MASK, frame);

    pte = mock_mprotect_pte(pte, PROT_READ | PROT_WRITE);
    CHECK((pte & PAGE_FLAG_USER) != 0);
    CHECK((pte & PAGE_FLAG_WRITABLE) == 0);
    CHECK((pte & PAGE_FLAG_COW) != 0);
    CHECK((pte & PAGE_FLAG_COW_WRITABLE) != 0);
    CHECK_EQ(mock_paging_handle_cow_fault(0x120000, 0x3, &pte,
                                          1, VMA_WRITE), 1);
    CHECK((pte & PAGE_FLAG_WRITABLE) != 0);
    CHECK((pte & PAGE_FLAG_COW) == 0);
    CHECK_EQ(strcmp((char *)mock_memory[(pte & PAGE_ADDR_MASK) /
                                         PAGE_SIZE_BYTES],
                    "protected bytes"), 0);
}

static void test_shared_mapping_is_not_cow(void) {
    mock_pmm_init();
    uint64_t frame = mock_pmm_alloc_frame();
    uint64_t parent = frame | PAGE_FLAG_PRESENT | PAGE_FLAG_WRITABLE |
                      PAGE_FLAG_USER | PAGE_FLAG_NO_EXEC;
    uint64_t child = 0;

    CHECK_EQ(mock_paging_clone_pte(&parent, &child, 1, 1,
                                   VMA_SHARED | VMA_WRITE), 0);
    CHECK((parent & PAGE_FLAG_COW) == 0);
    CHECK((child & PAGE_FLAG_COW) == 0);
    CHECK((parent & PAGE_FLAG_WRITABLE) != 0);
    CHECK((child & PAGE_FLAG_WRITABLE) != 0);
    CHECK_EQ(parent & PAGE_ADDR_MASK, child & PAGE_ADDR_MASK);
    CHECK_EQ(mock_pmm_get_frame_refcount(frame), 2);
}

static void test_stack_leaf_without_vma_uses_pte_permission(void) {
    mock_pmm_init();
    uint64_t writable_frame = mock_pmm_alloc_frame();
    uint64_t read_only_frame = mock_pmm_alloc_frame();
    uint64_t parent_w = writable_frame | PAGE_FLAG_PRESENT |
                        PAGE_FLAG_USER | PAGE_FLAG_WRITABLE;
    uint64_t parent_ro = read_only_frame | PAGE_FLAG_PRESENT | PAGE_FLAG_USER;
    uint64_t child_w = 0, child_ro = 0;

    CHECK_EQ(mock_paging_clone_pte(&parent_w, &child_w, 0, 0, 0), 0);
    CHECK_EQ(mock_paging_clone_pte(&parent_ro, &child_ro, 0, 0, 0), 0);
    CHECK((child_w & PAGE_FLAG_COW_WRITABLE) != 0);
    CHECK((child_ro & PAGE_FLAG_COW_WRITABLE) == 0);
}

static void test_invalid_cow_faults_are_rejected(void) {
    mock_pmm_init();
    uint64_t frame = mock_pmm_alloc_frame();
    uint64_t pte = frame | PAGE_FLAG_PRESENT | PAGE_FLAG_USER |
                   PAGE_FLAG_COW | PAGE_FLAG_COW_WRITABLE;

    CHECK_EQ(mock_paging_handle_cow_fault(0x130000, 0x1, &pte,
                                          1, VMA_WRITE), 0);
    CHECK_EQ(mock_paging_handle_cow_fault(0xFFFFFFFF80000000ULL, 0x3, &pte,
                                          1, VMA_WRITE), 0);
    CHECK_EQ(mock_paging_handle_cow_fault(0x130000, 0x3, &pte,
                                          1, VMA_READ), 0);
    CHECK_EQ(mock_paging_handle_cow_fault(0x130000, 0x3, &pte,
                                          1, VMA_SHARED | VMA_WRITE), 0);

    uint64_t no_cow = frame | PAGE_FLAG_PRESENT | PAGE_FLAG_USER |
                      PAGE_FLAG_WRITABLE;
    CHECK_EQ(mock_paging_handle_cow_fault(0x130000, 0x3, &no_cow,
                                          1, VMA_WRITE), 0);
}

int main(void) {
    printf("=== AuraLite G1b.4 COW policy model tests ===\n\n");
    RUN(test_private_writable_fork_and_copy);
    RUN(test_private_read_only_mapping_stays_private);
    RUN(test_mprotect_read_none_write_transitions);
    RUN(test_shared_mapping_is_not_cow);
    RUN(test_stack_leaf_without_vma_uses_pte_permission);
    RUN(test_invalid_cow_faults_are_rejected);

    printf("\n=== Results: %d/%d passed, %d failed ===\n",
           passed, tn, failed);
    return failed == 0 ? 0 : 1;
}
