/* test_tlb_policy.c — host tests for the G1b.4.4 shootdown policy core.
 *
 * The mailbox/IPI implementation requires LAPIC and privileged CR3/INVLPG
 * operations, so this test exercises the production pure decision helpers in
 * tlb_policy.h. It covers handler action selection, lost/coalesced requests,
 * wrap-safe acknowledgement ordering, and target filtering. The QEMU SMP
 * integration tests remain responsible for actual delivery and completion.
 */
#include <stdint.h>
#include <stdio.h>

#include "../../kernel/arch/x86_64/tlb_policy.h"

static int passed = 0;
static int failed = 0;

#define CHECK(cond, ...) do {                       \
        if (cond) { passed++; }                     \
        else {                                      \
            failed++;                               \
            printf("FAIL: ");                       \
            printf(__VA_ARGS__);                    \
            printf("\n");                           \
        }                                           \
    } while (0)

static void test_handler_decision(void) {
    CHECK(tlb_policy_decide(7, 7, 1, TLB_INVLPG_MAX) == TLB_ACT_SPURIOUS,
          "seq == last is spurious");
    CHECK(tlb_policy_decide(8, 7, 1, TLB_INVLPG_MAX) == TLB_ACT_RANGED,
          "one page -> ranged");
    CHECK(tlb_policy_decide(8, 7, TLB_INVLPG_MAX, TLB_INVLPG_MAX)
              == TLB_ACT_RANGED,
          "exactly INVLPG_MAX pages -> ranged");
    CHECK(tlb_policy_decide(8, 7, 0, TLB_INVLPG_MAX) == TLB_ACT_FULL,
          "npages 0 (whole address space) -> full");
    CHECK(tlb_policy_decide(8, 7, TLB_INVLPG_MAX + 1, TLB_INVLPG_MAX)
              == TLB_ACT_FULL,
          "INVLPG_MAX+1 pages -> full");
}

static void test_coalesced_sequence_gaps(void) {
    CHECK(tlb_policy_sequence_gap(9, 7) == 1,
          "a two-step sequence jump is a gap");
    CHECK(tlb_policy_sequence_gap(1000, 7) == 1,
          "a large sequence jump is a gap");
    CHECK(tlb_policy_sequence_gap(8, 7) == 0,
          "one published request is not a gap");
    CHECK(tlb_policy_sequence_gap(7, 7) == 0,
          "an unchanged sequence is not a gap");
    CHECK(tlb_policy_decide(9, 7, 1, TLB_INVLPG_MAX) == TLB_ACT_FULL,
          "coalesced payload must force full invalidation");

    /* Unsigned distance remains correct across UINT64 wrap. */
    CHECK(tlb_policy_sequence_gap(0, UINT64_MAX) == 0,
          "UINT64_MAX -> 0 is one request, not a gap");
    CHECK(tlb_policy_sequence_gap(1, UINT64_MAX) == 1,
          "UINT64_MAX -> 1 means one overwritten request");
    CHECK(tlb_policy_decide(1, UINT64_MAX, 1, TLB_INVLPG_MAX)
              == TLB_ACT_FULL,
          "wrapped sequence gap still forces full invalidation");
}

static void test_acknowledgement_ordering(void) {
    CHECK(tlb_policy_seq_reached(5, 5) == 1,
          "ack equal to requested sequence is complete");
    CHECK(tlb_policy_seq_reached(6, 5) == 1,
          "a later completed sequence subsumes an earlier request");
    CHECK(tlb_policy_seq_reached(4, 5) == 0,
          "an older ack does not satisfy the wait");
    CHECK(tlb_policy_seq_reached(0, UINT64_MAX) == 1,
          "ack sequence wrap: zero has reached UINT64_MAX");
    CHECK(tlb_policy_seq_reached(UINT64_MAX, 0) == 0,
          "pre-wrap ack has not reached a post-wrap request");
}

static void test_target_filter(void) {
    CHECK(tlb_policy_target_wanted(0, 0) == 1,
          "kernel range, unknown cpu");
    CHECK(tlb_policy_target_wanted(0, 0x1000) == 1,
          "kernel range, any cpu");
    CHECK(tlb_policy_target_wanted(0x5000, 0) == 1,
          "unknown target -> send");
    CHECK(tlb_policy_target_wanted(0x5000, 0x5000) == 1,
          "same address space -> send");
    CHECK(tlb_policy_target_wanted(0x5000, 0x9000) == 0,
          "different CR3 without PCID -> skip");
}

int main(void) {
    printf("=== G1b.4 TLB shootdown policy tests ===\n\n");
    test_handler_decision();
    test_coalesced_sequence_gaps();
    test_acknowledgement_ordering();
    test_target_filter();

    printf("\n%d passed, %d failed\n", passed, failed);
    if (failed == 0) printf("=== ALL TESTS PASSED ===\n");
    return failed ? 1 : 0;
}
