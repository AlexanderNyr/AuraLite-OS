/* isr.c — top-level interrupt/exception dispatcher (called from isr.asm). */

#include <stdint.h>
#include "kernel/arch/x86_64/isr.h"
#include "kernel/lib/abi_probe.h"
#include "kernel/arch/x86_64/irq.h"
#include "kernel/arch/x86_64/cpu.h"
#include "kernel/arch/x86_64/lapic.h"
#include "kernel/arch/x86_64/msi.h"
#include "kernel/arch/x86_64/paging.h"
#include "kernel/arch/x86_64/diagnostics.h"
#include "kernel/proc/scheduler.h"
#include "kernel/proc/thread.h"
#include "kernel/proc/guard.h"
#include "kernel/proc/signal.h"
#include "kernel/proc/usercopy.h"
#include "kernel/mm/vma.h"
#include "kernel/mm/aspace.h"
#include "kernel/lib/spinlock.h"
#include "kernel/lib/kprintf.h"
#include "kernel/lib/assert.h"
#include "kernel/lib/bsod.h"

/* Map a Ring-3 CPU exception vector to the POSIX signal it raises. */
static int exception_to_signal(uint64_t vec) {
    switch (vec) {
    case 0:  return SIGFPE;    /* #DE divide error */
    case 3:  return SIGTRAP;   /* #BP breakpoint */
    case 4:  return SIGFPE;    /* #OF overflow */
    case 6:  return SIGILL;    /* #UD invalid opcode */
    case 13: return SIGSEGV;   /* #GP general protection */
    case 14: return SIGSEGV;   /* #PF page fault */
    case 17: return SIGBUS;    /* #AC alignment check */
    case 16:
    case 19: return SIGFPE;    /* #MF x87 / #XM SIMD FP */
    default: return 0;
    }
}

/*
 * WR-2 vtable-crash lane probe: 1 when @p lies in a PRESENT, USER page of
 * the faulting address space.  Called from the exception handler with the
 * user CR3 still installed, so paging_get_flags() walks THAT address space;
 * the walk itself reads only kernel-half page-table pages and cannot fault.
 * Without this probe the lane dereferenced canonical-but-UNMAPPED user
 * pointers (RAX=0xffffffff, a patched WNDPROC, ...) from CPL0 and the
 * exception handler BSOD'ed on its own diagnostic (CI 101043794764).
 */
static int wr2_user_page_ok(uint64_t p) {
    uint64_t flags = paging_get_flags(p);
    return ((flags & PAGE_FLAG_PRESENT) && (flags & PAGE_FLAG_USER)) ? 1 : 0;
}

/* Intel SDM Vol.3, 6-15: mnemonic for each CPU exception vector. */
static const char *exception_messages[32] = {
    "Division by Zero",            "Debug",
    "Non-Maskable Interrupt",      "Breakpoint",
    "Overflow",                    "Bound Range Exceeded",
    "Invalid Opcode",              "Device Not Available",
    "Double Fault",                "Coprocessor Segment Overrun",
    "Invalid TSS",                 "Segment Not Present",
    "Stack-Segment Fault",         "General Protection Fault",
    "Page Fault",                  "Reserved",
    "x87 Floating-Point Exception","Alignment Check",
    "Machine Check",               "SIMD Floating-Point Exception",
    "Virtualization Exception",    "Control Protection Exception",
    "Unknown", "Unknown", "Unknown", "Unknown",
    "Unknown", "Unknown", "Unknown", "Unknown",
    "Unknown", "Unknown"
};

/*
 * Best-effort frame-pointer stack walk. Compiled with -fno-omit-frame-pointer,
 * every C function links rbp -> caller's rbp; we follow the chain and print the
 * saved return addresses. Guards keep us inside the mapped higher half so a
 * bad pointer cannot fault inside the exception handler (which would escalate
 * to a triple fault).
 */
static void print_stack_trace(uint64_t rbp) {
    kprintf("  Stack trace:\n");
    for (int i = 0; i < 16; i++) {
        if (rbp == 0) {
            break;
        }
        if (rbp < 0xFFFFFFFF80000000ULL) {   /* must be kernel higher half */
            break;
        }
        uint64_t ret_addr = *(volatile uint64_t *)(rbp + 8);
        uint64_t next_rbp = *(volatile uint64_t *)(rbp);
        kprintf("    [%d] 0x%016llx\n", i, (unsigned long long)ret_addr);
        if (next_rbp <= rbp) {               /* prevent runaway climb */
            break;
        }
        rbp = next_rbp;
    }
}

static void dump_registers(const struct registers *r) {
    kprintf("  RAX=0x%016llx  RBX=0x%016llx  RCX=0x%016llx\n",
            (unsigned long long)r->rax, (unsigned long long)r->rbx,
            (unsigned long long)r->rcx);
    kprintf("  RDX=0x%016llx  RSI=0x%016llx  RDI=0x%016llx\n",
            (unsigned long long)r->rdx, (unsigned long long)r->rsi,
            (unsigned long long)r->rdi);
    kprintf("  RBP=0x%016llx  R8 =0x%016llx  R9 =0x%016llx\n",
            (unsigned long long)r->rbp, (unsigned long long)r->r8,
            (unsigned long long)r->r9);
    kprintf("  R10=0x%016llx  R11=0x%016llx  R12=0x%016llx\n",
            (unsigned long long)r->r10, (unsigned long long)r->r11,
            (unsigned long long)r->r12);
    kprintf("  R13=0x%016llx  R14=0x%016llx  R15=0x%016llx\n",
            (unsigned long long)r->r13, (unsigned long long)r->r14,
            (unsigned long long)r->r15);
    kprintf("  RIP=0x%016llx  CS =0x%04llx  RFLAGS=0x%016llx\n",
            (unsigned long long)r->rip, (unsigned long long)r->cs,
            (unsigned long long)r->rflags);
    kprintf("  RSP=0x%016llx  SS =0x%04llx\n",
            (unsigned long long)r->rsp, (unsigned long long)r->ss);

    /* Page fault: CR2 holds the faulting linear address (Intel SDM 3A, 4.7). */
    if (r->int_no == 14) {
        kprintf("  CR2=0x%016llx (faulting address)\n",
                (unsigned long long)read_cr2());
    }

    print_stack_trace(r->rbp);
}

void isr_handler(struct registers *r) {
    /* W32A-3: the common stub swapped by the frame's CS RPL before this
     * C code: GS.base is this CPU's cpu_local, whose first word is its
     * own address.  Covers IRQs, exceptions (incl. IST1 #DF, which goes
     * through the same stub) and NMI. */
    ASSERT(read_gs_base() == *(uint64_t *)(uintptr_t)read_gs_base());
    if (r->int_no < 32) {
        const char *msg = exception_messages[r->int_no];

        /* Determine whether this fault came from Ring 3 (user mode). CS & 3
         * gives the CPL: 0 = kernel, 3 = user. */
        int from_user = ((r->cs & 3) == 3);

        /* FIX_R1: #DF (vector 8) is special in every respect:
         *   - it means "an exception occurred while trying to deliver another
         *     exception" — there is no sane state to return to, for kernel OR
         *     user faults, so the handler must print and halt, NEVER return;
         *   - it arrives on IST1 now (armed in tss_init()), i.e. on a
         *     known-good stack, exactly so that a kernel-stack overflow ends
         *     in this diagnostic instead of a silent triple-fault reset.
         * The FIX_R0 dump goes first: lock-free, probed reads, serial-only. */
        if (r->int_no == 8) {
            diag_early_dump(r, msg);
            kprintf("\n[DOUBLE FAULT] cpu%u: unrecoverable CPU exception "
                    "(cannot push a frame for the original fault) -- "
                    "running on IST1, halting; before FIX_R1 this was a "
                    "silent reset\n", diag_cpu_id());
            bsod_show(BSOD_STOP_CPU(8), msg, diag_cpu_id(),
                      r->rip, r->err_code);
            kernel_halt();
        }

        /* A write to a user COW page is a recoverable protection fault.  It
         * may be triggered either by user code or by kernel copy_to_user(). */
        if (r->int_no == 14 &&
            paging_handle_cow_fault(read_cr2(), r->err_code)) {
            return;
        }

        /* Stale-TLB "spurious" fault: on an SMP system a sibling thread on
         * another CPU may have already resolved this exact fault (COW copy
         * or demand map) while this CPU's TLB still holds the old entry.
         * Dismiss it before treating the fault as real (or as a SEGV). */
        if (r->int_no == 14 &&
            paging_user_fault_resolved(read_cr2(), r->err_code)) {
            return;
        }

        /* Lazy VMA fault: resolve demand paging for user mappings. */
        if (r->int_no == 14 && ((r->cs & 3) == 3)) {
            if (handle_user_page_fault(read_cr2(), r->err_code) == 0) {
                return;
            }
        }

        /* Fault-recovering uaccess: if a kernel #PF happens inside
         * copy_from_user/copy_to_user, redirect RIP to the assembly fixup so
         * the copy returns -1 instead of panicking the kernel. */
        if (!from_user && r->int_no == 14 && usercopy_recover_fault(&r->rip)) {
            return;
        }

        /* FIX_R0: a kernel-mode exception is fatal, and everything further
         * down this path is best-effort — kprintf takes the console lock
         * (deadlock if the fault happened inside a print), the stack trace
         * dereferences the rbp chain (another fault on a corrupt stack).
         * Emit the full dump — CPU id, error code, faulting RIP, register
         * state, probed stack trace — on the serial port FIRST, lock-free
         * and with probed reads, so it survives exactly those conditions.
         * The kprintf reporting below then becomes pure duplication for the
         * framebuffer/klog consoles. */
        if (!from_user) {
            diag_early_dump(r, msg);
        }

        /* Stack guard-page diagnosis: if this #PF landed on a known kernel- or
         * user-stack guard page, report it explicitly as a stack overflow.  A
         * kernel-stack guard hit is fatal (we cannot safely continue on a
         * corrupted/overflowing kernel stack); a user-stack guard hit falls
         * through to the normal SIGSEGV path below. */
        if (r->int_no == 14) {
            const char *gdesc = 0;
            enum guard_fault_kind gk =
                guard_classify_fault(read_cr2(), from_user, &gdesc);
            if (gk != GUARD_FAULT_NONE) {
                kprintf("\n[GUARD] %s: CR2=0x%016llx RIP=0x%016llx (%s mode, cpu%u)\n",
                        gdesc ? gdesc : "stack guard page hit",
                        (unsigned long long)read_cr2(),
                        (unsigned long long)r->rip,
                        from_user ? "USER" : "KERNEL",
                        diag_cpu_id());
                if (!from_user) {
                    /* Register state + trace were already emitted on serial
                     * by diag_early_dump() above. */
                    kprintf("[GUARD] kernel stack overflow is fatal; "
                            "halting cpu%u.\n", diag_cpu_id());
                    bsod_show(BSOD_KSTACK, gdesc ? gdesc : "kernel stack overflow",
                              diag_cpu_id(), r->rip, read_cr2());
                    kernel_halt();
                }
                /* User-mode guard hit: let the SIGSEGV path below terminate or
                 * deliver a handler, but the [GUARD] line records the cause. */
            }
        }

        kprintf("\n[EXCEPTION] %s (vector %llu, error code 0x%016llx) "
                "from %s mode (cpu%u) RIP=0x%016llx CR2=0x%016llx "
                "RAX=0x%016llx RCX=0x%016llx RBX=0x%016llx RDX=0x%016llx R8=0x%016llx "
                "RSP=0x%016llx RBP=0x%016llx RSI=0x%016llx RDI=0x%016llx\n",
                msg, (unsigned long long)r->int_no,
                (unsigned long long)r->err_code,
                from_user ? "USER" : "KERNEL",
                diag_cpu_id(),
                (unsigned long long)r->rip,
                (unsigned long long)(r->int_no == 14 ? read_cr2() : 0),
                (unsigned long long)r->rax, (unsigned long long)r->rcx,
                (unsigned long long)r->rbx, (unsigned long long)r->rdx,
                (unsigned long long)r->r8,
                (unsigned long long)r->rsp, (unsigned long long)r->rbp,
                (unsigned long long)r->rsi, (unsigned long long)r->rdi);
        /* WR-2 vtable-crash lane: if the fault is a user #GP/#PF with a
         * plausible user-space RCX/RAX, dump the quadwords behind both so
         * the serial log shows WHAT the poisoned object contains (a wide
         * path string was found this way).
         *
         * FD/WR-2 fix (CI 101043794764): "canonical user" is NOT "mapped".
         * A user #PF by definition carries registers that can point at
         * UNMAPPED user addresses — RAX=0xffffffff (stackguard's depth
         * counter), RCX=0xfffffff5, or a WNDPROC patched to 0x4000300011be
         * (u32bad.exe) — and reading those from CPL0 faulted INSIDE the
         * exception handler itself: BSOD PAGE_FAULT with CR2 equal to the
         * very register being dumped, killing the guest in the
         * stack_guard / w32_a4_unwind / w32_user32 shards.  Every word is
         * now gated on the page tables of the still-installed user CR3:
         * PRESENT|USER in the walk, or the row is skipped.  The walk reads
         * only kernel-half table pages, so it cannot itself fault. */
        if (from_user && (r->int_no == 13 || r->int_no == 14)) {
            static const uint64_t lo = 0x10000ull, hi = 0x0000800000000000ull;
            /* WR-2 probe: 1 when every byte of [p, p+len) lies in a
             * user-mapped, present page of the faulting address space. */
            #define WR2_USER_RANGE_OK(p, len)                                    \
                (wr2_user_page_ok(p) && wr2_user_page_ok((p) + (len) - 1))
            uint64_t regs[2];
            regs[0] = r->rcx;
            regs[1] = r->rax;
            for (int k = 0; k < 2; k++) {
                uint64_t p = regs[k];
                if (p < lo || p >= hi)
                    continue;
                if (!WR2_USER_RANGE_OK(p, 0x20))
                    continue;   /* unmapped user pointer: skip, don't fault */
                kprintf("[EXCEPTION] mem[%c%cx]=%016llx %016llx %016llx %016llx\n",
                        k == 0 ? 'R' : 'R', k == 0 ? 'C' : 'A',
                        (unsigned long long)*(uint64_t *)(p + 0),
                        (unsigned long long)*(uint64_t *)(p + 8),
                        (unsigned long long)*(uint64_t *)(p + 16),
                        (unsigned long long)*(uint64_t *)(p + 24));
                /* WR-2: the second row names the rest of the poisoned
                 * object (past the wide-path overlay), which told the
                 * vtable-crash investigation which C++ member layout the
                 * dead block used to carry. */
                if (p + 0x58 < hi && WR2_USER_RANGE_OK(p + 0x20, 0x30))
                    kprintf("[EXCEPTION] mem+20=%016llx %016llx %016llx %016llx %016llx %016llx\n",
                            (unsigned long long)*(uint64_t *)(p + 0x20),
                            (unsigned long long)*(uint64_t *)(p + 0x28),
                            (unsigned long long)*(uint64_t *)(p + 0x30),
                            (unsigned long long)*(uint64_t *)(p + 0x38),
                            (unsigned long long)*(uint64_t *)(p + 0x40),
                            (unsigned long long)*(uint64_t *)(p + 0x48));
                /* WR-2: the 0x594f4 helper's frame keeps the QI'd
                 * IGetFolderArcProps at rsp+0x108; its vtable word names
                 * which module built the poisoned object.  Frame layout
                 * pinned by objdump of the shipped 7zFM.exe.
                 * rsp can point at the (unmapped) guard page in a stack
                 * overflow — the same WR2 probe guards the chase. */
                {
                    uint64_t slot = r->rsp + 0x108;
                    if (slot >= lo && slot + 8 < hi && WR2_USER_RANGE_OK(slot, 8)) {
                        uint64_t iface = *(uint64_t *)slot;
                        kprintf("[EXCEPTION] iface=%016llx\n",
                                (unsigned long long)iface);
                        if (iface >= lo && iface + 8 < hi && WR2_USER_RANGE_OK(iface, 8))
                            kprintf("[EXCEPTION] iface.vt=%016llx\n",
                                    (unsigned long long)*(uint64_t *)iface);
                        /* WR-2: CAgentFolder::GetFolderArcProps reads its
                         * member at iface+0x88 and hands out member+8; if
                         * that word is stale, the chase ends here. */
                        if (iface >= lo && iface + 0x98 < hi && WR2_USER_RANGE_OK(iface + 0x70, 0x28))
                            kprintf("[EXCEPTION] iface+70=%016llx %016llx %016llx %016llx %016llx\n",
                                    (unsigned long long)*(uint64_t *)(iface + 0x70),
                                    (unsigned long long)*(uint64_t *)(iface + 0x78),
                                    (unsigned long long)*(uint64_t *)(iface + 0x80),
                                    (unsigned long long)*(uint64_t *)(iface + 0x88),
                                    (unsigned long long)*(uint64_t *)(iface + 0x90));
                    }
                }
            }
        }
                /* WR-2 click-hang: dump the faulting thread's VMA list so an
         * unresolved user #PF names which region (and which gap) CR2
         * landed in. Bounded to the first 48 VMAs. */
        if (from_user && r->int_no == 14) {
            tcb_t *ft = sched_current();

            struct {
                uint64_t start;
                uint64_t end;
                uint32_t flags;
            } vma_snapshot[48];

            int vn = 0;

            if (ft && ft->aspace) {
                address_space_t *as = ft->aspace;
                uint64_t vf = spinlock_acquire_irqsave(&as->vma_lock);

                for (vma_t *v = as->vma_list; v && vn < 48; v = v->next) {
                    vma_snapshot[vn].start = v->va_start;
                    vma_snapshot[vn].end = v->va_end;
                    vma_snapshot[vn].flags = v->flags;
                    vn++;
                }

                spinlock_release_irqrestore(&as->vma_lock, vf);
            }

            for (int i = 0; i < vn; i++) {
                uint32_t flags = vma_snapshot[i].flags;

                kprintf("[vma] %016llx-%016llx %c%c%c\n",
                        (unsigned long long)vma_snapshot[i].start,
                        (unsigned long long)vma_snapshot[i].end,
                        (flags & VMA_READ)  ? 'r' : '-',
                        (flags & VMA_WRITE) ? 'w' : '-',
                        (flags & VMA_EXEC)  ? 'x' : '-');
            }
        }

        /* For user-mode faults, map the exception to a POSIX signal.  If the
         * thread has a handler installed (and the signal is not blocked), build
         * the handler frame on its user stack and return via iret; otherwise
         * signal_raise_fault() terminates the thread (default action). */
        if (from_user) {
            int signo = exception_to_signal(r->int_no);
            /* M5 (MATURITY_PLAN.md): build the siginfo payload the handler
             * sees under SA_SIGINFO.  si_addr is CR2 for a page fault, the
             * faulting RIP for most other traps; si_code classifies the cause
             * (present-bit of the #PF error code distinguishes SEGV_ACCERR
             * from SEGV_MAPERR). */
            uint64_t si_addr = 0;
            int      si_code = SI_KERNEL;
            switch (r->int_no) {
            case 14: /* #PF */
                si_addr  = read_cr2();
                si_code  = (r->err_code & 1) ? SEGV_ACCERR : SEGV_MAPERR;
                break;
            case 6:  /* #UD */
                si_addr = r->rip; si_code = ILL_ILLOPC; break;
            case 0:  /* #DE */
                si_addr = r->rip; si_code = FPE_INTDIV; break;
            case 3:  /* #BP */
                si_addr = r->rip; si_code = TRAP_BRKPT;  break;
            case 17: /* #AC */
                si_addr = r->rip; si_code = BUS_ADRALN;  break;
            default:
                si_addr = (r->int_no == 13) ? 0 : r->rip; break;
            }
            if (r->int_no == 13 && (r->err_code & 0xFF) == 0x4a) {
                /* WR-3 diagnosis: a soft int 0x29 (__fastfail) from user
                 * mode -- UCRT's __report_gsfailure lands here.  The user
                 * stack at this point carries the return addresses of the
                 * frame whose /GS cookie mismatched; dump them so the
                 * corrupting call chain can be symbolised offline. */
                uint64_t stk[24];
                int got = 0;
                if (copy_from_user(stk, (const void *)(uintptr_t)r->rsp,
                                   sizeof stk) == 0)
                    got = 24;
                kprintf("[ff] fastfail rip=%llx rsp=%llx rcx=%llx\n",
                        (unsigned long long)r->rip,
                        (unsigned long long)r->rsp,
                        (unsigned long long)r->rcx);
                for (int q = 0; q < got; q += 4)
                    kprintf("[ff] stk%02d %llx %llx %llx %llx\n", q,
                            (unsigned long long)stk[q],
                            (unsigned long long)stk[q + 1],
                            (unsigned long long)stk[q + 2],
                            (unsigned long long)stk[q + 3]);
                for (int w = 0; w < 4; w++) {
                    const void *src = (w == 0) ? (const void *)r->rsi
                                    : (w == 1) ? (const void *)r->rdi
                                    : (w == 2) ? (const void *)r->rbx
                                    : (const void *)(r->rsp + 0x60);
                    char tb[72], ob[80];
                    if (copy_from_user(tb, src, 64) == 0) {
                        for (int c = 0; c < 64; c++)
                            ob[c] = (tb[c] >= 0x20 && tb[c] < 0x7f) ? tb[c]
                                                                    : '.';
                        ob[64] = 0;
                        kprintf("[ff] mem%d @%llx: %s\n", w,
                                (unsigned long long)(uint64_t)src, ob);
                    }
                }
            }
            if (signo && signal_raise_fault(r, signo, si_addr, si_code)) {
                /* Handler frame installed; return to it. */
                return;
            }
            /* Unmapped exception or no handler: dump + terminate. */
            dump_registers(r);
            kprintf("[exception] killing user thread (tid %llu, cpu%u)\n",
                    (unsigned long long)(sched_current() ? sched_current()->id : 0),
                    diag_cpu_id());
            thread_exit_with_code(128 + (int)r->int_no);
        }

        /* Kernel-mode exception: truly fatal.  The register state and the
         * stack trace were already emitted on the serial console by
         * diag_early_dump() above (before any lockable/fallible output).
         * The blue screen is best-effort after that dump. */
        bsod_show(BSOD_STOP_CPU((uint32_t)r->int_no), msg, diag_cpu_id(),
                  r->rip, (r->int_no == 14) ? read_cr2() : r->err_code);
        kernel_halt();
    } else if (r->int_no < 48) {
        /* Hardware IRQ (PIC-remapped vectors 32-47). */
        /* WR-2 spin diagnosis: sample the interrupted user RIP so a
         * CPU-bound user loop is visible from /proc (kernel-mode frames are
         * not sampled -- the kernel's own RIP would say nothing). */
        if ((r->cs & 3) == 3) {
            tcb_t *cur = sched_current();
            if (cur) cur->sampled_rip = r->rip;
        }
        /* RESIDUE3 C2: the in-guest half of the 16-byte C ABI receipt.  Runs
         * once, in genuine interrupt context, where a misaligned entry would
         * have already #GP'd the C handler above. */
        abi_probe_irq();
        irq_dispatch((int)(r->int_no - 32), r);
        /* On the way back to Ring 3, deliver any pending unblocked signal
         * (e.g. one posted by kill() from another thread, or SIGALRM). */
        signal_deliver_iret(r);
    } else if (r->int_no == IPI_TLB_SHOOTDOWN_VECTOR) {
        /* Inter-processor interrupt: another cpu changed shared page tables
         * and needs every cpu to drop stale TLB entries (see
         * kernel/arch/x86_64/tlb_shootdown.c).  Reached through the normal
         * isr_common_stub save/restore now, so a plain C handler is safe
         * here. */
        extern void ipi_tlb_shootdown_handler(void);
        ipi_tlb_shootdown_handler();
    } else if (r->int_no >= MSI_VECTOR_BASE &&
               r->int_no < MSI_VECTOR_BASE + MSI_VECTOR_COUNT) {
        /* RESIDUE3 C4 (RES-36): a message-signalled interrupt.  The handler
         * is a device callback with no universal signature -- it takes one
         * cookie -- and msi_dispatch writes the LAPIC EOI after it, so this
         * branch costs the IOAPIC/PIC paths nothing. */
        (void)msi_dispatch((uint8_t)r->int_no);
    } else {
        kprintf("[isr] spurious/unknown interrupt vector %llu\n",
                (unsigned long long)r->int_no);
    }
}
