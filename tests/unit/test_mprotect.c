/*
 * test_mprotect.c — host tests of the real mprotect.c policy helpers.
 *
 * paging operations and TLB invalidation are stubbed, but the production
 * mprotect_update_vma_range() and mprotect_remap_present_pages() functions
 * are compiled directly from kernel/arch/x86_64/mprotect.c.
 */

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../../kernel/mm/vma.h"
#include "../../kernel/arch/x86_64/paging.h"

#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4
#define TEST_PAGES 4

static vma_t default_vma;
static int vma_clone_fail_after = -1;
static int vma_clone_calls;
static uint64_t fake_phys[TEST_PAGES];
static uint64_t fake_flags[TEST_PAGES];
static uint64_t protected_va[16];
static uint64_t protected_flags[16];
static uint64_t invalidated_va[16];
static int protect_calls;
static int invlpg_calls;
static int shoot_calls;
static uint64_t shoot_cr3;
static uint64_t shoot_va;
static uint32_t shoot_npages;

static int page_index(uint64_t virt) {
    assert(virt >= 0x1000);
    uint64_t index = (virt - 0x1000) / PAGE_SIZE_BYTES;
    assert(index < TEST_PAGES);
    return (int)index;
}

vma_t *vma_find(vma_t *list, uint64_t va) {
    while (list) {
        if (va >= list->va_start && va < list->va_end)
            return list;
        list = list->next;
    }
    return NULL;
}

/* Minimal owned-list helpers for testing the production VMA transaction. */
int vma_clone_entry(vma_t **list_head, const vma_t *source) {
    if (!list_head || !source) return -1;
    if (vma_clone_fail_after >= 0 &&
        vma_clone_calls >= vma_clone_fail_after)
        return -1;
    vma_clone_calls++;
    vma_t *copy = (vma_t *)malloc(sizeof(*copy));
    if (!copy) return -1;
    *copy = *source;
    copy->next = NULL;

    vma_t **tail = list_head;
    while (*tail) tail = &(*tail)->next;
    *tail = copy;
    return 0;
}

void vma_free_all(vma_t **list_head) {
    if (!list_head) return;
    vma_t *node = *list_head;
    while (node) {
        vma_t *next = node->next;
        free(node);
        node = next;
    }
    *list_head = NULL;
}

uint64_t paging_get_phys(uint64_t virt) {
    return fake_phys[page_index(virt)];
}

uint64_t paging_get_flags(uint64_t virt) {
    return fake_flags[page_index(virt)];
}

int paging_protect(uint64_t virt, uint64_t flags) {
    int index = page_index(virt);
    assert(protect_calls < (int)(sizeof(protected_va) / sizeof(protected_va[0])));
    protected_va[protect_calls] = virt;
    protected_flags[protect_calls] = flags;
    protect_calls++;
    fake_flags[index] = flags;
    return 0;
}

static void record_invlpg(uint64_t va) {
    assert(invlpg_calls < (int)(sizeof(invalidated_va) / sizeof(invalidated_va[0])));
    invalidated_va[invlpg_calls++] = va;
}

#define MPROTECT_INVLPG(va) record_invlpg(va)
#include "../../kernel/arch/x86_64/mprotect.c"

uint64_t tlb_current_asid(void) { return 0x111000; }
void tlb_shootdown_range(uint64_t cr3, uint64_t va, uint32_t npages) {
    shoot_calls++;
    shoot_cr3 = cr3;
    shoot_va = va;
    shoot_npages = npages;
}

static vma_t *new_vma(uint64_t start, uint64_t end, uint32_t flags) {
    vma_t *v = (vma_t *)calloc(1, sizeof(*v));
    assert(v);
    v->va_start = start;
    v->va_end = end;
    v->flags = flags;
    return v;
}

static void reset_state(void) {
    memset(&default_vma, 0, sizeof(default_vma));
    default_vma.va_start = 0x1000;
    default_vma.va_end = 0x1000 + TEST_PAGES * PAGE_SIZE_BYTES;
    default_vma.flags = VMA_ANON | VMA_READ | VMA_WRITE;
    memset(fake_phys, 0, sizeof(fake_phys));
    memset(fake_flags, 0, sizeof(fake_flags));
    memset(protected_va, 0, sizeof(protected_va));
    memset(protected_flags, 0, sizeof(protected_flags));
    memset(invalidated_va, 0, sizeof(invalidated_va));
    protect_calls = 0;
    invlpg_calls = 0;
    shoot_calls = 0;
    shoot_cr3 = 0;
    shoot_va = 0;
    shoot_npages = 0;
}

static void check_one_shootdown(uint64_t va, uint32_t pages) {
    assert(shoot_calls == 1);
    assert(shoot_cr3 == 0x111000);
    assert(shoot_va == va);
    assert(shoot_npages == pages);
}

static void test_vma_permission_update_is_transactional(void) {
    vma_t *second = new_vma(0x2000, 0x3000, VMA_FILE | VMA_READ | VMA_EXEC);
    vma_t *first = new_vma(0x1000, 0x2000, VMA_ANON | VMA_READ | VMA_WRITE);
    first->next = second;

    vma_t *list = first;
    assert(mprotect_update_vma_range(&list, 0x1000, 0x2000, PROT_READ) == 0);
    assert(list != first); /* replacement list committed, old nodes released */
    assert(list->va_start == 0x1000 && list->va_end == 0x2000);
    assert(list->flags == (VMA_ANON | VMA_READ));
    assert(list->next);
    assert(list->next->va_start == 0x2000 && list->next->va_end == 0x3000);
    assert(list->next->flags == (VMA_FILE | VMA_READ));
    assert(list->next->next == NULL);
    vma_free_all(&list);
}

static void test_vma_clone_oom_leaves_original_list_intact(void) {
    vma_t *original = new_vma(0x1000, 0x4000,
                               VMA_ANON | VMA_READ | VMA_WRITE);
    vma_t *list = original;

    vma_clone_calls = 0;
    vma_clone_fail_after = 1; /* left fragment succeeds; middle fails */
    assert(mprotect_update_vma_range(&list, 0x2000, 0x1000, PROT_READ) != 0);
    assert(list == original);
    assert(list->va_start == 0x1000 && list->va_end == 0x4000);
    assert(list->flags == (VMA_ANON | VMA_READ | VMA_WRITE));
    assert(list->next == NULL);

    vma_clone_fail_after = -1;
    vma_free_all(&list);
}

static void test_vma_gap_rejection_leaves_original_list_intact(void) {
    vma_t *second = new_vma(0x3000, 0x4000, VMA_ANON | VMA_READ);
    vma_t *first = new_vma(0x1000, 0x2000, VMA_ANON | VMA_READ);
    first->next = second;

    vma_t *list = first;
    assert(mprotect_update_vma_range(&list, 0x1000, 0x3000, PROT_READ) != 0);
    assert(list == first);
    assert(list->next == second);
    vma_free_all(&list);
}

static void test_normal_read_only_remap_and_range_shootdown(void) {
    reset_state();
    fake_phys[0] = 0xA000;
    fake_flags[0] = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_WRITABLE;
    fake_phys[2] = 0xB000;
    fake_flags[2] = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_WRITABLE;

    mprotect_remap_present_pages(&default_vma, 0x1000, 0x3000, PROT_READ);

    uint64_t expected = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_NO_EXEC;
    assert(protect_calls == 2);
    assert(protected_va[0] == 0x1000 && protected_flags[0] == expected);
    assert(protected_va[1] == 0x3000 && protected_flags[1] == expected);
    assert(fake_phys[0] == 0xA000 && fake_phys[2] == 0xB000);
    assert(invlpg_calls == 2);
    assert(invalidated_va[0] == 0x1000 && invalidated_va[1] == 0x3000);
    check_one_shootdown(0x1000, 3);
}

static void test_cow_prot_read_and_prot_write_keep_hardware_read_only(void) {
    reset_state();
    fake_phys[0] = 0xA000;
    fake_flags[0] = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_COW |
                    PAGE_FLAG_COW_WRITABLE | PAGE_FLAG_NO_EXEC;

    mprotect_remap_present_pages(&default_vma, 0x1000, 0x1000, PROT_READ);
    uint64_t flags = fake_flags[0];
    assert((flags & PAGE_FLAG_PRESENT) != 0);
    assert((flags & PAGE_FLAG_USER) != 0);
    assert((flags & PAGE_FLAG_COW) != 0);
    assert((flags & PAGE_FLAG_COW_WRITABLE) == 0);
    assert((flags & PAGE_FLAG_WRITABLE) == 0);
    assert(fake_phys[0] == 0xA000);

    reset_state();
    fake_phys[0] = 0xA000;
    fake_flags[0] = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_COW |
                    PAGE_FLAG_NO_EXEC;
    mprotect_remap_present_pages(&default_vma, 0x1000, 0x1000,
                                 PROT_READ | PROT_WRITE);
    flags = fake_flags[0];
    assert((flags & PAGE_FLAG_COW) != 0);
    assert((flags & PAGE_FLAG_COW_WRITABLE) != 0);
    assert((flags & PAGE_FLAG_WRITABLE) == 0);
    assert((flags & PAGE_FLAG_USER) != 0);
    assert(fake_phys[0] == 0xA000);
    check_one_shootdown(0x1000, 1);
}

static void test_prot_none_keeps_present_frame_and_restore_access(void) {
    reset_state();
    fake_phys[0] = 0xA000;
    fake_flags[0] = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_COW |
                    PAGE_FLAG_COW_WRITABLE | PAGE_FLAG_NO_EXEC;

    mprotect_remap_present_pages(&default_vma, 0x1000, 0x1000, 0);
    uint64_t flags = fake_flags[0];
    assert(fake_phys[0] == 0xA000);
    assert((flags & PAGE_FLAG_PRESENT) != 0);
    assert((flags & PAGE_FLAG_USER) == 0);
    assert((flags & PAGE_FLAG_COW) != 0);
    assert((flags & PAGE_FLAG_COW_WRITABLE) == 0);
    assert((flags & PAGE_FLAG_WRITABLE) == 0);
    check_one_shootdown(0x1000, 1);

    uint64_t prot_none_flags = fake_flags[0];
    reset_state();
    fake_phys[0] = 0xA000;
    fake_flags[0] = prot_none_flags;
    mprotect_remap_present_pages(&default_vma, 0x1000, 0x1000, PROT_READ);
    flags = fake_flags[0];
    assert(fake_phys[0] == 0xA000);
    assert((flags & PAGE_FLAG_PRESENT) != 0);
    assert((flags & PAGE_FLAG_USER) != 0);
    assert((flags & PAGE_FLAG_COW) != 0);
    assert((flags & PAGE_FLAG_COW_WRITABLE) == 0);
}

static void test_shared_file_write_uses_fault_path_but_shared_anon_is_writable(void) {
    reset_state();
    fake_phys[0] = 0xA000;
    fake_flags[0] = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_NO_EXEC;
    vma_t shared_file = {
        .va_start = 0x1000, .va_end = 0x2000,
        .flags = VMA_FILE | VMA_SHARED | VMA_READ | VMA_WRITE
    };

    mprotect_remap_present_pages(&shared_file, 0x1000, 0x1000,
                                 PROT_READ | PROT_WRITE);
    assert((fake_flags[0] & PAGE_FLAG_WRITABLE) == 0);
    assert((fake_flags[0] & PAGE_FLAG_COW) == 0);

    reset_state();
    fake_phys[0] = 0xA000;
    fake_flags[0] = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_NO_EXEC;
    vma_t shared_anon = {
        .va_start = 0x1000, .va_end = 0x2000,
        .flags = VMA_ANON | VMA_SHARED | VMA_READ | VMA_WRITE
    };

    mprotect_remap_present_pages(&shared_anon, 0x1000, 0x1000,
                                 PROT_READ | PROT_WRITE);
    assert((fake_flags[0] & PAGE_FLAG_WRITABLE) != 0);
    assert((fake_flags[0] & PAGE_FLAG_COW) == 0);
}

static void test_exec_flags_and_absent_pages(void) {
    reset_state();
    fake_phys[0] = 0xA000;
    fake_flags[0] = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_NO_EXEC;
    fake_phys[1] = 0;

    mprotect_remap_present_pages(&default_vma, 0x1000, 0x2000,
                                 PROT_READ | PROT_WRITE | PROT_EXEC);
    assert(protect_calls == 1);
    assert((fake_flags[0] & PAGE_FLAG_WRITABLE) != 0);
    assert((fake_flags[0] & PAGE_FLAG_NO_EXEC) == 0);
    assert((fake_flags[0] & PAGE_FLAG_USER) != 0);
    assert(invlpg_calls == 1);
    check_one_shootdown(0x1000, 2);
}

int main(void) {
    test_vma_permission_update_is_transactional();
    test_vma_clone_oom_leaves_original_list_intact();
    test_vma_gap_rejection_leaves_original_list_intact();
    test_normal_read_only_remap_and_range_shootdown();
    test_cow_prot_read_and_prot_write_keep_hardware_read_only();
    test_prot_none_keeps_present_frame_and_restore_access();
    test_shared_file_write_uses_fault_path_but_shared_anon_is_writable();
    test_exec_flags_and_absent_pages();
    return 0;
}
