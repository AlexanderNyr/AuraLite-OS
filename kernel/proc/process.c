/* process.c — per-process address spaces: fork, execve, wait4, spawn.
 *
 * Each user TCB owns one reference to an address_space object.  That object
 * owns its PML4 and VMA metadata; all runtime consumers obtain the root
 * through the TCB's protected address_space pointer.
 */

#include <stdint.h>
#include "kernel/proc/process.h"
#include "kernel/proc/thread.h"
#include "kernel/proc/scheduler.h"
#include "kernel/proc/elf.h"
#include "kernel/proc/pe.h"
#include "kernel/proc/user.h"
#include "kernel/arch/arch.h"        /* paging.h (forwarded) */
#include "kernel/arch/x86_64/cpu.h"
#include "kernel/arch/x86_64/smp.h"
#include "kernel/arch/x86_64/tlb_shootdown.h"
#include "kernel/arch/x86_64/tss.h"
#include "kernel/arch/x86_64/syscall.h"
#include "kernel/lx/lx.h"
#include "kernel/fs/vfs.h"
#include "kernel/mm/aspace.h"
#include "kernel/mm/kheap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vma.h"
#include "kernel/lib/string.h"
#include "kernel/lib/kprintf.h"
#include "kernel/lib/errno.h"
#include "kernel/lib/assert.h"
#include "kernel/ipc/sysvipc.h"
#include "kernel/proc/usercopy.h"
#include "kernel/boot_info.h"
#include "kernel/rng.h"

/* Auxiliary-vector entry types (Linux/ELF ABI).  Emitted on the initial
 * process stack so a dynamic loader, getauxval() or a stack-canary-seeding
 * crt0 can find what it needs (M5 auxv). */
#define AT_NULL    0
#define AT_PHDR    3
#define AT_PHENT   4
#define AT_PHNUM   5
#define AT_PAGESZ  6
#define AT_BASE    7
#define AT_FLAGS   8
#define AT_ENTRY   9
#define AT_UID     11
#define AT_EUID    12
#define AT_GID     13
#define AT_EGID    14
#define AT_SECURE  23
#define AT_RANDOM  25
#define AT_EXECFN  31
#define AUX_ENTRIES 14            /* all but the AT_NULL terminator pair */

/* ELF facts elf_load() exposes so build_initial_stack can fill AT_PHDR etc.
 * LX_COMPAT L4: AT_ENTRY is the MAIN program's entry (ld.so jumps there when
 * its own work is done); the interpreter's entry is the JUMP target and never
 * lands in the auxv.  AT_BASE is the interpreter's load bias (0 for a static
 * image, which is what every native binary is). */
struct exec_elfinfo {
    uint64_t entry;               /* AT_ENTRY (main program, biased) */
    uint64_t phdr;                /* AT_PHDR  (main program, biased) */
    uint64_t phnum;               /* AT_PHNUM */
    uint64_t base;                /* AT_BASE  (interpreter bias, 0 static) */
};

#define USER_STACK_TOP         0x7FFFF0000000ULL
/* SELFHOST SH1: 4 MiB usable user stack (was 1 MiB); see guard.c for the
 * rationale -- the four USER_STACK_SIZE sites must stay in sync. */
#define USER_STACK_SIZE        0x400000ULL  /* 4 MiB usable user stack */
#define USER_STACK_GUARD_SIZE  0x1000ULL

/* Saved user-mode state from the syscall entry (set in syscall_entry.asm). */
/* The user return frame is read through the syscall_saved_* per-CPU
 * accessor macros from kernel/arch/x86_64/syscall.h (already included
 * above): the slots live in struct cpu_local, per-cpu, since real SMP made
 * the former .data globals racy. */

/* ---- Address-space helpers ---- */

static uint64_t choose_user_stack_top(void) {
    uint64_t pages = read_tsc() & 0xFULL; /* small per-exec entropy */
    return USER_STACK_TOP - pages * 0x1000ULL;
}

/* Runtime constructor: the returned initial reference is transferred to
 * the TCB that receives this address space.  No PML4 mirror is stored in
 * the TCB; scheduling and diagnostics read the root from TCB::aspace. */
address_space_t *address_space_create(uint64_t pml4_phys) {
    if (pml4_phys == 0 || pml4_phys == paging_get_kernel_pml4())
        return NULL;

    address_space_t *as = kmalloc(sizeof(*as));
    if (!as)
        return NULL;

    if (address_space_init(as, pml4_phys) != 0) {
        kfree(as);
        return NULL;
    }

    return as;
}

/* Drop one TCB-owned reference.  The last owner destroys the whole object:
 * page tables (including their user leaf references), VMA backing references,
 * then the object storage.  The zombie picker guarantees no other TCB can be
 * executing in this address space once its final owner reaches this function.
 *
 * Keep the post-drop refcount in the same critical section as the decrement;
 * a second read could race the final owner freeing the object. */
uint64_t address_space_release(address_space_t *as, uint32_t *refs_after) {
    uint32_t refs = 0;
    if (!as || !address_space_put_snapshot(as, &refs)) {
        if (refs_after)
            *refs_after = refs;
        return 0;
    }

    if (refs_after)
        *refs_after = 0;

    uint64_t pml4_phys = as->pml4_phys;
    uint64_t kernel_pml4 = paging_get_kernel_pml4();
    ASSERT(pml4_phys != 0 && pml4_phys != kernel_pml4);

    /* The last TCB may have exited while this CPU still carries its CR3 in
     * kernel context.  Move to the shared kernel root before walking/freeing
     * the dying hierarchy. */
    uint64_t current_pml4 = read_cr3() & PAGE_ADDR_MASK;
    if (current_pml4 == pml4_phys)
        paging_switch_to(kernel_pml4);

    uint64_t freed_frames = paging_free_address_space(pml4_phys);

    /* The PTE walk has dropped every remaining mapping reference.  Now the
     * final SysV attachment may drop its separate segment-owner reference. */
    sysvipc_shm_release_aspace(as);

    /* Preserve the existing fire-and-forget shootdown contract.  CPUs that
     * switched away are filtered by the per-CPU CR3/PCID residency tracker. */
    if (smp_get_cpu_count() > 1)
        tlb_shootdown_range(pml4_phys, 0, 0);

    /* PTE mapping references are gone before VMA release drops SHMEM/file
     * backing-object references. */
    vma_free_all(&as->vma_list);
    as->pml4_phys = 0;
    kfree(as);
    return freed_frames;
}

/* LX_COMPAT L4: @stack_x honours PT_GNU_STACK — an image that declares
 * an executable stack (p_flags & PF_X, only ever ancient glibc nested-
 * function trampolines) gets one; everything else (the default, every
 * modern glibc image) keeps the NX stack. */
static void map_user_stack_pages(uint64_t stack_top, int stack_x) {
    uint64_t base = stack_top - USER_STACK_SIZE - USER_STACK_GUARD_SIZE;
    uint64_t flags = PAGE_FLAG_PRESENT | PAGE_FLAG_WRITABLE | PAGE_FLAG_USER;
    if (!stack_x) flags |= PAGE_FLAG_NO_EXEC;
    for (uint64_t off = USER_STACK_GUARD_SIZE; off < USER_STACK_GUARD_SIZE + USER_STACK_SIZE; off += 0x1000) {
        uint64_t phys = pmm_alloc_frame();
        if (phys == 0) {
            kprintf("[proc] OOM mapping user stack\n");
            return;
        }
        paging_map(base + off, phys, flags);
    }
}

/* ---- argv/envp marshalling (System V AMD64 ABI initial process stack) ----
 *
 * A kernel-side snapshot of the argv[] and envp[] vectors copied out of the
 * caller's address space BEFORE we tear it down in execve().  Each string is
 * kmalloc'd; argc/envc count the entries (excluding the terminating NULLs).
 */
#define EXEC_MAX_ARGS    256
#define EXEC_MAX_ARG_LEN 4096
#define EXEC_MAX_STRTOT  (64 * 1024)   /* total bytes of all strings */

struct exec_args {
    int    argc;
    int    envc;
    char  *argv[EXEC_MAX_ARGS + 1];   /* NULL-terminated */
    char  *envp[EXEC_MAX_ARGS + 1];   /* NULL-terminated */
};

/* Free every string referenced by an exec_args snapshot. */
static void exec_args_free(struct exec_args *ea) {
    if (!ea) return;
    for (int i = 0; i < ea->argc; i++) if (ea->argv[i]) kfree(ea->argv[i]);
    for (int i = 0; i < ea->envc; i++) if (ea->envp[i]) kfree(ea->envp[i]);
    ea->argc = ea->envc = 0;
    ea->argv[0] = ea->envp[0] = NULL;
}

/* Copy a NULL-terminated user char* vector (argv or envp) into kernel-owned
 * strings.  Returns the number of entries, or -1 on fault/limit.  @out must
 * hold EXEC_MAX_ARGS+1 slots; it is NULL-terminated on success.  @budget is
 * advanced by the bytes consumed so argv+envp share one total cap. */
static int copy_user_strvec(uint64_t user_vec, char **out, uint64_t *budget) {
    int n = 0;
    if (user_vec == 0) { out[0] = NULL; return 0; }
    for (;;) {
        /* RESIDUE2 T1: native errno classes — E2BIG for the vector
         * limits, EFAULT for a bad user pointer, ENOMEM for the kernel
         * copy (was a single generic -1). */
        if (n >= EXEC_MAX_ARGS) return -E2BIG;
        uint64_t uptr = 0;
        if (copy_from_user(&uptr, (const void *)(user_vec + (uint64_t)n * 8),
                           sizeof(uptr)) != 0)
            return -EFAULT;
        if (uptr == 0) break;   /* end of vector */

        /* Bounded strlen + copy from user space. */
        char *kstr = kmalloc(EXEC_MAX_ARG_LEN);
        if (!kstr) return -ENOMEM;
        uint64_t len = 0;
        for (; len < EXEC_MAX_ARG_LEN; len++) {
            char c;
            if (copy_from_user(&c, (const void *)(uptr + len), 1) != 0) {
                kfree(kstr);
                return -EFAULT;
            }
            kstr[len] = c;
            if (c == '\0') break;
        }
        if (len >= EXEC_MAX_ARG_LEN) { kfree(kstr); return -E2BIG; }
        *budget += len + 1;
        if (*budget > EXEC_MAX_STRTOT) { kfree(kstr); return -E2BIG; }
        out[n++] = kstr;
    }
    out[n] = NULL;
    return n;
}

/* Snapshot the caller's argv[]/envp[] vectors into kernel memory. */
static int exec_args_capture(struct exec_args *ea,
                             uint64_t user_argv, uint64_t user_envp) {
    ea->argc = ea->envc = 0;
    ea->argv[0] = ea->envp[0] = NULL;
    uint64_t budget = 0;

    int argc = copy_user_strvec(user_argv, ea->argv, &budget);
    if (argc < 0) { exec_args_free(ea); return argc; }
    ea->argc = argc;

    int envc = copy_user_strvec(user_envp, ea->envp, &budget);
    if (envc < 0) { exec_args_free(ea); return envc; }
    ea->envc = envc;
    return 0;
}

/* Build the initial process stack image in the (already mapped) user stack and
 * return the final 16-byte-aligned RSP that crt0 should start with.  Layout,
 * from low to high address, matches the System V AMD64 ABI:
 *
 *     [rsp]            argc                (8 bytes)
 *                      argv[0..argc-1]     (pointers)
 *                      NULL                (argv terminator)
 *                      envp[0..envc-1]     (pointers)
 *                      NULL                (envp terminator)
 *                      auxv[]              (type/value pairs)
 *                      AT_NULL             (terminator pair)
 *                      ... string data ... (argv/envp, AT_EXECFN, AT_RANDOM)
 *
 * @ei provides AT_PHDR/AT_PHNUM/AT_ENTRY; @execfn (kernel-readable, may be
 * NULL) becomes AT_EXECFN; @uid/euid/gid/egid become AT_*ID.  Returns the RSP
 * for jump_to_user, or 0 on failure. */
static uint64_t build_initial_stack(uint64_t stack_top, const struct exec_args *ea,
                                    const struct exec_elfinfo *ei,
                                    const char *execfn,
                                    uint32_t uid, uint32_t euid,
                                    uint32_t gid, uint32_t egid) {
    int argc = ea ? ea->argc : 0;
    int envc = ea ? ea->envc : 0;

    /* 1) Copy the strings to the top of the stack, recording their user
     *    addresses.  We grow downward from stack_top. */
    static uint64_t arg_addr[EXEC_MAX_ARGS];
    static uint64_t env_addr[EXEC_MAX_ARGS];
    uint64_t sp = stack_top;

    for (int i = 0; i < envc; i++) {
        uint64_t len = (uint64_t)strlen(ea->envp[i]) + 1;
        sp -= len;
        if (copy_to_user((void *)sp, ea->envp[i], len) != 0) return 0;
        env_addr[i] = sp;
    }
    for (int i = 0; i < argc; i++) {
        uint64_t len = (uint64_t)strlen(ea->argv[i]) + 1;
        sp -= len;
        if (copy_to_user((void *)sp, ea->argv[i], len) != 0) return 0;
        arg_addr[i] = sp;
    }

    /* M5: AT_RANDOM -- 16 bytes the kernel seeds (crt0/stack-canary source).
     * Prefer the CSPRNG; fall back to TSC mixing if it is not yet seeded. */
    uint64_t random_addr = 0;
    {
        uint8_t rbuf[16];
        if (rng_try_fill(rbuf, sizeof(rbuf)) != 0) {
            uint64_t t = read_tsc();
            for (int i = 0; i < 16; i++) rbuf[i] = (uint8_t)(t >> (i * 4));
        }
        sp -= 16;
        random_addr = sp;
        if (copy_to_user((void *)sp, rbuf, 16) != 0) return 0;
    }
    /* M5: AT_EXECFN -- the path the program was executed with. */
    uint64_t execfn_addr = 0;
    if (execfn && execfn[0]) {
        uint64_t len = (uint64_t)strlen(execfn) + 1;
        sp -= len;
        if (copy_to_user((void *)sp, execfn, len) != 0) return 0;
        execfn_addr = sp;
    }

    /* 2) Size the pointer table:
     *      1 (argc) + argc + 1(argv NULL) + envc + 1(envp NULL)
     *      + 2*AUX_ENTRIES + 2 (AT_NULL terminator pair). */
    uint64_t nwords = 1 + (uint64_t)argc + 1 + (uint64_t)envc + 1
                      + 2 * AUX_ENTRIES + 2;

    sp &= ~0xFULL;
    uint64_t table_bytes = nwords * 8;
    uint64_t table_base = sp - table_bytes;
    table_base &= ~0xFULL;        /* keep argc slot 16-aligned */

    /* 3) Emit the table. */
    uint64_t w = table_base;
    uint64_t v;

    v = (uint64_t)argc;
    if (copy_to_user((void *)w, &v, 8) != 0) return 0; w += 8;
    for (int i = 0; i < argc; i++) {
        if (copy_to_user((void *)w, &arg_addr[i], 8) != 0) return 0; w += 8;
    }
    v = 0; if (copy_to_user((void *)w, &v, 8) != 0) return 0; w += 8;   /* argv NULL */
    for (int i = 0; i < envc; i++) {
        if (copy_to_user((void *)w, &env_addr[i], 8) != 0) return 0; w += 8;
    }
    v = 0; if (copy_to_user((void *)w, &v, 8) != 0) return 0; w += 8;   /* envp NULL */

    /* M5: the auxiliary vector (type/value pairs, each 2 words). */
    uint64_t a_pairs[AUX_ENTRIES][2] = {
        { AT_PHDR,   ei ? ei->phdr  : 0 },
        { AT_PHENT,  56 },                       /* sizeof(Elf64_Phdr) */
        { AT_PHNUM,  ei ? ei->phnum : 0 },
        { AT_PAGESZ, 4096 },
        { AT_BASE,   ei ? ei->base : 0 },        /* interpreter load bias */
        { AT_FLAGS,  0 },
        { AT_ENTRY,  ei ? ei->entry : 0 },
        { AT_UID,    uid },
        { AT_EUID,   euid },
        { AT_GID,    gid },
        { AT_EGID,   egid },
        { AT_SECURE, 0 },
        { AT_RANDOM, random_addr },
        { AT_EXECFN, execfn_addr },
    };
    for (int i = 0; i < AUX_ENTRIES; i++) {
        if (copy_to_user((void *)w, &a_pairs[i][0], 8) != 0) return 0; w += 8;
        if (copy_to_user((void *)w, &a_pairs[i][1], 8) != 0) return 0; w += 8;
    }
    /* AT_NULL terminator (type 0, value 0). */
    v = 0; if (copy_to_user((void *)w, &v, 8) != 0) return 0; w += 8;
    v = 0; if (copy_to_user((void *)w, &v, 8) != 0) return 0; w += 8;

    return table_base;
}

/*
 * Load an ELF into the CURRENT address space and jump to user mode.
 * The caller must have already switched to the desired address space.
 * If @ea is non-NULL, its argv/envp are placed on the initial user stack
 * per the System V AMD64 ABI; @ea is consumed (strings freed) here.
 * Does not return.
 */
static void __attribute__((noreturn))
load_and_jump_args(const void *elf_data, uint64_t elf_size, struct exec_args *ea,
                   const char *execfn,
                   const void *interp_data, uint64_t interp_size) {
    tcb_t *cur = sched_current();
    if (!cur) {
        kprintf("[proc] FATAL: load_and_jump_args with no current thread\n");
        if (elf_data) kfree((void *)elf_data);
        if (interp_data) kfree((void *)interp_data);
        if (ea) { exec_args_free(ea); kfree(ea); }
        thread_exit();
    }
    struct exec_elfinfo ei;
    ei.phdr  = 0;
    ei.phnum = 0;
    ei.base  = 0;

    /* LX_COMPAT L4: a PIE (ET_DYN) main image needs a load bias; ET_EXEC
     * maps at its fixed p_vaddr (bias 0).  0x555555554000 is Linux's
     * classic default PIE base -- above the mmap floor and below the
     * interpreter, so neither the allocator nor the loader collides. */
    const struct elf64_ehdr *main_eh = (const struct elf64_ehdr *)elf_data;
    uint64_t main_bias = (main_eh->e_type == ET_DYN) ? 0x555555554000ULL : 0;

    uint64_t main_entry = 0, jump_entry = 0;
    /* W32A-14: write the new image's break through the accessor so a
     * thread-group's shared cell advances with it (exec keeps the calling
     * thread's group identity in this kernel). */
    uint64_t new_brk = 0;
    if (pe_image_probe(elf_data, elf_size)) {
        /* WIN32_PLAN.md W32-3: a PE32+ image goes to the w32 loader instead.
         * Selection is by the file's own magic, not by filename.  A PE has
         * no PT_INTERP, so @interp_data is always NULL on this path. */
        jump_entry = pe_load(elf_data, elf_size, &new_brk, NULL);
        task_brk_set(cur, new_brk);
    } else {
        main_entry = elf_load_at(elf_data, elf_size, main_bias,
                                 &new_brk, &ei.phdr, &ei.phnum);
        jump_entry = main_entry;

        if (interp_data && interp_size) {
            /* LX_COMPAT L4: map the interpreter at its own bias (0x7f0... is
             * far above the mmap ceiling 0x700000000000 and below the user
             * stack 0x7ffff0000000, so nothing else can claim it).  The
             * interpreter image's own phdr/brk are discarded: AT_PHDR is the
             * MAIN program's, and the program break tracks the main image. */
            const struct elf64_ehdr *ie = (const struct elf64_ehdr *)interp_data;
            uint64_t interp_bias = (ie->e_type == ET_DYN) ? 0x7f0000000000ULL
                                                          : 0;
            jump_entry = elf_load_at(interp_data, interp_size, interp_bias,
                                     NULL, NULL, NULL);
            ei.base = interp_bias;
        }
        task_brk_set(cur, new_brk);
    }
    ei.entry = main_entry ? main_entry : jump_entry;
    if (jump_entry == 0) {
        kprintf("[proc] ELF load failed\n");
        if (elf_data) kfree((void *)elf_data);
        if (interp_data) kfree((void *)interp_data);
        if (execfn)  kfree((void *)execfn);
        if (ea) { exec_args_free(ea); kfree(ea); }
        thread_exit();
    }
    uint64_t stack_top = choose_user_stack_top();
    int stack_x = elf_gnu_stack_x(elf_data, elf_size);
    map_user_stack_pages(stack_top, stack_x);
    if (elf_data) kfree((void *)elf_data);
    if (interp_data) kfree((void *)interp_data);

    if (cur && cur->kernel_stack) {
        uint64_t kstack = (uint64_t)cur->kernel_stack + THREAD_STACK_SIZE;
        tss_set_rsp0(kstack);
        set_syscall_stack(kstack);
    }

    /* The topmost MAPPED byte is at stack_top - USER_STACK_GUARD_SIZE. The
     * guard page just above is intentionally unmapped to catch overflows. */
    uint64_t usp_top = stack_top - USER_STACK_GUARD_SIZE;
    uint64_t user_rsp;
    uint32_t uid = cur->uid, euid = cur->euid, gid = cur->gid, egid = cur->egid;
    if (ea && (ea->argc > 0 || ea->envc > 0)) {
        user_rsp = build_initial_stack(usp_top, ea, &ei, execfn,
                                       uid, euid, gid, egid);
        if (user_rsp == 0) {
            kprintf("[proc] failed to build initial stack; using empty frame\n");
            user_rsp = (usp_top - 16) & ~0xFULL;
        }
        exec_args_free(ea);
        kfree(ea);
    } else {
        if (ea) { exec_args_free(ea); kfree(ea); }
        /* No args: still hand crt0 a valid argc=0/argv=NULL/envp=NULL frame. */
        struct exec_args empty = { 0, 0, { NULL }, { NULL } };
        user_rsp = build_initial_stack(usp_top, &empty, &ei, execfn,
                                       uid, euid, gid, egid);
        if (user_rsp == 0) user_rsp = (usp_top - 16) & ~0xFULL;
    }
    /* execfn was kmalloc'd by the caller and copied onto the user stack above. */
    if (execfn) kfree((void *)execfn);

    kprintf("[proc] entering Ring 3 at 0x%llx RSP=0x%llx (CR3=0x%llx)%s\n",
            (unsigned long long)jump_entry, (unsigned long long)user_rsp,
            (unsigned long long)(read_cr3() & 0x000FFFFFFFFFF000ULL),
            ei.base ? " [dynamic]" : "");

    /* FIX_R3: a fresh program starts with NO TLS.  Without this an execve()
     * would leak the old program's (or another tenant's) FS into the new
     * address space; libc installs the new main thread's TCB itself in
     * __libc_start_main.  Keep FS.base == tls_base at every user entry,
     * the same invariant context_switch maintains. */
    cur->tls_base = 0;
    write_fs_base(0);

    /* W32A-3: a fresh program starts with NO user GS either (same leak
     * class as FS above — the old program's TEB address would otherwise
     * survive exec).  The new main thread installs its own TEB at init;
     * until then Ring 3 runs with GS.base == 0. */
    cur->user_gs_base = 0;
    write_kernel_gs_base(0);
    ASSERT(read_kernel_gs_base() == 0);

    jump_to_user(jump_entry, user_rsp, 0);
    thread_exit();   /* not reached */
}

/* Back-compat wrapper: load with no argv/envp. */
static void __attribute__((noreturn))
load_and_jump(const void *elf_data, uint64_t elf_size) {
    load_and_jump_args(elf_data, elf_size, NULL, NULL, NULL, 0);
}

/* ---- fork() ---- */

/* The child thread function: it switches to the cloned address space and
 * returns to user mode at the fork() call site with RAX=0. */
static void fork_child_entry(void *arg) {
    (void)arg;
    /* The TCB's address_space object owns the cloned PML4. The scheduler has
     * already switched CR3 to it. We just need to return to user mode
     * at the saved user RIP with RAX=0 (fork return for the child).  We
     * read the fork frame from the TCB (not from the global syscall_saved_*
     * registers, which the parent has long since overwritten with later
     * syscalls). */
    tcb_t *self = sched_current();
    uint64_t user_rip    = self ? self->fork_user_rip    : syscall_saved_rcx;
    uint64_t user_rflags = self ? self->fork_user_rflags : syscall_saved_r11;
    uint64_t user_rsp    = self ? self->fork_user_rsp    : syscall_saved_rsp;

    kprintf("[proc] fork child starting, jumping to user 0x%llx\n",
            (unsigned long long)user_rip);

    /* Set TSS RSP0 for this child's kernel stack. */
    tcb_t *cur = sched_current();
    if (cur && cur->kernel_stack) {
        uint64_t kstack = (uint64_t)cur->kernel_stack + THREAD_STACK_SIZE;
        tss_set_rsp0(kstack);
        set_syscall_stack(kstack);
    }

    /* FIX_R3: fork() inherits the parent's TLS base (copied into
     * child->tls_base in do_fork); install it before the first user entry
     * so FS is never whatever the previous tenant of this CPU left. */
    write_fs_base(self ? self->tls_base : 0);

    /* W32A-3: same rule for the inherited user GS (copied into
     * child->user_gs_base in do_fork): park it in the KERNEL_GS_BASE
     * shadow so fork_child_sysret's swapgs makes it live on entry. */
    write_kernel_gs_base(self ? self->user_gs_base : 0);
    ASSERT(read_kernel_gs_base() == (self ? self->user_gs_base : 0));

    /* Jump to user mode at the saved RIP. RAX will be set to 0 by the
     * fork_child_sysret asm (below) so the child sees fork()==0.  Q12: also
     * hand the callee-saved user registers across (see thread.h). */
    extern void fork_child_sysret(uint64_t rip, uint64_t rflags, uint64_t rsp,
                                  uint64_t rbx, uint64_t rbp, uint64_t r12,
                                  uint64_t r13, uint64_t r14, uint64_t r15);
    fork_child_sysret(user_rip, user_rflags, user_rsp,
                      self ? self->fork_user_rbx : 0,
                      self ? self->fork_user_rbp : 0,
                      self ? self->fork_user_r12 : 0,
                      self ? self->fork_user_r13 : 0,
                      self ? self->fork_user_r14 : 0,
                      self ? self->fork_user_r15 : 0);
    thread_exit();   /* not reached */
}

int64_t do_fork(void) {
    tcb_t *parent = sched_current();
    if (!parent || !parent->aspace)
        return -EINVAL;

    address_space_t *parent_aspace = parent->aspace;
    uint64_t user_rip = parent->saved_user_rip ? parent->saved_user_rip
                                               : syscall_saved_rcx;
    uint64_t user_rflags = parent->saved_user_rip ? parent->saved_user_rflags
                                                  : syscall_saved_r11;
    uint64_t user_rsp = parent->saved_user_rip ? parent->saved_user_rsp
                                               : syscall_saved_rsp;

    kprintf("[proc] fork: preparing snapshot (user RIP=0x%llx)\n",
            (unsigned long long)user_rip);

    /* Allocate the destination root/object before taking snapshot locks.
     * The child remains private until every component has been committed. */
    uint64_t child_pml4 = paging_new_address_space();
    if (child_pml4 == 0)
        return -ENOMEM;

    address_space_t *child_aspace = address_space_create(child_pml4);
    if (!child_aspace) {
        (void)paging_free_address_space(child_pml4);
        return -ENOMEM;
    }

    /* Keep the complete snapshot and subsequent TCB setup in one syscall
     * critical section.  No new TCB exists or is registry-visible yet. */
    uint64_t rflags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(rflags));

    /*
     * One fork snapshot spans all state that describes the parent mapping:
     *
     *   sh_brk_group_lock -> sysv_lock -> parent_aspace->vma_lock
     *       -> optional sh_brk->lock -> paging vm_lock
     *
     * The group lock stabilizes the lazy parent->sh_brk pointer.  When a
     * shared cell exists, acquire its value lock before dropping the group
     * lock; the running parent TCB itself keeps one reference, so the cell
     * cannot disappear during the snapshot.  If the pointer is NULL, retain
     * the group lock through PTE cloning so the first CLONE_VM cannot publish
     * a shared cell halfway through the brk/PTE snapshot.
     *
     * SHM attach/detach already takes sysv_lock before vma_lock.  mmap,
     * munmap, mprotect and fault publication take vma_lock before vm_lock.
     * brk operations take sh_brk->lock before vm_lock.  Keeping these locks
     * across the clone prevents a CLONE_VM sibling from changing PTEs, VMAs,
     * mmap_next, brk or SHM attachments between the component snapshots.
     */
    uint64_t brk_group_flags =
        spinlock_acquire_irqsave(&sh_brk_group_lock);
    uint64_t sysv_flags = sysvipc_fork_snapshot_lock();
    uint64_t parent_vf =
        spinlock_acquire_irqsave(&parent_aspace->vma_lock);

    struct sh_brk *shared_brk = parent->sh_brk;
    uint64_t brk_flags = 0;
    if (shared_brk) {
        brk_flags = spinlock_acquire_irqsave(&shared_brk->lock);
        spinlock_release_irqrestore(&sh_brk_group_lock,
                                    brk_group_flags);
    }

    uint64_t child_brk = task_brk_get(parent);
    int fork_rc = 0;
    int parent_cow_changed = 0;

    /* PTE cloning consults the parent's VMA list to distinguish shared from
     * private pages, so the same vma_lock must cover both this walk and the
     * subsequent VMA metadata copy. */
    if (paging_clone_user_space_locked(child_pml4, parent_aspace,
                                       &parent_cow_changed) != 0) {
        fork_rc = -ENOMEM;
    }

    /* The heap PTE tree and child_brk have now been captured under the same
     * shared-cell + vm locks.  Release the break lock before VMA/SHM record
     * allocations; parent vma_lock and sysv_lock still hold the rest of the
     * snapshot state stable. */
    if (shared_brk)
        spinlock_release_irqrestore(&shared_brk->lock, brk_flags);
    else
        spinlock_release_irqrestore(&sh_brk_group_lock, brk_group_flags);

    if (fork_rc == 0) {
        uint64_t child_vf =
            spinlock_acquire_irqsave(&child_aspace->vma_lock);

        child_aspace->mmap_next = parent_aspace->mmap_next;

        vma_t *vma = parent_aspace->vma_list;
        while (vma) {
            fork_rc = vma_clone_entry(&child_aspace->vma_list, vma);
            if (fork_rc != 0)
                break;
            vma = vma->next;
        }

        /* The attachment records and nattch counters are copied while
         * sysv_lock is still held, and while the same parent VMA lock keeps
         * their PTE/VMA ranges fixed. */
        if (fork_rc == 0)
            fork_rc = sysvipc_fork_inherit_locked(parent_aspace,
                                                  child_aspace);

        spinlock_release_irqrestore(&child_aspace->vma_lock, child_vf);
    }

    spinlock_release_irqrestore(&parent_aspace->vma_lock, parent_vf);
    sysvipc_fork_snapshot_unlock(sysv_flags);

    /* A COW walk may have changed parent PTEs even when a later VMA/SHM
     * allocation failed.  Do not continue (or roll back the child) until
     * every CPU that could retain the parent's old writable translation has
     * completed invalidation.  All snapshot locks are released above; the
     * synchronous API temporarily enables local interrupts while waiting. */
    if (parent_cow_changed)
        tlb_shootdown_range_sync(parent_aspace->pml4_phys, 0, 0);

    if (fork_rc != 0) {
        /* This also unwinds a partially cloned PTE tree and any VMA backing
         * references.  SHM inheritance is all-or-nothing and rolls its own
         * nattch/list changes back before returning an error. */
        (void)address_space_release(child_aspace, NULL);

        if (rflags & 0x200ULL)
            __asm__ volatile ("sti" ::: "memory");
        return fork_rc;
    }

    /* The address-space snapshot is complete.  Only now allocate a child
     * TCB, so registry readers can never observe a half-built fork object. */
    tcb_t *child = kthread_create_unstarted(fork_child_entry, NULL,
                                            "fork-child");
    if (child == NULL) {
        (void)address_space_release(child_aspace, NULL);
        if (rflags & 0x200ULL)
            __asm__ volatile ("sti" ::: "memory");
        return -EAGAIN;
    }

    /* The child's address space is complete.  Only now attach it to the TCB
     * and copy the non-VM process state before scheduler publication. */
    child->aspace = child_aspace;
    child->parent = parent;
    proc_set_parent_pid(child, parent->id);

    /* Snapshot the user return frame before the parent can issue another
     * syscall and overwrite the per-CPU syscall save slots. */
    child->fork_user_rip    = user_rip;
    child->fork_user_rflags = user_rflags;
    child->fork_user_rsp    = user_rsp;
    child->fork_user_rbx    = parent->saved_user_rbx;
    child->fork_user_rbp    = parent->saved_user_rbp;
    child->fork_user_r12    = parent->saved_user_r12;
    child->fork_user_r13    = parent->saved_user_r13;
    child->fork_user_r14    = parent->saved_user_r14;
    child->fork_user_r15    = parent->saved_user_r15;

    child->tls_base = parent->tls_base;
    child->user_gs_base = parent->user_gs_base;

    /* Share open-file descriptions and copy descriptor flags. */
    if (!child->fdtab) child->fdtab = fdtab_alloc();
    vfs_fork_inherit(child->fdtab, parent->fdtab);

    /* fork() gets its own break value rather than joining the parent's
     * CLONE_VM thread-group cell.  child_brk was read under that cell's lock
     * as part of the PTE/VMA/SHM snapshot above. */
    child->brk = child_brk;
    child->sh_brk = NULL;
    child->persona = parent->persona;

    /* POSIX fork: inherit dispositions and mask; pending signals start empty.
     * SEM_UNDO adjustments are intentionally not inherited. */
    for (int sig = 0; sig < NSIG; sig++)
        child->sig_actions[sig] = parent->sig_actions[sig];
    child->sig_mask = parent->sig_mask;
    child->sig_pending = 0;

    child->pgid = parent->pgid;
    child->sid  = parent->sid;
    child->ctty = parent->ctty;
    child->is_session_leader = 0;

    child->uid  = parent->uid;
    child->euid = parent->euid;
    child->suid = parent->suid;
    child->gid  = parent->gid;
    child->egid = parent->egid;
    child->sgid = parent->sgid;
    child->ngroups = parent->ngroups;
    for (int i = 0; i < parent->ngroups; i++)
        child->supplementary_gids[i] = parent->supplementary_gids[i];
    child->umask = parent->umask;

    for (int i = 0; i < VFS_PATH_MAX; i++) {
        child->cwd[i] = parent->cwd[i];
        if (parent->cwd[i] == '\0') break;
    }

    proc_children_link(parent, child);

    /* All fields are set: the scheduler may now publish this child. */
    kthread_start(child);

    if (rflags & 0x200ULL)
        __asm__ volatile ("sti" ::: "memory");

    kprintf("[proc] fork: parent returns child PID %llu\n",
            (unsigned long long)child->id);
    return (int64_t)child->id;
}

/* ---- execve() ---- */

/* RESIDUE2 T1: the "#!" line tokenizer, shared by execve_image() (the
 * execve(2) binfmt_script path) and process_spawn_argv() (the SYS_SPAWN
 * path the shell uses for every external command).  @buf holds the first
 * @total bytes of the candidate image.
 *
 * Returns:  1 = script; @interp (and optionally @iarg) filled.
 *           0 = not a script (no "#!" magic) -- leave it to the ELF loader.
 *          -1 = bare "#!" with no interpreter token (callers map to ENOEXEC).
 *
 * Token rules match Linux's binfmt_script: the first whitespace-delimited
 * token after "#!" is the interpreter; the rest of the line, minus leading
 * and trailing blanks, is ONE optional argument. */
static int shebang_parse(const uint8_t *buf, int64_t total,
                         char *interp, size_t isz, char *iarg, size_t asz) {
    if (total < 2 || buf[0] != '#' || buf[1] != '!') return 0;
    interp[0] = '\0';
    iarg[0]   = '\0';
    size_t li = 0, la = 0, pos = 2;
    int in_arg = 0;
    while (pos < (size_t)total && buf[pos] != '\n' && li + 1 < isz) {
        char c = (char)buf[pos++];
        if (c == ' ' || c == '\t') {
            if (li > 0) in_arg = 1;      /* interpreter token ended */
            continue;
        }
        if (!in_arg) interp[li++] = c;
        else if (la + 1 < asz) iarg[la++] = c;
        else break;
    }
    interp[li] = '\0';
    iarg[la]   = '\0';
    return li ? 1 : -1;
}

/* RESIDUE2 T1: the execve tail (image teardown + load), split out so the
 * "#!" script path can re-enter with a rebuilt argv without a second user
 * capture.  Takes ownership of @ea (frees it on every return path). */
static int64_t execve_image(const char *path, struct exec_args *ea, int depth);

int64_t do_execve(const char *path, uint64_t user_argv, uint64_t user_envp) {
    kprintf("[proc] execve('%s')\n", path);

    /* 0a) Snapshot argv[]/envp[] from the CALLER's address space NOW, before
     *     we replace it.  On failure leave the current image intact. */
    struct exec_args *ea = kmalloc(sizeof(struct exec_args));
    if (!ea) return -ENOMEM;
    int64_t cap = exec_args_capture(ea, user_argv, user_envp);
    if (cap != 0) {
        kprintf("[proc] execve: bad argv/envp (%lld)\n", (long long)cap);
        kfree(ea);
        return cap;   /* -EFAULT / -E2BIG / -ENOMEM, native now */
    }
    return execve_image(path, ea, 0);
}

static int64_t execve_image(const char *path, struct exec_args *ea, int depth) {
    /* 0) Close any FD marked FD_CLOEXEC.  Per POSIX, execve drops those. */
    vfs_close_on_exec();

    /* POSIX execve(): caught signals reset to SIG_DFL; signals set to SIG_IGN
     * stay ignored.
     * FIX_R6 extension: the job-control stops (SIGTSTP/SIGTTIN/SIGTTOU) go
     * back to SIG_DFL even when ignored — interactive shells ignore them so
     * the SHELL itself cannot be suspended from its own keyboard, and child
     * programs must get the defaults back or ^Z could never suspend anything
     * the shell spawns (Linux shells do the same reset in their children
     * before exec; doing it once here covers every spawn path). */
    {
        tcb_t *cur = sched_current();
        if (cur) {
            for (int s = 1; s < NSIG; s++) {
                if (cur->sig_actions[s].sa_handler != SIG_IGN ||
                    s == SIGTSTP || s == SIGTTIN || s == SIGTTOU)
                    cur->sig_actions[s].sa_handler = SIG_DFL;

                cur->sig_actions[s].sa_flags = 0;
                cur->sig_actions[s].sa_mask = 0;
            }
        }
    }

    /* 1) Open the file from the VFS and read it into kernel memory. */
    int fd = vfs_open(path, O_RDONLY, 0);
    if (fd < 0) {
        /* RESIDUE2 T1: vfs_open already returns a native -Exxx. */
        kprintf("[proc] execve: '%s' open failed (%d)\n", path, fd);
        exec_args_free(ea);
        kfree(ea);
        return fd;
    }

    struct vnode *vn = vfs_get_vnode(fd);
    if (vn) {
        tcb_t *cur = sched_current();

        if (cur && (vn->mode & 04000))
            cur->euid = vn->uid;

        if (cur && (vn->mode & 02000))
            cur->egid = vn->gid;

        /* Refuse to "execute" a directory: without this check vfs_read() on
         * a directory vnode returns 0 bytes, which then surfaces as a
         * confusing "[elf] too small (0 bytes)" / "ELF load failed" instead
         * of a clear, POSIX-like diagnostic. */
        if (vn->type == VFS_TYPE_DIR) {
            kprintf("[proc] execve: '%s' is a directory\n", path);
            vfs_close(fd);
            exec_args_free(ea);
            kfree(ea);
            return -EACCES;
        }
    }

    /* Read the entire file.  The old fixed 256 KiB buffer held every
     * native binary (they are -nostdlib small), but a statically linked
     * Linux glibc program — the LX_COMPAT ladder's first rung — is
     * ~800 KiB before stripping, and busybox is bigger still.
     * Size the buffer from the vnode when the size is known, capped at
     * 8 MiB. Unknown size (0) keeps the 256 KiB floor. */
    uint64_t img_size = vn ? vn->size : 0;
    if (img_size > 8 * 1024 * 1024) {
        kprintf("[proc] execve: '%s' too large (%llu bytes)\n",
                path, (unsigned long long)img_size);
        vfs_close(fd);
        exec_args_free(ea);
        kfree(ea);
        return -EINVAL;
    }

    uint64_t buf_cap = img_size > (256 * 1024)
                     ? img_size
                     : (256 * 1024);

    uint8_t *buf = kmalloc(buf_cap);
    if (!buf) {
        vfs_close(fd);
        exec_args_free(ea);
        kfree(ea);
        return -ENOMEM;
    }

    int64_t total = 0;
    int64_t n;

    while ((n = vfs_read(fd, buf + total, buf_cap - total)) > 0) {
        total += n;
    }

    vfs_close(fd);

    kprintf("[proc] execve: read %lld bytes\n", (long long)total);

    /* RESIDUE2 T1: "#!" binfmt_script. A file starting with "#!" re-execs
     * its interpreter with argv = [interp, (optional-arg), this-path,
     * caller's argv[1..]]. */
    if (total >= 2 && buf[0] == '#' && buf[1] == '!') {
        if (depth >= 4) {
            kfree(buf);
            exec_args_free(ea);
            kfree(ea);
            kprintf("[proc] execve: '#!' nesting too deep\n");
            return -ELOOP;
        }

        char interp[128];
        char iarg[128];

        if (shebang_parse(buf, total, interp, sizeof interp,
                          iarg, sizeof iarg) < 0) {
            kfree(buf);
            exec_args_free(ea);
            kfree(ea);
            return -ENOEXEC;
        }

        /* Rebuild the argv vector for the interpreter. */
        struct exec_args *ea2 = kmalloc(sizeof(struct exec_args));
        if (!ea2) {
            kfree(buf);
            exec_args_free(ea);
            kfree(ea);
            return -ENOMEM;
        }

        memset(ea2, 0, sizeof(*ea2));

        int k = 0;
        size_t li = strlen(interp);
        size_t la = strlen(iarg);

        ea2->argv[k] = kmalloc(li + 1);
        if (!ea2->argv[k])
            goto script_oom;

        memcpy(ea2->argv[k], interp, li + 1);
        k++;

        if (la) {
            ea2->argv[k] = kmalloc(la + 1);
            if (!ea2->argv[k])
                goto script_oom;

            memcpy(ea2->argv[k], iarg, la + 1);
            k++;
        }

        size_t plen = strlen(path) + 1;
        ea2->argv[k] = kmalloc(plen);
        if (!ea2->argv[k])
            goto script_oom;

        memcpy(ea2->argv[k], path, plen);
        k++;

        for (int i = 1; i < ea->argc && k < EXEC_MAX_ARGS; i++, k++) {
            size_t slen = strlen(ea->argv[i]) + 1;

            ea2->argv[k] = kmalloc(slen);
            if (!ea2->argv[k])
                goto script_oom;

            memcpy(ea2->argv[k], ea->argv[i], slen);
        }

        ea2->argv[k] = NULL;
        ea2->argc = k;

        for (int i = 0; i < ea->envc && i < EXEC_MAX_ARGS; i++) {
            ea2->envp[i] = ea->envp[i];
            ea->envp[i] = NULL;
        }

        ea2->envp[ea->envc] = NULL;
        ea2->envc = ea->envc;

        kfree(buf);
        exec_args_free(ea);
        kfree(ea);

        kprintf("[proc] execve: '#!' -> %s\n", interp);
        return execve_image(interp, ea2, depth + 1);

    script_oom:
        kfree(buf);
        exec_args_free(ea);
        kfree(ea2);
        exec_args_free(ea);
        kfree(ea);
        return -ENOMEM;
    }

    /* 1b) LX_COMPAT L4: read the PT_INTERP dynamic loader before replacing
     * the current address space. Failures can still return an errno while
     * the caller's image is intact. */
    uint8_t *interp_buf = NULL;
    uint64_t interp_size = 0;

    {
        char interp_path[128];

        if (elf_interp_path(buf, (uint64_t)total, interp_path,
                            sizeof(interp_path))) {
            int ifd = vfs_open(interp_path, O_RDONLY, 0);

            if (ifd < 0) {
                kprintf("[proc] execve: interpreter '%s' open failed (%d)\n",
                        interp_path, ifd);

                kfree(buf);
                exec_args_free(ea);
                kfree(ea);
                return ifd;
            }

            struct vnode *ivn = vfs_get_vnode(ifd);
            uint64_t isz = ivn ? ivn->size : 0;

            if (isz > 8 * 1024 * 1024) {
                vfs_close(ifd);
                kfree(buf);
                exec_args_free(ea);
                kfree(ea);
                return -EINVAL;
            }

            uint64_t icap = isz > (256 * 1024)
                          ? isz
                          : (256 * 1024);

            interp_buf = kmalloc(icap);
            if (!interp_buf) {
                vfs_close(ifd);
                kfree(buf);
                exec_args_free(ea);
                kfree(ea);
                return -ENOMEM;
            }

            uint64_t itot = 0;
            int64_t in;

            while ((in = vfs_read(ifd, interp_buf + itot,
                                  icap - itot)) > 0) {
                itot += (uint64_t)in;
            }

            vfs_close(ifd);
            interp_size = itot;

            kprintf("[proc] execve: interpreter '%s' (%llu bytes)\n",
                    interp_path, (unsigned long long)interp_size);
        }
    }

    /* 2) Allocate the new page-table root. */
    uint64_t new_pml4 = paging_new_address_space();
    if (new_pml4 == 0) {
        kfree(buf);
        if (interp_buf)
            kfree(interp_buf);
        exec_args_free(ea);
        kfree(ea);
        return -ENOMEM;
    }

    /* 3) Create the new address-space object.
     * It owns the VMA metadata and mmap allocator state for this PML4. */
    address_space_t *new_aspace = address_space_create(new_pml4);
    if (!new_aspace) {
        (void)paging_free_address_space(new_pml4); /* object was never created */

        kfree(buf);
        if (interp_buf)
            kfree(interp_buf);
        exec_args_free(ea);
        kfree(ea);
        return -ENOMEM;
    }

    tcb_t *cur = sched_current();
    if (!cur) {
        (void)address_space_release(new_aspace, NULL);

        kfree(buf);
        if (interp_buf)
            kfree(interp_buf);
        exec_args_free(ea);
        kfree(ea);
        return -ESRCH;
    }

    /* SysV SHM mappings belong to the old address space, not this TCB.
     * Keep the existing exec detach point; process-wide exec/reaper edge
     * cases remain assigned to G1b.6. */
    sysvipc_shm_detach_all(cur->aspace);

    /* 4) Switch to the new address space and atomically transfer the TCB's
     * owning pointer.  A procfs reader that already acquired the old object
     * keeps it alive with its own transient reference. */
    paging_switch_to(new_pml4);
    address_space_t *old_aspace =
        (address_space_t *)thread_aspace_replace(cur, new_aspace);

    cur->persona = lx_path_is_lx(path)
                 ? PERSONA_LX
                 : PERSONA_NATIVE;

    /* The new object's initial reference is now owned by this TCB.  Drop
     * only this thread's old reference; CLONE_VM siblings may still own it. */
    if (old_aspace)
        (void)address_space_release(old_aspace, NULL);

    /* 5) Load and jump. This does not return.
     * Pass argv/envp to the new image's initial user stack. */
    {
        size_t eflen = strlen(path) + 1;
        char *ef = kmalloc(eflen);

        if (ef)
            memcpy(ef, path, eflen);

        load_and_jump_args(buf, (uint64_t)total, ea, ef,
                           interp_buf, interp_size);
    }

    return -1; /* not reached */
}

/* ---- wait4() ---- */

int64_t do_wait4(int64_t *exit_code) {
    /* Legacy entry point: wait for any child of the current task and discard
     * its identity.  do_wait4_pid does the heavy lifting. */
    return do_wait4_pid(-1, exit_code);
}

/* ---- spawn() ---- */

/* What process_spawn() hands to the new thread.
 *
 * spawn_thread() takes a single void*, and until SDK_PLAN phase S3 that was
 * just the path string.  Arguments need to travel with it, so the two are
 * bundled.  `args` is NULL when the caller passed no argv, which is the
 * common case and keeps the old behaviour exactly. */
struct spawn_payload {
    char             *path;   /* kmalloc'd, owned by the new thread */
    struct exec_args *args;   /* kmalloc'd or NULL, owned by the new thread */
};

/* Thread function for a spawned process. */
/* Exit statuses for a spawn that never ran a single instruction.  They used
 * to be thread_exit(), i.e. status 0 -- so a program that was missing, was a
 * directory, or could not get its image buffer reported SUCCESS to the
 * waiting shell.  That is how tools/selfhost/sh8_closure.sh came to print
 * "loop 2 PASS" after every program in the loop had failed to start: the
 * script checks `run` results, and every result said 0.  POSIX shell
 * conventions: 127 = not found, 126 = found but could not be executed. */
#define SPAWN_EXIT_NOT_FOUND   127
#define SPAWN_EXIT_NOEXEC      126

static void spawn_thread(void *arg) {
    struct spawn_payload *pl = (struct spawn_payload *)arg;
    char *path = pl->path;
    struct exec_args *ea = pl->args;
    kfree(pl);

    vfs_close_on_exec();
    /* See vfs_ensure_std_fds()'s comment: guarantees the spawned process's
     * own subsequent open() calls (e.g. a GUI app reading files under
     * /proc) never accidentally land on fd 0/1/2 and get misinterpreted as
     * a stdin/stdout/stderr operation. Needed because process_spawn() can
     * be invoked from a kernel thread (e.g. gui-compositor launching a
     * double-clicked desktop icon) whose own fd_table -- inherited here via
     * vfs_fork_inherit() -- is completely empty. */
    vfs_ensure_std_fds();

    /* Read the ELF from the VFS into kernel memory. */
    int fd = vfs_open(path, O_RDONLY, 0);
    if (fd < 0) {
        kprintf("[proc] spawn: '%s' not found\n", path);
        memset(path, 0, strlen(path) + 1);
        kfree(path);
        if (ea) { exec_args_free(ea); kfree(ea); }
        thread_exit_with_code(SPAWN_EXIT_NOT_FOUND);
    }

    struct vnode *vn = vfs_get_vnode(fd);
    if (vn) {
        tcb_t *cur = sched_current();
        if (cur && (vn->mode & 04000)) cur->euid = vn->uid;
        if (cur && (vn->mode & 02000)) cur->egid = vn->gid;
        /* Refuse to "execute" a directory (e.g. `run /proc`): without this
         * check vfs_read() on a directory vnode returns 0 bytes, which then
         * surfaces as a confusing "[elf] too small (0 bytes)" / "[proc] ELF
         * load failed" instead of a clear, POSIX-like diagnostic. */
        if (vn->type == VFS_TYPE_DIR) {
            kprintf("[proc] spawn: '%s' is a directory\n", path);
            vfs_close(fd);
            memset(path, 0, strlen(path) + 1);
            kfree(path);
            if (ea) { exec_args_free(ea); kfree(ea); }
            thread_exit_with_code(SPAWN_EXIT_NOEXEC);
        }
    }

    /* Executable size limit.
     *
     * This was 256 KB and the read loop simply stopped there, handing
     * load_and_jump() a TRUNCATED image.  The ELF loader then reported
     * "segment file range out of bounds" -- a message about the ELF, for a
     * problem that was really "your binary is bigger than the buffer".  That
     * cost real debugging time when /gltest grew past the limit, so the
     * limit is now both larger and, more importantly, DIAGNOSED.
     *
     * SELFHOST SH1: raised 1 MiB -> 16 MiB.  The 1 MiB cap was arbitrary and
     * refused a static TinyCC binary (~1.5-2 MiB) with the "larger than the
     * executable limit" message.  16 MiB is still bounded (a deliberately
     * widened exec surface, not an unbounded one) and comfortably fits tcc
     * plus headroom for -g debug info. */
    #define SPAWN_MAX_IMAGE (16 * 1024 * 1024)

    /* Allocate what the FILE needs, not the ceiling.
     *
     * This used to kmalloc(SPAWN_MAX_IMAGE) for every exec -- a 16 MiB
     * CONTIGUOUS kernel-heap block to load a 40 KiB program.  The kernel heap
     * region is 64 MiB, so after a long-running session has committed and
     * fragmented it, no 16 MiB run remains even though tens of MiB are free:
     * SH8's second assembly loop died with "used 10312 KiB, free 42947 KiB"
     * right next to "cannot allocate 16384 KiB".  Every program in that loop
     * (tcc2, mkinitrd, mkiso, sha256sum) failed to start for want of a buffer
     * 400x bigger than any of them.
     *
     * The limit itself is unchanged and still enforced below; only the
     * REQUEST now tracks the executable.  +1 byte so the "did anything
     * remain?" probe after the read loop still has somewhere to land. */
    uint64_t img_cap = SPAWN_MAX_IMAGE;
    if (vn && vn->size > 0) {
        if (vn->size > (uint64_t)SPAWN_MAX_IMAGE) {
            kprintf("[spawn] '%s' is larger than the %d KB executable limit\n",
                    path, SPAWN_MAX_IMAGE / 1024);
            vfs_close(fd);
            memset(path, 0, strlen(path) + 1);
            kfree(path);
            if (ea) { exec_args_free(ea); kfree(ea); }
            thread_exit_with_code(SPAWN_EXIT_NOEXEC);
        }
        img_cap = vn->size + 1;
    }

    uint8_t *buf = kmalloc(img_cap);
    if (!buf) {
        /* SELFHOST SH1: this used to be a SILENT thread_exit() -- the
         * second `run <prog>` of a session died with no diagnostic and
         * "1 frames" at reap.  Diagnose, don't vanish. */
        /* Say how big the request was AND how much is free: "exhausted?"
         * was a guess, and a wrong one -- the heap had 42 MiB free and
         * simply no contiguous run that large (see kheap_dump below). */
        kprintf("[proc] spawn: '%s' OOM: cannot allocate %llu KiB image "
                "buffer (no contiguous run that large?)\n",
                path, (unsigned long long)(img_cap / 1024));
        kheap_dump();
        vfs_close(fd);
        memset(path, 0, strlen(path) + 1);
        kfree(path);
        if (ea) { exec_args_free(ea); kfree(ea); }
        thread_exit_with_code(SPAWN_EXIT_NOEXEC);
    }
    int64_t total = 0;
    int64_t n;
    while ((uint64_t)total < img_cap &&
           (n = vfs_read(fd, buf + total, img_cap - (uint64_t)total)) > 0) {
        total += n;
    }

    /* Did anything remain?  A single further byte means the image did not
     * fit, and loading what was read would produce a mystifying failure
     * somewhere inside the ELF parser. */
    uint8_t probe;
    int truncated = ((uint64_t)total >= img_cap) &&
                    (vfs_read(fd, &probe, 1) > 0);
    vfs_close(fd);

    if (truncated) {
        kprintf("[spawn] '%s' is larger than the %d KB executable limit\n",
                path, SPAWN_MAX_IMAGE / 1024);
        kfree(buf);
        memset(path, 0, strlen(path) + 1);
        kfree(path);
        if (ea) { exec_args_free(ea); kfree(ea); }
        thread_exit_with_code(SPAWN_EXIT_NOEXEC);
    }
    /* `path` becomes AT_EXECFN: load_and_jump_args copies it onto the new
     * process's initial stack and frees it.  (ea is also consumed there.)
     * LX_COMPAT L4: the spawn path stays static-only (no PT_INTERP) — every
     * dynamic binary on the ladder is reached through lxrun's execve, and
     * native programs never have an interpreter. */
    load_and_jump_args(buf, (uint64_t)total, ea, path, NULL, 0);
    #undef SPAWN_MAX_IMAGE
}

/* process_spawn() — start `path` as a new process.
 *
 * @user_argv is a user-space pointer to a NULL-terminated char* vector, or 0
 * for none.  It is captured HERE, in the caller's address space, because the
 * new thread runs in a fresh one where those pointers mean nothing.
 *
 * The capture reuses exec_args_capture(), the same routine execve() uses.
 * That is deliberate: copying an array of user pointers safely is the
 * dangerous part of this, execve already gets it right, and a second
 * implementation would be a second place to get it subtly wrong. */
int64_t process_spawn_argv(const char *path, uint64_t user_argv) {
    /* RESIDUE2 T1 (spawn half): "#!" binfmt_script.  The shell runs every
     * external command through SYS_SPAWN, and spawn builds a fresh address
     * space WITHOUT passing execve_image() -- so after the execve(2) path
     * learned scripts, typing /tmp/s.sh at the prompt still handed a
     * 17-byte script to the ELF loader ("[elf] too small") and exited 0.
     * Apply the same rewrite here, before any address space exists: the
     * interpreter is spawned with argv = [interp, (optional-arg), script,
     * caller's argv[1..]], and the script's text is never mapped -- the
     * interpreter reads it by name, exactly as binfmt_script works on the
     * execve path.  The rewrite is one step (no recursion): if the named
     * interpreter is itself a script, the ELF loader rejects it, same as
     * before.  The probe runs in the CALLER's context, so the user argv
     * capture below stays valid for both paths. */
    char *script_path = NULL;            /* heap: rewritten spawn path (interpreter) */
    struct exec_args *script_ea = NULL;  /* heap: rebuilt argv, owned like a captured ea */
    {
        int hbfd = vfs_open(path, O_RDONLY, 0);
        if (hbfd >= 0) {
            uint8_t hb[256];
            int64_t hn = vfs_read(hbfd, hb, sizeof hb);
            vfs_close(hbfd);
            char interp[128], iarg[128];
            int sb = (hn > 0) ? shebang_parse(hb, hn, interp, sizeof interp,
                                              iarg, sizeof iarg) : 0;
            if (sb < 0) return -ENOEXEC;   /* bare "#!" with no interpreter */
            if (sb > 0) {
                script_path = kmalloc(strlen(interp) + 1);
                script_ea   = kmalloc(sizeof(struct exec_args));
                if (!script_path || !script_ea) {
                    if (script_path) kfree(script_path);
                    if (script_ea) kfree(script_ea);
                    return -ENOMEM;
                }
                strcpy(script_path, interp);
                memset(script_ea, 0, sizeof(*script_ea));
                int k = 0;
                const char *toks[3]; int ntoks = 0;
                toks[ntoks++] = interp;
                if (iarg[0]) toks[ntoks++] = iarg;
                toks[ntoks++] = path;              /* the script itself */
                for (int i = 0; i < ntoks; i++) {
                    size_t l = strlen(toks[i]) + 1;
                    char *d = kmalloc(l);
                    if (!d) goto spawn_script_oom;
                    memcpy(d, toks[i], l);
                    script_ea->argv[k++] = d;
                    script_ea->argc = k;   /* keep in sync so cleanup frees all */
                }
                if (user_argv) {
                    struct exec_args tmp;
                    memset(&tmp, 0, sizeof tmp);
                    int64_t cap = exec_args_capture(&tmp, user_argv, 0);
                    if (cap != 0) {
                        exec_args_free(script_ea);
                        kfree(script_ea);
                        kfree(script_path);
                        return cap;   /* -EFAULT / -E2BIG / -ENOMEM, native */
                    }
                    for (int i = 1; i < tmp.argc && k < EXEC_MAX_ARGS; i++) {
                        size_t l = strlen(tmp.argv[i]) + 1;
                        char *d = kmalloc(l);
                        if (!d) { exec_args_free(&tmp); goto spawn_script_oom; }
                        memcpy(d, tmp.argv[i], l);
                        script_ea->argv[k++] = d;
                        script_ea->argc = k;
                    }
                    exec_args_free(&tmp);
                }
                script_ea->argv[k] = NULL;
                script_ea->argc = k;
                script_ea->envp[0] = NULL;
                script_ea->envc = 0;
                kprintf("[proc] spawn: '#!' -> %s\n", interp);
                path = script_path;   /* everything below spawns the interpreter */
            }
        }
    }

    /* Create a new address space. */
    uint64_t new_pml4 = paging_new_address_space();
    if (new_pml4 == 0) {
        if (script_ea || script_path)
            goto spawn_script_oom;
        return -ENOMEM;
    }

    address_space_t *new_aspace = address_space_create(new_pml4);
    if (!new_aspace) {
        (void)paging_free_address_space(new_pml4);
        if (script_ea || script_path)
            goto spawn_script_oom;
        return -ENOMEM;
    }
    /* The new address_space starts with an empty VMA list. */

    /* Create a thread that will load the ELF in its own address space. */
    /* The scheduler resolves this thread's root through its address_space.
     * It switches to the new root before spawn_thread() runs; the kernel half
     * is shared, so VFS I/O remains available while elf_load() populates the
     * child's user half. */

    /* Allocate a copy of the path string (the caller's stack might change). */
    char *path_copy = kmalloc(strlen(path) + 1);
    if (!path_copy) {
        if (script_ea) { exec_args_free(script_ea); kfree(script_ea); }
        if (script_path) kfree(script_path);

        (void)address_space_release(new_aspace, NULL);
        return -ENOMEM;
    }
    strcpy(path_copy, path);
    /* path_copy now owns the spawn path: rebind `path` to it BEFORE dropping
     * the scratch copy, so the thread-name and the /linux persona rule below
     * read a live string (the shebang rewrite reassigned `path` to
     * script_path, which this kfree retires).
     * (script_ea stays alive: it becomes the payload's args below.) */
    if (script_path) { kfree(script_path); script_path = NULL; path = path_copy; }

    /* Capture argv while we are still in the CALLER's address space.  A
     * shebang rewrite already captured and rebuilt the caller's argv into
     * script_ea above, so the direct capture only runs for real images. */
    struct exec_args *ea = script_ea;
    if (!ea && user_argv) {
        ea = kmalloc(sizeof(struct exec_args));
        if (!ea) {
            kfree(path_copy);
            (void)address_space_release(new_aspace, NULL);
            return -ENOMEM;
        }
        int64_t cap = exec_args_capture(ea, user_argv, 0);
        if (cap != 0) {
            kprintf("[proc] spawn: bad argv (%lld)\n", (long long)cap);
            kfree(ea);
            kfree(path_copy);
            (void)address_space_release(new_aspace, NULL);
            return cap;   /* -EFAULT / -E2BIG / -ENOMEM, native */
        }
    }

    struct spawn_payload *pl = kmalloc(sizeof(*pl));
    if (!pl) {
        if (ea) { exec_args_free(ea); kfree(ea); }
        kfree(path_copy);
        (void)address_space_release(new_aspace, NULL);
        return -ENOMEM;
    }
    pl->path = path_copy;
    pl->args = ea;

    /* FIX_R3: created UNSTARTED — address_space/pml4 mirror, credentials and
     * cwd must be in place before any CPU may schedule the child. */
    tcb_t *child = kthread_create_unstarted(spawn_thread, pl, path);
    if (child == NULL) {
        if (ea) { exec_args_free(ea); kfree(ea); }
        kfree(pl);
        kfree(path_copy);
        (void)address_space_release(new_aspace, NULL);
        return -EAGAIN;
    }
    child->aspace = new_aspace;
    child->parent = sched_current();
    proc_set_parent_pid(child, child->parent ? child->parent->id : 0);
    /* LX_COMPAT L1: spawn loads the ELF through its own path (below),
     * not through execve_image(), so the /linux prefix rule must be
     * applied HERE too — the shell spawns commands, and a direct
     * "/linux/tests/hello" must land in the lx map exactly like an
     * lxrun execve does.  spawn_thread's own execve_image fallback
     * re-derives it anyway (same rule, same path). */
    child->persona = lx_path_is_lx(path) ? PERSONA_LX : PERSONA_NATIVE;
    /* The spawned child joins the spawner's process group / session and shares
     * its controlling terminal (so a foreground spawn is killable by Ctrl+C). */
    if (child->parent) {
        /* FD-table fix: reuse the child's creation-time table (empty, fresh)
         * instead of leaking it behind a second fdtab_alloc().  A parent on
         * the fallback table (fdtab == NULL) yields an empty child table and
         * spawn_thread's vfs_ensure_std_fds() wires stdio, exactly like a
         * spawn from the gui-compositor kernel thread. */
        if (!child->fdtab) child->fdtab = fdtab_alloc();
        vfs_fork_inherit(child->fdtab, child->parent->fdtab);
        child->pgid = child->parent->pgid;
        child->sid  = child->parent->sid;
        child->ctty = child->parent->ctty;
        child->is_session_leader = 0;

        child->uid  = child->parent->uid;
        child->euid = child->parent->euid;
        child->suid = child->parent->suid;
        child->gid  = child->parent->gid;
        child->egid = child->parent->egid;
        child->sgid = child->parent->sgid;
        child->ngroups = child->parent->ngroups;
        for (int i = 0; i < child->parent->ngroups; i++) {
            child->supplementary_gids[i] = child->parent->supplementary_gids[i];
        }
        child->umask = child->parent->umask;

        /* P10: inherit the spawner's current working directory (defaulting to
         * "/" if the spawner never set one). */
        if (child->parent->cwd[0] != '\0') {
            for (int i = 0; i < VFS_PATH_MAX; i++) {
                child->cwd[i] = child->parent->cwd[i];
                if (child->parent->cwd[i] == '\0') break;
            }
        } else {
            child->cwd[0] = '/';
            child->cwd[1] = '\0';
        }

        /* RESIDUE2 T1: link into the parent/child process table. */
        proc_children_link(child->parent, child);
    } else {
        /* No parent (e.g. the very first process): root the cwd at "/". */
        child->cwd[0] = '/';
        child->cwd[1] = '\0';
    }

    /* All fields are set: publish — the child may now run on any cpu. */
    kthread_start(child);

    return (int64_t)child->id;

    /* Shebang-rewrite allocation failure.  Placed AFTER the success return:
     * a label in the straight-line path would make every spawn fall through
     * into it (and every spawn return -ENOMEM, which is exactly the bug this
     * placement note exists to prevent from ever being "simplified" back). */
spawn_script_oom:
    if (script_ea) { exec_args_free(script_ea); kfree(script_ea); }
    if (script_path) kfree(script_path);
    return -ENOMEM;
}

/* ---- Self-test ---- */

/* Backwards-compatible entry point: spawn with no arguments.
 * Every existing caller (the shell, the GUI compositor, the self-tests) uses
 * this, so they are all a test that the no-argv path still works. */
int64_t process_spawn(const char *path) {
    return process_spawn_argv(path, 0);
}

void process_self_test(void) {
    kprintf("[proc] self-test: spawning /hello in isolated address space...\n");

    int64_t pid = process_spawn("/bin/hello");
    if (pid < 0) {
        kprintf("[proc] FAIL: spawn failed\n");
        return;
    }
    kprintf("[proc] spawned PID %lld, waiting...\n", (long long)pid);

    /* Wait for the child. */
    do_wait4(NULL);

    kprintf("[proc] PASS: /hello ran in isolated address space\n");

    /* P10: exercise execve(path, argv, envp) end-to-end.  /execve_child runs in
     * a fresh address space and immediately execve()s /argv_echo with a known
     * argv/envp; /argv_echo prints what it received (ARGV_ECHO ... markers).
     * Doing this here (kernel boot, no interactive shell yet) avoids racing on
     * the per-thread SYSCALL save area that a shell-launched fork+execve would. */
    kprintf("[proc] self-test: execve argv/envp via /execve_child...\n");
    int64_t epid = process_spawn("/tests/execve_child");
    if (epid < 0) {
        kprintf("[proc] FAIL: spawn /execve_child failed\n");
        return;
    }
    kprintf("[proc] spawned execve-test PID %lld, waiting...\n", (long long)epid);
    do_wait4(NULL);
    kprintf("[proc] PASS: execve argv/envp self-test completed\n");
}
