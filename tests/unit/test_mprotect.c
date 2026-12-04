/*
 * Host unit test for kernel/arch/x86_64/mprotect.c.
 *
 * G1b (commit b5374f6) made the mprotect helpers operate on an explicit,
 * caller-locked address-space VMA list:
 *   mprotect_update_vma_range(vma_t **list_head, addr, len, prot)
 *     -- transactional: checks coverage, builds a complete replacement list
 *        with vma_clone_entry(), and only then swaps it in and frees the old
 *        one with vma_free_all();
 *   mprotect_remap_present_pages(vma_t *list, addr, len, prot)
 *     -- rewrites PTE flags with paging_protect(), keeps COW pages read-only,
 *        keeps shared file pages write-faulting, then one ranged shootdown.
 * The stubs below model exactly those dependencies.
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

#define NPAGES 8
static uint64_t fake_phys[NPAGES];
static uint64_t fake_flags[NPAGES];
static uint64_t prot_va[NPAGES];
static uint64_t prot_flags[NPAGES];
static uint64_t invalidated_va[NPAGES];
static int prot_calls;
static int invlpg_calls;
static int ipi_calls;
static uint8_t last_ipi_vector;

/* ---- VMA list stubs (kernel/mm/vma.c semantics, no backing objects) ---- */
static int live_vmas;          /* allocated and not yet freed */
static int clone_fail_after;   /* -1 = never; otherwise fail the Nth+1 clone */
static int clone_calls;

vma_t *vma_find(vma_t *list, uint64_t va) {
    while (list) {
        if (va >= list->va_start && va < list->va_end) return list;
        list = list->next;
    }
    return NULL;
}

int vma_clone_entry(vma_t **list_head, const vma_t *source) {
    if (!list_head || !source || source->va_start >= source->va_end)
        return -1;
    if (clone_fail_after >= 0 && clone_calls++ >= clone_fail_after)
        return -12;                                    /* -ENOMEM */
    vma_t *copy = malloc(sizeof(*copy));
    assert(copy);
    *copy = *source;
    copy->next = NULL;
    vma_t **pp = list_head;
    while (*pp && (*pp)->va_start < copy->va_start) pp = &(*pp)->next;
    copy->next = *pp;
    *pp = copy;
    live_vmas++;
    return 0;
}

void vma_free_all(vma_t **list_head) {
    vma_t *v = *list_head;
    while (v) {
        vma_t *n = v->next;
        free(v);
        live_vmas--;
        v = n;
    }
    *list_head = NULL;
}

/* ---- paging / TLB stubs ---- */
static int page_idx(uint64_t va) {
    int i = (int)((va - 0x1000) / PAGE_SIZE_BYTES);
    assert(i >= 0 && i < NPAGES);
    return i;
}
uint64_t paging_get_phys(uint64_t virt)  { return fake_phys[page_idx(virt)]; }
uint64_t paging_get_flags(uint64_t virt) { return fake_flags[page_idx(virt)]; }
int paging_protect(uint64_t virt, uint64_t flags) {
    prot_va[prot_calls] = virt;
    prot_flags[prot_calls] = flags;
    prot_calls++;
    fake_flags[page_idx(virt)] = flags;
    return 0;
}
void lapic_send_ipi_all_excluding_self(uint8_t vector) {
    ipi_calls++;
    last_ipi_vector = vector;
}

static void record_invlpg(uint64_t va) {
    invalidated_va[invlpg_calls++] = va;
}

#define MPROTECT_INVLPG(va) record_invlpg(va)
#include "../../kernel/arch/x86_64/mprotect.c"

/* OPT_PLAN O5: mprotect requests a RANGED shootdown of the touched window. */
static uint64_t shoot_cr3, shoot_va;
static uint32_t shoot_npages;
uint64_t tlb_current_asid(void) { return 0x111000; }
void tlb_shootdown_range(uint64_t cr3, uint64_t va, uint32_t npages) {
    ipi_calls++;
    last_ipi_vector = IPI_TLB_SHOOTDOWN_VECTOR;
    shoot_cr3 = cr3;
    shoot_va = va;
    shoot_npages = npages;
}

static void reset_state(void) {
    memset(fake_phys, 0, sizeof(fake_phys));
    memset(fake_flags, 0, sizeof(fake_flags));
    memset(prot_va, 0, sizeof(prot_va));
    memset(prot_flags, 0, sizeof(prot_flags));
    memset(invalidated_va, 0, sizeof(invalidated_va));
    prot_calls = invlpg_calls = ipi_calls = 0;
    last_ipi_vector = 0;
    shoot_cr3 = shoot_va = 0;
    shoot_npages = 0;
    clone_fail_after = -1;
    clone_calls = 0;
}

static vma_t *add(vma_t **list, uint64_t s, uint64_t e, uint32_t flags) {
    vma_t v;
    memset(&v, 0, sizeof(v));
    v.va_start = s; v.va_end = e; v.flags = flags;
    assert(vma_clone_entry(list, &v) == 0);
    return vma_find(*list, s);
}

static int count(vma_t *l) { int n = 0; for (; l; l = l->next) n++; return n; }

static void test_updates_multiple_vmas(void) {
    reset_state();
    vma_t *list = NULL;
    add(&list, 0x1000, 0x2000, VMA_ANON | VMA_READ | VMA_WRITE);
    add(&list, 0x2000, 0x3000, VMA_FILE | VMA_READ | VMA_EXEC);
    vma_t *old_head = list;

    assert(mprotect_update_vma_range(&list, 0x1000, 0x2000, PROT_READ) == 0);
    assert(list != old_head);                 /* a replacement list */
    assert(count(list) == 2 && live_vmas == 2);
    assert(list->va_start == 0x1000 && list->flags == (VMA_ANON | VMA_READ));
    assert(list->next->va_start == 0x2000 &&
           list->next->flags == (VMA_FILE | VMA_READ));
    vma_free_all(&list);
    assert(live_vmas == 0);
}

static void test_splits_one_vma(void) {
    reset_state();
    vma_t *list = NULL;
    vma_t *v = add(&list, 0x1000, 0x5000, VMA_FILE | VMA_READ | VMA_WRITE);
    v->file_off = 0x10000;

    assert(mprotect_update_vma_range(&list, 0x2000, 0x2000, PROT_READ) == 0);
    assert(count(list) == 3 && live_vmas == 3);
    vma_t *l = list, *m = l->next, *r = m->next;
    assert(l->va_start == 0x1000 && l->va_end == 0x2000 &&
           l->flags == (VMA_FILE | VMA_READ | VMA_WRITE) && l->file_off == 0x10000);
    assert(m->va_start == 0x2000 && m->va_end == 0x4000 &&
           m->flags == (VMA_FILE | VMA_READ) && m->file_off == 0x11000);
    assert(r->va_start == 0x4000 && r->va_end == 0x5000 &&
           r->flags == (VMA_FILE | VMA_READ | VMA_WRITE) && r->file_off == 0x13000);
    vma_free_all(&list);
    assert(live_vmas == 0);
}

static void test_rejects_gaps_and_bad_args(void) {
    reset_state();
    vma_t *list = NULL;
    add(&list, 0x1000, 0x2000, VMA_READ);
    add(&list, 0x3000, 0x4000, VMA_READ);
    vma_t *head = list;

    assert(mprotect_update_vma_range(&list, 0x1000, 0x3000, PROT_READ) != 0);
    assert(mprotect_update_vma_range(&list, 0x1001, 0x1000, PROT_READ) != 0);
    assert(mprotect_update_vma_range(&list, 0x1000, 0x0800, PROT_READ) != 0);
    assert(mprotect_update_vma_range(&list, 0x1000, 0, PROT_READ) != 0);
    assert(mprotect_update_vma_range(NULL, 0x1000, 0x1000, PROT_READ) != 0);
    /* nothing touched on failure */
    assert(list == head && count(list) == 2 && live_vmas == 2);
    assert(list->flags == VMA_READ && list->next->flags == VMA_READ);
    vma_free_all(&list);
}

static void test_transactional_on_oom(void) {
    reset_state();
    vma_t *list = NULL;
    add(&list, 0x1000, 0x2000, VMA_ANON | VMA_READ | VMA_WRITE);
    add(&list, 0x2000, 0x5000, VMA_ANON | VMA_READ | VMA_WRITE);
    vma_t *head = list;
    int before = live_vmas;

    /* Fail the 3rd clone, i.e. in the middle of splitting the second VMA. */
    clone_fail_after = 2;
    assert(mprotect_update_vma_range(&list, 0x3000, 0x1000, PROT_READ) != 0);
    assert(list == head);                      /* original list kept */
    assert(live_vmas == before);               /* partial new list freed */
    assert(list->flags == (VMA_ANON | VMA_READ | VMA_WRITE));
    assert(list->next->flags == (VMA_ANON | VMA_READ | VMA_WRITE));
    clone_fail_after = -1;
    vma_free_all(&list);
    assert(live_vmas == 0);
}

static void test_remap_protects_and_shoots_down(void) {
    reset_state();
    vma_t *list = NULL;
    add(&list, 0x1000, 0x4000, VMA_ANON | VMA_READ);
    fake_phys[0] = 0xA000;
    fake_phys[1] = 0;                          /* not present: skipped */
    fake_phys[2] = 0xB000;

    mprotect_remap_present_pages(list, 0x1000, 0x3000, PROT_READ);
    const uint64_t ro = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_NO_EXEC;
    assert(prot_calls == 2);
    assert(prot_va[0] == 0x1000 && prot_flags[0] == ro);
    assert(prot_va[1] == 0x3000 && prot_flags[1] == ro);
    assert(invlpg_calls == 2);
    assert(invalidated_va[0] == 0x1000 && invalidated_va[1] == 0x3000);
    assert(ipi_calls == 1 && last_ipi_vector == IPI_TLB_SHOOTDOWN_VECTOR);
    assert(shoot_cr3 == 0x111000 && shoot_va == 0x1000 && shoot_npages == 3);
    vma_free_all(&list);
}

static void test_exec_and_write_flags(void) {
    reset_state();
    vma_t *list = NULL;
    add(&list, 0x1000, 0x2000, VMA_ANON | VMA_READ | VMA_WRITE | VMA_EXEC);
    fake_phys[0] = 0xA000;

    mprotect_remap_present_pages(list, 0x1000, 0x1000,
                                 PROT_READ | PROT_WRITE | PROT_EXEC);
    assert(prot_calls == 1);
    assert(prot_flags[0] == (PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_WRITABLE));
    assert(ipi_calls == 1);
    vma_free_all(&list);
}

static void test_cow_page_stays_read_only(void) {
    reset_state();
    vma_t *list = NULL;
    add(&list, 0x1000, 0x2000, VMA_ANON | VMA_READ);
    fake_phys[0] = 0xA000;
    fake_flags[0] = PAGE_FLAG_PRESENT | PAGE_FLAG_USER | PAGE_FLAG_COW;

    mprotect_remap_present_pages(list, 0x1000, 0x1000, PROT_READ | PROT_WRITE);
    assert(prot_calls == 1);
    assert(!(prot_flags[0] & PAGE_FLAG_WRITABLE));
    assert(prot_flags[0] & PAGE_FLAG_COW);
    vma_free_all(&list);
}

static void test_shared_file_write_keeps_faulting(void) {
    reset_state();
    vma_t *list = NULL;
    add(&list, 0x1000, 0x2000, VMA_FILE | VMA_SHARED | VMA_READ);
    add(&list, 0x2000, 0x3000, VMA_SHMEM | VMA_FILE | VMA_SHARED | VMA_READ);
    fake_phys[0] = 0xA000;
    fake_phys[1] = 0xB000;

    mprotect_remap_present_pages(list, 0x1000, 0x2000, PROT_READ | PROT_WRITE);
    assert(prot_calls == 2);
    /* shared file page: dirty tracking needs the write fault */
    assert(!(prot_flags[0] & PAGE_FLAG_WRITABLE));
    /* shmem is not page-cache backed: writable directly */
    assert(prot_flags[1] & PAGE_FLAG_WRITABLE);
    vma_free_all(&list);
}

static void test_remap_nothing_present_no_shootdown(void) {
    reset_state();
    vma_t *list = NULL;
    add(&list, 0x1000, 0x3000, VMA_ANON | VMA_READ);
    mprotect_remap_present_pages(list, 0x1000, 0x2000, PROT_READ);
    assert(prot_calls == 0 && invlpg_calls == 0 && ipi_calls == 0);
    mprotect_remap_present_pages(NULL, 0x1000, 0x2000, PROT_READ);
    assert(prot_calls == 0 && ipi_calls == 0);
    vma_free_all(&list);
}

int main(void) {
    test_updates_multiple_vmas();
    test_splits_one_vma();
    test_rejects_gaps_and_bad_args();
    test_transactional_on_oom();
    test_remap_protects_and_shoots_down();
    test_exec_and_write_flags();
    test_cow_page_stays_read_only();
    test_shared_file_write_keeps_faulting();
    test_remap_nothing_present_no_shootdown();
    return 0;
}
