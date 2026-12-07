/* kernel.c — C entry point (kmain), reached from boot.asm. */

#include <stdint.h>
#include "kernel/kernel.h"
#include "kernel/arch/x86_64/gdt.h"
#include "kernel/arch/x86_64/idt.h"
#include "kernel/arch/x86_64/irq.h"
#include "kernel/arch/x86_64/ioapic.h"
#include "kernel/arch/x86_64/paging.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/kheap.h"
#include "kernel/mm/slab.h"
#include "kernel/lib/kprintf.h"
#include "kernel/lib/klog.h"
#include "kernel/lib/perfstat.h"
#include "kernel/lib/selftest.h"
#include "kernel/lib/stack_protector.h"
#include "kernel/boot_info.h"
#include "kernel/rng.h"
#include "kernel/proc/scheduler.h"
#include "kernel/proc/thread.h"
#include "kernel/proc/user.h"
#include "kernel/proc/process.h"
#include "kernel/arch/x86_64/syscall.h"
#include "kernel/arch/x86_64/tss.h"
#include "kernel/arch/x86_64/smp.h"
#include "kernel/arch/x86_64/diagnostics.h"
#include "kernel/mm/aspace.h"
#include "kernel/lib/abi_probe.h"
#include "kernel/lib/atomic_compat.h"
#include "kernel/fs/vfs.h"
#include "kernel/fs/execpolicy.h"   /* RESIDUE2 T4: policy resolves via VFS */
#include "kernel/net/netdev.h"      /* RESIDUE2 T5: the idle RX drain */
#include "kernel/fs/blkdev.h"
#include "kernel/fs/initrd.h"
#include "kernel/fs/devfs.h"
#include "kernel/fs/procfs.h"
#include "kernel/fs/tmpfs.h"
#include "kernel/fs/diskfs.h"
#include "kernel/fs/documents.h"
#include "kernel/fs/datavol.h"
#include "kernel/fs/home.h"      /* HOME_PLAN H0: /home + user database */
#include "kernel/fs/fat32.h"
#include "kernel/fs/ext2.h"
#include "kernel/fs/usbfs.h"
#include "kernel/fs/buffer_cache.h"
#include "kernel/fs/exfat.h"
#include "kernel/fs/ext4.h"
#include "kernel/fs/btrfs.h"
#include "kernel/fs/f2fs.h"
#include "kernel/fs/ntfs.h"
#include "kernel/fs/fsformat.h"
#include "kernel/fs/fscheck.h"
#include "kernel/net/net.h"
#include "kernel/net/tcp.h"
#include "drivers/uart/uart.h"
#include "drivers/framebuffer/fb.h"
#include "drivers/framebuffer/graphics.h"
#include "drivers/framebuffer/wm.h"
#include "drivers/framebuffer/render3d.h"
#include "drivers/gpu/virtio_gpu.h"
#include "kernel/gui/gui.h"
#include "drivers/keyboard/keyboard.h"
#include "drivers/mouse/mouse.h"
#include "drivers/ahci/ahci.h"
#include "drivers/usb/uhci.h"
#include "drivers/usb/ohci.h"
#include "drivers/usb/ehci.h"
#include "drivers/usb/xhci.h"
#include "drivers/usb/usb_core.h"
#include "drivers/usb/usb_hub.h"
#include "drivers/usb/cdc_acm.h"
#include "drivers/usb/usb_audio.h"
#include "drivers/usb/usb_printer.h"
#include "drivers/usb/usb_string.h"
#include "drivers/usb/usb_isoc.h"
#include "drivers/usb/msc.h"
#include "drivers/usb/hid.h"
#include "drivers/bluetooth/bt.h"
#include "drivers/wifi/wifi.h"
#include "drivers/timer/pit.h"
#include "kernel/arch/arch.h"   /* RESIDUE3 C4: MSI, via the width seam */
#include "drivers/vm/virtual_drivers.h"
#include "drivers/virtio_blk/virtio_blk.h"
#include "kernel/audio/audio.h"

/* OPT_PLAN.md O3: IRQ-4 thunk for the UART TX ring — irq_handler_t takes
 * a registers pointer the UART body has no use for; the adapter lives
 * here because uart.c deliberately does not include irq.h (I6 ratchet). */
static void uart_tx_irq_thunk(struct registers *regs) {
    (void)regs;
    uart_tx_irq();
}

/* Halt the (only) CPU indefinitely with interrupts off. */
void kernel_halt(void) {
    /* RESIDUE2 T3 (writeback): the last flush point.  Dirty cache
     * buffers must reach the device before the CPU stops; after this,
     * a kill loses nothing that the VFS accepted. */
    bc_flush_all();
    /* OPT_PLAN.md O3 (D4): the ring may still hold the last words —
     * drain it synchronously before the lights go out, and latch every
     * later byte onto the synchronous path. */
    uart_flush();
    for (;;) {
        __asm__ volatile ("cli");
        __asm__ volatile ("hlt");
    }
} 

/* ---- AuraLite graphical boot splash ---------------------------------- */

#define BOOT_SPLASH_BG          0x00000000u
#define BOOT_SPLASH_INTERVAL_MS 20u

#define BOOT_SPLASH_RADIUS          26
#define BOOT_SPLASH_STROKE_RADIUS   2

#define BOOT_SPLASH_ARC_MIN_STEPS   16u
#define BOOT_SPLASH_ARC_MAX_STEPS   128u

#define BOOT_SPLASH_Q16_COS         65516LL
#define BOOT_SPLASH_Q16_SIN         1608LL

static int boot_splash_available;
static int boot_splash_started;

static volatile int boot_splash_active;
static volatile int boot_splash_paused;
static volatile int boot_splash_stop_requested;
static volatile int boot_splash_done;

static void boot_splash_draw_background(void) {
    gfx_clear(BOOT_SPLASH_BG);
    gfx_flip();
}

static void boot_splash_prepare(void) {
    gfx_init();

    if (gfx_get_width() == 0 || gfx_get_height() == 0) {
        return;
    }

    boot_splash_draw_background();

    /* The framebuffer is now owned by the graphical boot splash. */
    fb_set_console_enabled(0);
    boot_splash_available = 1;
}

static void boot_splash_rotate_q16(int64_t *x, int64_t *y);
static int32_t boot_splash_round_q16(int64_t value);


static void boot_splash_draw_frame(uint32_t phase) {
    int32_t width = (int32_t)gfx_get_width();
    int32_t height = (int32_t)gfx_get_height();

    if (width <= 0 || height <= 0) {
        return;
    }

    int32_t cx = width / 2;
    int32_t cy = height / 2;

    /* Clear the previous spinner frame. */
    int32_t extent =
        BOOT_SPLASH_RADIUS + BOOT_SPLASH_STROKE_RADIUS + 4;

    int32_t x0 = cx - extent;
    int32_t y0 = cy - extent;
    int32_t x1 = cx + extent + 1;
    int32_t y1 = cy + extent + 1;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > width) x1 = width;
    if (y1 > height) y1 = height;

    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    gfx_fill_rect(
        (uint32_t)x0,
        (uint32_t)y0,
        (uint32_t)(x1 - x0),
        (uint32_t)(y1 - y0),
        BOOT_SPLASH_BG
    );

    /*
     * Smooth triangular pulse:
     * short -> long -> short.
     *
     * One complete length cycle takes 128 frames.
     */
    uint32_t pulse_phase = phase & 127u;

    uint32_t pulse = pulse_phase <= 64u
        ? pulse_phase
        : 128u - pulse_phase;

    /*
     * Smoothstep interpolation in fixed-point integer arithmetic.
     * Produces a smooth transition without abrupt length changes.
     */
    uint32_t smooth =
        (pulse * pulse * (192u - 2u * pulse) * 255u) / 262144u;

    uint32_t sweep_steps =
        BOOT_SPLASH_ARC_MIN_STEPS +
        ((BOOT_SPLASH_ARC_MAX_STEPS -
          BOOT_SPLASH_ARC_MIN_STEPS) * smooth) / 255u;

    /*
     * Rotation is independent of the length animation.
     * Each step rotates by approximately 1.40625 degrees.
     */
    uint32_t rotation_steps = (phase * 3u) & 255u;

    int64_t px = (int64_t)BOOT_SPLASH_RADIUS << 16;
    int64_t py = 0;

    /* Calculate the initial rotation. */
    for (uint32_t i = 0; i < rotation_steps; i++) {
        boot_splash_rotate_q16(&px, &py);
    }

    /*
     * Draw a circular arc using overlapping filled circles.
     *
     * Their overlap creates a continuous stroke, while the first
     * and last circles naturally produce rounded endpoints.
     */
    for (uint32_t i = 0; i <= sweep_steps; i++) {
        int32_t offset_x = boot_splash_round_q16(px);
        int32_t offset_y = boot_splash_round_q16(py);

        int32_t dot_x = cx + offset_x;
        int32_t dot_y = cy + offset_y;

        if (dot_x >= 0 && dot_x < width &&
            dot_y >= 0 && dot_y < height) {
            gfx_fill_circle(
                (uint32_t)dot_x,
                (uint32_t)dot_y,
                BOOT_SPLASH_STROKE_RADIUS,
                GFX_WHITE
            );
        }

        boot_splash_rotate_q16(&px, &py);
    }

    gfx_flip_rect(
        x0,
        y0,
        (uint32_t)(x1 - x0),
        (uint32_t)(y1 - y0)
    );
}

static void boot_splash_rotate_q16(int64_t *x, int64_t *y) {
    int64_t old_x = *x;
    int64_t old_y = *y;

    *x = (old_x * BOOT_SPLASH_Q16_COS -
          old_y * BOOT_SPLASH_Q16_SIN) >> 16;

    *y = (old_x * BOOT_SPLASH_Q16_SIN +
          old_y * BOOT_SPLASH_Q16_COS) >> 16;
}

static int32_t boot_splash_round_q16(int64_t value) {
    if (value >= 0) {
        return (int32_t)((value + 32768) >> 16);
    }

    return -(int32_t)((-value + 32768) >> 16);
}

static void boot_splash_thread(void *arg) {
    (void)arg;

    uint32_t phase = 0;

    for (;;) {
        if (__sync_fetch_and_add(&boot_splash_stop_requested, 0)) {
            break;
        }

        if (!__sync_fetch_and_add(&boot_splash_active, 0)) {
            __sync_lock_test_and_set(&boot_splash_paused, 1);
            timer_sleep_ms(BOOT_SPLASH_INTERVAL_MS);
            continue;
        }

        __sync_lock_test_and_set(&boot_splash_paused, 0);

        boot_splash_draw_frame(phase++);
        timer_sleep_ms(BOOT_SPLASH_INTERVAL_MS);
    }

    __sync_lock_test_and_set(&boot_splash_paused, 1);
    __sync_lock_test_and_set(&boot_splash_done, 1);

    thread_exit();
}

static void boot_splash_start(void) {
    if (!boot_splash_available || boot_splash_started) {
        return;
    }

    __sync_lock_test_and_set(&boot_splash_active, 1);
    __sync_lock_test_and_set(&boot_splash_paused, 0);
    __sync_lock_test_and_set(&boot_splash_stop_requested, 0);
    __sync_lock_test_and_set(&boot_splash_done, 0);

    if (!kthread_create(boot_splash_thread, NULL, "boot-splash")) {
        __sync_lock_test_and_set(&boot_splash_active, 0);
        kprintf("[boot-splash] worker creation failed\n");
        return;
    }

    boot_splash_started = 1;
    kprintf("[boot-splash] animation started\n");
}

static void boot_splash_pause(void) {
    if (!boot_splash_started) {
        return;
    }

    __sync_lock_test_and_set(&boot_splash_active, 0);

    while (!__sync_fetch_and_add(&boot_splash_paused, 0)) {
        timer_sleep_ms(10);
    }
}

static void boot_splash_resume(void) {
    if (!boot_splash_started ||
        __sync_fetch_and_add(&boot_splash_stop_requested, 0)) {
        return;
    }

    __sync_lock_test_and_set(&boot_splash_paused, 0);
    __sync_lock_test_and_set(&boot_splash_active, 1);
}

static void boot_splash_stop(void) {
    if (!boot_splash_started) {
        return;
    }

    boot_splash_pause();

    __sync_lock_test_and_set(&boot_splash_stop_requested, 1);

    while (!__sync_fetch_and_add(&boot_splash_done, 0)) {
        timer_sleep_ms(10);
    }

    boot_splash_started = 0;
}

/* ============================================================================
 * Experimental Filesystems Smoke Tests (Task 5)
 * Included here for verification, but disabled during normal boot to ensure stability.
 * ============================================================================ */
void test_buffer_cache(void) {
    kprintf("[test] test_buffer_cache: running smoke test...\n");
    struct buffer *b = bc_get(0, 0);
    if (b) {
        kprintf("[test] test_buffer_cache: bc_get success\n");
        bc_release(b);
        kprintf("[test] test_buffer_cache: PASS\n");
    } else {
        kprintf("[test] test_buffer_cache: FAIL\n");
    }
}

void test_ext4_smoke(void) {
    kprintf("[test] test_ext4_smoke: running smoke test...\n");
    int result = ext4_self_test();
    if (result == 0) {
        kprintf("[test] test_ext4_smoke: PASS\n");
    } else if (result == -1) {
        kprintf("[test] test_ext4_smoke: SKIP (not mounted)\n");
    } else {
        kprintf("[test] test_ext4_smoke: FAIL (error %d)\n", result);
    }
}

void test_btrfs_smoke(void) {
    kprintf("[test] test_btrfs_smoke: running smoke test...\n");
    int result = btrfs_self_test();
    if (result == 0) {
        kprintf("[test] test_btrfs_smoke: PASS\n");
    } else if (result == -1) {
        kprintf("[test] test_btrfs_smoke: SKIP (not mounted)\n");
    } else {
        kprintf("[test] test_btrfs_smoke: FAIL (error %d)\n", result);
    }
}

void test_f2fs_smoke(void) {
    kprintf("[test] test_f2fs_smoke: running smoke test...\n");
    int result = f2fs_self_test();
    if (result == 0) {
        kprintf("[test] test_f2fs_smoke: PASS\n");
    } else if (result == -1) {
        kprintf("[test] test_f2fs_smoke: SKIP (not mounted)\n");
    } else {
        kprintf("[test] test_f2fs_smoke: FAIL (error %d)\n", result);
    }
}

/* F7 (FSFULL_PLAN.md): the five on-disk filesystem self-tests run in the
 * FULL selftest lane when their volumes are mounted.  Each self-test skips
 * cleanly when its volume is absent, so normal boot (FAST/OFF) is untouched.
 * exFAT and NTFS previously only did a mount-detection check; they now run
 * the real exfat_self_test()/ntfs_self_test() like the other three. */
void test_exfat_selftest(void) {
    kprintf("[test] test_exfat_selftest: running self-test...\n");
    int result = exfat_self_test();
    if (result == 0)
        kprintf("[test] test_exfat_selftest: PASS\n");
    else if (result == -1)
        kprintf("[test] test_exfat_selftest: SKIP (not mounted)\n");
    else
        kprintf("[test] test_exfat_selftest: FAIL (error %d)\n", result);
}

void test_ntfs_selftest(void) {
    kprintf("[test] test_ntfs_selftest: running self-test...\n");
    int result = ntfs_self_test();
    if (result == 0)
        kprintf("[test] test_ntfs_selftest: PASS\n");
    else if (result == -1)
        kprintf("[test] test_ntfs_selftest: SKIP (not mounted)\n");
    else
        kprintf("[test] test_ntfs_selftest: FAIL (error %d)\n", result);
}

void run_fs_selftests(void) {
    kprintf("[test] running on-disk filesystem self-tests (FULL lane)...\n");
    test_ext4_smoke();
    test_btrfs_smoke();
    test_f2fs_smoke();
    test_exfat_selftest();
    test_ntfs_selftest();
}

void kmain(boot_info_t *boot_info) {
    /* Latch the bootloader handoff pointer BEFORE any other subsystem
     * touches it -- stack_protector_init(), uart_init(), etc. all read
     * from boot_info via boot_get_*() accessors. */
    boot_info_init(boot_info); 

    fb_set_console_enabled(0);

    /* Order matters for diagnosability: each subsystem prints its own status,
       so if the boot stalls or triple-faults we can see exactly how far it got. */
    uart_init();
    stack_protector_init();

    fb_init();
    
    kprintf("[boot] UART (COM1) initialised @ 115200 baud\n");
    kprintf("[boot] framebuffer console initialised\n");
    /* CI FIX (2026-11-07): a pixel console costs ~3.5x the boot under TCG
     * (9.5 s -> 33.9 s wall to the shell) because every scroll copies the
     * 3 MiB shadow.  The harness reads the UART and asks for the text
     * mirror to be skipped, which restores the boot budget the whole
     * integration suite was written against.  The framebuffer itself is
     * untouched: the GUI, the splashes and every rendering gate still
     * draw.  Default (no knob) is the graphical console. */
    {
        extern int fwcfg_fbconsole_off(void);
        if (fwcfg_fbconsole_off()) {
            fb_set_console_enabled(0);
            kprintf("[fb] console mirror off (fw_cfg opt/auralite.fbconsole="
                    "off): serial only, framebuffer still initialised\n");
        }
    }

    gdt_init();
    kprintf("[boot] GDT loaded (kernel + user segments; TSS slot pending)\n");

    idt_init();
    kprintf("[boot] IDT installed: 256 gates\n");

    pic_init();
    kprintf("[boot] PIC remapped (IRQs -> vectors 32-47), all masked\n");

    __asm__ volatile ("sti");   /* interrupts on; exceptions fire regardless */

    syscall_init();
    kprintf("[boot] SYSCALL/SYSRET configured\n");

    kprintf("\n");
    kprintf("==============================================\n");
    kprintf(" Hello from AuraLite OS kernel!                     \n");
    kprintf("  x86_64 long mode, booted via %s               \n",
            boot_info->boot_from_uefi ? "UEFI" : "BIOS");
    kprintf("==============================================\n");
    kprintf("\n");

    kprintf("[kernel] %s version %s\n", AURALITE_NAME, AURALITE_VERSION);
    kprintf("[kernel] build: %s %s\n", __DATE__, __TIME__);

    /* HW_PLAN H0: the feature receipts.  One line per boot, printed
     * before anything acts on them, so every lane (qemu64, -cpu max,
     * metal) leaves a record of what the CPU actually offered -- the
     * receipt IS the compatibility matrix (HW D4), and the H2/H3/H4
     * phases gate on these exact lines.  Body lives in the arch tree
     * (diagnostics.c): cpuid/rdmsr are x86 by nature, and ratchet 2
     * fired when a first draft put them here -- working as built. */
    diag_cpu_feature_receipts();

    kprintf("[boot]  handoff magic=0x%016llx path=%s\n",
            (unsigned long long)boot_info->magic,
            boot_info->boot_from_uefi ? "UEFI" : "BIOS");

    uint64_t mem = boot_get_usable_memory();
    kprintf("[mm]    usable memory: %llu bytes (%llu KiB / %llu MiB)\n",
            (unsigned long long)mem,
            (unsigned long long)(mem / 1024ULL),
            (unsigned long long)(mem / (1024ULL * 1024ULL)));
    kprintf("[mm]    HHDM offset: 0x%016llx\n",
            (unsigned long long)boot_get_hhdm_offset());

    kprintf("\n[kernel] interrupts enabled, exception handling online.\n");

    /* OPT_PLAN.md O3: arm the UART TX ring now that the IDT/PIC are live.
     * The thunk exists because uart.c deliberately does not include
     * irq.h (the I6 include ratchet); kernel.c already does.  IRQ 4
     * survives the IOAPIC takeover via the identity-mapped GSI 4 entry. */
    irq_register_handler(4, uart_tx_irq_thunk);
    uart_tx_ring_enable();
    kprintf("[uart] TX ring armed (16 KiB buffer, THRE IRQ 4)\n");

    /* OPT_PLAN.md O2: pick the self-test intensity before the first
     * scaled self-test runs.  fw_cfg (QEMU) can override the build
     * default; the line is greppable and states both mode and source. */
    {
        extern void fwcfg_selftest_probe(void);
        fwcfg_selftest_probe();
        kprintf("[selftest] mode: %s (%s)\n",
                selftest_mode_name(), selftest_mode_source());
    }

    /* FSFULL_PLAN.md F1: the auto-format gate for the experimental
     * filesystems, probed before any of them can mount.  fw_cfg can
     * override the build default; the line is greppable and states both
     * value and source. */
    {
        extern void fwcfg_fsformat_probe(void);
        fwcfg_fsformat_probe();
        kprintf("[fsformat] auto-format: %s (%s)\n",
                fs_format_allowed() ? "ENABLED" : "DISABLED",
                fs_format_source());
    }

    /* RESIDUE2 T3: the read-only FAT32/ext2 consistency walkers are an
     * opt-in boot diagnostic; the gate prints its state like the two
     * knobs before it. */
    {
        extern void fwcfg_fscheck_probe(void);
        fwcfg_fscheck_probe();
        kprintf("[fscheck] consistency walk: %s (%s)\n",
                fscheck_enabled() ? "ENABLED" : "DISABLED",
                fscheck_source());
    }

    /* RESIDUE3 C4 (RES-36): the MSI switch, read with the other knobs so
     * every device probed later sees the final answer. */
    {
        extern void fwcfg_msi_probe(void);
        fwcfg_msi_probe();
        /* The cause, not just the state: the disabled lane used to print
         * "DISABLED (build default on)", which reads like a contradiction. */
        kprintf("[msi] message-signalled interrupts: %s (%s)\n",
                msi_enabled() ? "ENABLED" : "DISABLED",
                msi_enabled() ? "build default on"
                              : "fw_cfg opt/auralite.msi=off");
    }

    kprintf("[boot] initialising physical memory manager...\n");
    pmm_init();
    /* HW H3 follow-up: the fb console's RAM shadow needs frames; arm
     * it the moment they exist so scrolls never read WC memory (the
     * measured WHPX 3-4-lines/s crawl). */
    fb_arm_shadow();
    pmm_self_test();

    kprintf("[boot] initialising virtual memory manager...\n");
    paging_init();
    fb_vga_lock_mmio();
    paging_self_test();

    /* HW H3: the framebuffer goes write-combining (PAT4) now that the
     * VMM can split the HHDM's huge pages under it.  On TCG this is a
     * correctness-only change (memory types are ignored there); the
     * probe line it prints is what the smokes pin. */
    paging_fb_set_wc();

    kprintf("[boot] initialising kernel heap...\n");
    kheap_init();
    kheap_self_test();

    slab_init();

    /* Prepare the graphical boot screen while memory is available. */
    boot_splash_prepare();

    tss_init();
    kprintf("[boot] TSS loaded (RSP0 + IST1 for #DF)\n");

    /* FIX_R0: read back the TSS/IDT as loaded and report whether the IST is
     * actually armed, so FIX_R1's change becomes visible in the boot log
     * rather than only in the source. */
    diag_ist_self_check();

    kprintf("[boot] initialising SMP...\n");
    smp_init();
    smp_self_test();

    /* M2: switch the BSP from the 8259 PIC/"virtual-wire" path onto the I/O
     * APIC for legacy IRQ delivery.  Must run AFTER smp_init() (which calls
     * lapic_enable(), mapping the Local APIC and giving us a usable APIC ID)
     * and BEFORE pit_init(), so the very first PIT tick arrives over the I/O
     * APIC instead of through the PIC.  On failure (no IOAPIC) it leaves the
     * PIC path intact and we simply continue.  APs are unaffected -- they run
     * their own Local APIC timer. */
    ioapic_init();

    kprintf("[boot] initialising timer (PIT @ 100 Hz)...\n");
    pit_init(100);
    timer_self_test();

    /* N0 (INTERNET_PLAN.md): the kernel CSPRNG.  Detects RDRAND/RDSEED and
     * seeds from them when present; otherwise arms the interrupt-jitter
     * pool and refuses to serve (-ENOSYS) until it is stirred.  Must come
     * after the timer so timer_get_ticks() is live. */
    rng_init();

    kprintf("[boot] initialising scheduler...\n");
    sched_init();

    boot_splash_start();

    scheduler_self_test();

    kprintf("[boot] probing virtual machine hardware catalog...\n");
    virtual_drivers_init();

    kprintf("[boot] initialising audio subsystem...\n");
    audio_init();

    kprintf("[boot] initialising virtual file system...\n");
    vfs_init();
    /* RESIDUE2 T4: the installation policy judges writes through the VFS —
     * symlinks on the path resolve before the allowlist sees it. */
    execpolicy_set_vfs_resolver(vfs_realpath);

    /* Mount the initrd (USTAR) at "/" if the bootloader provided one.
     * boot_info reports the initrd as a raw physical address; convert it
     * to a kernel-visible pointer by adding the HHDM offset. */
    {
        uint64_t initrd_size = 0;
        uint64_t initrd_phys = boot_get_initrd(&initrd_size);
        if (initrd_phys != 0 && initrd_size != 0) {
            uint64_t hhdm = boot_get_hhdm_offset();
            if (initrd_init(hhdm + initrd_phys, initrd_size) == 0) {
                vfs_mount("/", &initrd_ops, NULL);
                vfs_list("/");
            } else {
                kprintf("[vfs] WARNING: initrd failed to initialise; "
                        "booting without it\n");
            }
        } else {
            kprintf("[vfs] WARNING: no initrd loaded\n");
        }
    }

    /* Mount devfs at "/dev".  RESIDUE2 T3 (RES-07): devfs.c is now the
     * portable core (null + zero); the x86_64-only devices (tty0, audio)
     * attach through devfs_ext.c before the mount goes live. */
    devfs_init();
    devfs_ext_init();
    vfs_mount("/dev", &devfs_ops, NULL);

    /* Mount procfs at "/proc". */
    procfs_init();

    /* Mount writable tmpfs at "/tmp", and a second volume at "/opt".
     *
     * /opt is where installed packages go (FSLAYOUT_PLAN phase F1).  It is a
     * separate volume, not a directory inside /tmp, so that scratch traffic
     * cannot crowd out an installed program.
     *
     * It is in-memory, so it does NOT survive a reboot.  The plan asks for a
     * location that persists; making that true needs a writable disk that is
     * present on every boot, and the persistent filesystems here mount only
     * when their device exists.  Shipping /opt as tmpfs now means apm stops
     * installing into a directory whose whole purpose is to be wiped, which
     * is the defect that mattered; the durability is a separate change with a
     * separate dependency, and it is recorded in TODO.md rather than
     * pretended away. */
    tmpfs_init();
    vfs_mount("/tmp", &tmpfs_ops, tmpfs_volume_tmp());
    vfs_mount("/opt", &optfs_ops, tmpfs_volume_opt());
    vfs_mount("/dev/shm", &shmfs_ops, tmpfs_volume_shm());   /* Q12 */
    /* OF0 (OFFICE_PLAN.md): the office suite's one writable document
     * location.  Its own volume, so scratch traffic in /tmp cannot delete a
     * document, and a mount point rather than a symlink because this VFS
     * does not follow symlinks when creating a file. */
    vfs_mount("/documents", &tmpfs_ops, tmpfs_volume_doc());
    tmpfs_self_test();

    /* HOME_PLAN H0: /home and the user database.  Runs right after the
     * tmpfs volumes are live and before anything can open a user file: it
     * mounts /home as its own volume, parses /etc/passwd from the initrd
     * into the kernel's user table (so getpwuid() answers with a real
     * record), creates each record's home directory and proves the first
     * one writable.  Never fatal -- a missing passwd or an unwritable
     * volume prints its reason and the system boots on. */
    home_init();
    home_self_test();

    /* Mount usbfs at "/usb". It shows the active hotplug USB mass-storage device. */
    usbfs_init();
    vfs_mount("/usb", &usbfs_ops, NULL);

    /* Quick VFS sanity check. */
    vfs_self_test();

    kprintf("[boot] initialising network stack...\n");
    int net_status = net_init();
    if (net_status == 0) {
        net_self_test();
        net_dns_self_test();
        tcp_x5_self_test();   /* X5: concurrent-connection + full-table gate */
        tcp6_self_test();     /* Y3: TCP-over-IPv6 receipt (skips if no peer) */
    } else if (net_status > 0) {
        kprintf("[net] fallback IP active; skipping online self-tests to keep boot fast\n");
    } else {
        kprintf("[net] network unavailable; continuing boot without online self-tests\n");
    }

    /* C7: the 1 MiB window-scaling lane.  It runs whenever fw_cfg asks for
     * it (opt/auralite.tcp_ws=big:clamped) and prints nothing otherwise.
     * Deliberately OUTSIDE the net_status==0 branch above: the lane's peer is
     * a real Linux host on a TAP link, which serves no DHCP — so the guest
     * reaches it through the static fallback, exactly the case that branch
     * skips. */
    {
        extern void tcp_ws_lane_boot_probe(void);
        tcp_ws_lane_boot_probe();
    }

    /* F2 (FSFULL_PLAN.md): the buffer cache is created BEFORE any
     * filesystem touches a device, so exFAT/NTFS (which already read
     * through bc_get) and now ext4/btrfs/f2fs (which read through the
     * shared fs_read_block/fs_write_block helpers) never hit an
     * uninitialised cache.  bc_init only allocates its pool from the
     * kernel heap (kheap_init above), so it is safe to run here. */
    kprintf("[boot] initialising buffer cache...\n");
    bc_init();

    /* AHCI SATA driver. */
    kprintf("[boot] initialising AHCI SATA driver...\n");
    ahci_init();
    ahci_self_test();
    ahci_register_blkdevs();   /* PARITY P1: ports become blkdev ids */
    /* RESIDUE2 T3: start writeback only after the cache, scheduler and
     * block-device registry are ready.  PIT IRQs now wake this worker
     * instead of issuing synchronous device writes in interrupt context. */
    if (pit_start_writeback_worker() != 0) {
        kprintf("[bc] WARNING: periodic writeback worker unavailable; "
                "dirty data will drain on eviction/sync/halt\n");
    }
    if (diskfs_init() == 0) {
        vfs_mount("/disk", &diskfs_ops, NULL);
        diskfs_self_test();
    }
    if (fat32_init() == 0) {
        vfs_mount("/fat", &fat32_ops, NULL);
        fat32_self_test();
    }

    /* OF0 (OFFICE_PLAN.md): the office suite's one writable document
     * location.  It has to exist before the GUI shell starts, and its
     * durability is a property of the machine, so it is decided and
     * announced here rather than guessed by an application.  Called after
     * every disk filesystem has had its chance to mount -- /documents
     * prefers a real directory filesystem and falls back to tmpfs. */
    documents_init();

    /* VirtIO Block driver. */
    if (virtio_blk_init() == 0) {
        kprintf("[boot] virtio-blk initialized\n");
    }

    /* RESIDUE3 C7b: NVMe.  Probed AFTER the other block drivers on purpose:
     * blkdev ids follow registration order, and the filesystem mount order
     * below ("second disk -> /ext2") is what makes an NVMe namespace the
     * disk a boot mounts when one is attached. */
    {
        extern int nvme_init(void);
        extern void nvme_self_test(void);
        if (nvme_init() == 0) {
            kprintf("[boot] nvme initialized\n");
            nvme_self_test();
        }
    }

    /* ext2 prefers the *second* disk so /fat and /ext2 stay independent.
     * If only one disk is present, ext2 falls back to it (but skips formatting
     * to avoid clobbering FAT32).  Since P1 these are blkdev ids: id N is the
     * N-th detected disk, whatever the driver behind it. */
    if (blkdev_count() > 1) {
        if (ext2_init(-1) == 0) {
            vfs_mount("/ext2", &ext2_ops, NULL);
            ext2_self_test();
        }
    } else {
        kprintf("[ext2] no second AHCI disk; /ext2 not mounted "
                "(pass two -drive options to QEMU to enable)\n");
    }

    /* ========================================================================
     * Experimental Filesystems (Phase 14+)
     * To avoid auto-format collisions on the primary disk (blkdev 0) or ext2
     * disk (blkdev 1), each experimental FS requires its own dedicated disk.
     * ======================================================================== */
    /* FSFULL F1: mount each experimental filesystem ONLY when its init
     * accepted the volume.  Three distinguishable states, each with its
     * own greppable line: no disk present, mounted, refused (foreign or
     * unreadable volume).  A refused init must never be followed by
     * vfs_mount — a mounted-but-uninitialised driver is how /ext4 used
     * to resolve into garbage. */
    /* FSMODERN M1: exFAT moves to the 5th slot (was the 3rd), and /data
     * takes the 3rd.
     *
     * Why the swap rather than a flag: the default `make run` attaches three
     * disks -- exchange FAT32 (blk0), ext2 (blk1) and now the persistent
     * volume (blk2).  exFAT was claiming that third disk on every default
     * boot and splitting it into 4 KiB clusters it did not need, while the
     * machine had no durable storage for the user at all.  exFAT is an
     * EXCHANGE format (it exists so a card written on one machine reads on
     * another); it does not need to mount on a boot where nobody plugged a
     * card in.  /data does: it holds the user's files.  So the priority
     * order changes, and `[exfat] no 5th AHCI disk` on a default boot is
     * the correct, expected line rather than a regression.
     *
     * The slot numbers are otherwise unchanged: ext4 4th, btrfs 6th, f2fs
     * 7th (see the ladder below, whose text says which disk each wants). */
    int dev_exfat = (blkdev_count() > 5) ? 5 : -1;
    if (dev_exfat >= 0) {
        if (exfat_init(dev_exfat) == 0) {
            vfs_mount("/exfat", &exfat_ops, NULL);
        } else {
            kprintf("[exfat] foreign volume on device %d; /exfat not mounted\n",
                    dev_exfat);
        }
    } else {
        kprintf("[exfat] no 6th AHCI disk (the 3rd is /data); /exfat not "
                "mounted -- exFAT is an exchange format, attach a card image "
                "as the 5th disk to use it\n");
    }

    int dev_ext4 = (blkdev_count() > 3) ? 3 : -1;
    if (dev_ext4 >= 0) {
        if (ext4_init(dev_ext4) == 0) {
            vfs_mount("/ext4", &ext4_ops, NULL);
        } else {
            kprintf("[ext4] foreign volume on device %d; /ext4 not mounted\n",
                    dev_ext4);
        }
    } else {
        kprintf("[ext4] no 4th AHCI disk; /ext4 not mounted\n");
    }

    int dev_btrfs = (blkdev_count() > 4) ? 4 : -1;
    if (dev_btrfs >= 0) {
        if (btrfs_init(dev_btrfs) == 0) {
            vfs_mount("/btrfs", &btrfs_ops, NULL);
        } else {
            kprintf("[btrfs] foreign volume on device %d; /btrfs not mounted\n",
                    dev_btrfs);
        }
    } else {
        kprintf("[btrfs] no 5th AHCI disk; /btrfs not mounted\n");
    }

    int dev_f2fs = (blkdev_count() > 6) ? 6 : -1;
    if (dev_f2fs >= 0) {
        if (f2fs_init(dev_f2fs) == 0) {
            vfs_mount("/f2fs", &f2fs_ops, NULL);
        } else {
            kprintf("[f2fs] foreign volume on device %d; /f2fs not mounted\n",
                    dev_f2fs);
        }
    } else {
        kprintf("[f2fs] no 7th AHCI disk; /f2fs not mounted\n");
    }

    /* F5b: NTFS is the last experimental filesystem.  A single 6-port ICH9
     * AHCI controller exposes blkdev 0-5, all assigned to earlier
     * filesystems, so a fixed NTFS slot at blkdev 6 is unreachable in QEMU.
     * Auto-detect instead: mount /ntfs on the first reachable device that
     * carries a genuine NTFS signature.  ntfs_init() is signature-gated, so
     * it cannot misclaim a dedicated slot (ext2/exfat/ext4/btrfs/f2fs each
     * refuse the foreign OEM first; diskfs/ext2, which may format their own
     * slots, only ever see non-NTFS bytes there). */
    /* FSMODERN M1: /data, the persistent volume.
     *
     * Placed HERE, after the whole mount ladder above and before NTFS's
     * auto-detect, for two reasons: /data takes the lowest disk id no other
     * filesystem claimed (so it must run after every claimer has had its
     * turn), and it must run before NTFS probes, because that probe walks
     * every device and could otherwise claim the same free disk.
     *
     * Before M1 this tree had no filesystem that was both mounted on a
     * default boot and survived a reboot: /disk,/fat,/ext2 are reachable
     * but flat or exchange-shaped, and /home,/opt,/documents are tmpfs.
     * /data is the CoW filesystem (every block copy-on-write, every block
     * SHA-256 checked) on a disk of its own -- the substrate M6's AuraFS
     * grows from.  Never fatal: with no spare disk the receipt says so. */
    datavol_init();

    int dev_ntfs = -1;
    for (int d = 0; d < blkdev_count(); d++) {
        if (ntfs_init(d) == 0) { dev_ntfs = d; break; }
    }
    if (dev_ntfs >= 0) {
        vfs_mount("/ntfs", &ntfs_ops, NULL);
    } else {
        kprintf("[ntfs] no NTFS volume on a reachable device; /ntfs not mounted\n");
    }

    /* F7 (FSFULL_PLAN.md): the five on-disk filesystem self-tests run in the
     * FULL selftest lane (-fw_cfg opt/auralite.selftest,string=full, or
     * make SELFTEST=full) when their volumes are mounted.  Each self-test
     * SKIPs when its volume is absent, so FAST/OFF normal boot output is
     * unchanged.  Previously these were wired to a commented-out
     * experimental-tests gate that never ran. */
    if (selftest_mode() == SELFTEST_FULL)
        run_fs_selftests();

    /* RESIDUE2 T3: defensive consistency walk over the mature disk
     * filesystems, opt-in via fw_cfg (see fscheck.c).  Read-only by
     * contract; every finding is a named line an integration case can
     * grep, and a clean volume prints the CLEAN summary instead. */
    if (fscheck_enabled()) {
        int fb = fat32_get_bdev();
        if (fb >= 0)
            fscheck_fat32(fb, fat32_get_base_lba());
        int eb = ext2_get_bdev();
        if (eb >= 0)
            fscheck_ext2(eb, ext2_get_base_lba());
        if (fb < 0 && eb < 0)
            kprintf("[fscheck] no FAT32/ext2 volume mounted; nothing to walk\n");
    }

    /* USB UHCI + OHCI + EHCI drivers. */
    kprintf("[boot] initialising USB (UHCI) driver...\n");
    uhci_init();
    uhci_self_test();

    kprintf("[boot] initialising USB (OHCI) driver...\n");
    ohci_init();
    ohci_self_test();

    kprintf("[boot] initialising USB (EHCI) driver...\n");
    ehci_init();
    ehci_self_test();

    kprintf("[boot] initialising USB (xHCI) driver...\n");
    xhci_init();
    xhci_self_test();

    /* USB core + full stack enumeration. */
    kprintf("[boot] initialising USB device core — FULL SUPPORT...\n");
    usb_string_init();
    usb_isoc_init();
    usb_hub_init();
    usb_enumerate_all();
    usb_core_self_test();

    kprintf("[boot] initialising USB full class drivers (string, hub, isoc)...\n");
    usb_string_self_test();
    usb_hub_self_test();
    /* C5: the isoc self-test is an AGGREGATE now -- it reports what the
     * streaming proof completed -- so it must run after the producer.  The
     * audio driver's streaming receipt is issued further down, so the call
     * moved there; see the [usb] audio block below. */

    kprintf("[boot] initialising USB Mass Storage (BBB + SCSI)...\n");
    msc_init();
    msc_self_test();

    kprintf("[boot] initialising USB CDC ACM (serial/modem)...\n");
    cdc_acm_init();
    cdc_acm_self_test();

    kprintf("[boot] initialising USB Audio (UAC1/UAC2 isoc)...\n");
    usb_audio_init();
    usb_audio_self_test();
    /* C5: prove that isochronous frames actually move, then let the isoc
     * self-test aggregate what was counted. */
    {
        extern uint32_t usb_audio_stream_selftest(void);
        extern void usb_isoc_note_stream(uint32_t);
        usb_isoc_note_stream(usb_audio_stream_selftest());
        usb_isoc_self_test();
    }

    kprintf("[boot] initialising USB Printer (7/1/x bulk)...\n");
    usb_printer_init();
    usb_printer_self_test();

    /* Bluetooth. */
    kprintf("[boot] initialising Bluetooth HCI (now over full USB CDC/HID)...\n");
    bt_init();
    bt_self_test();

    /* Wi-Fi. */
    kprintf("[boot] initialising Wi-Fi (802.11) subsystem...\n");
    wifi_init();
    wifi_self_test();

    /* ---- Phase 14+: GUI + Mouse + Window Manager ---- */
    kprintf("[boot] initialising graphics + keyboard + mouse (PS/2 + USB HID full)...\n");

    /* Stop drawing while the graphics backend is being initialised. */
    boot_splash_pause();

    gfx_init();
    if (virtio_gpu_init() == 0) {
        const virtio_gpu_info_t *vg = virtio_gpu_get_info();
        kprintf("[boot] virtio-gpu acceleration ready: virgl=%d size=%ux%u\n",
                vg->virgl_enabled, vg->width, vg->height);
    }
    keyboard_init();
    mouse_init();
    usb_hid_init();
    usb_hid_self_test();
    usb_hotplug_start();
    boot_splash_resume();

    /*
     * The graphical boot splash owns the framebuffer.
     * Legacy framebuffer and 3D demos are intentionally skipped here:
     * they would overwrite the animation and cause visible flickering.
     */
    boot_splash_stop();
    boot_splash_draw_background();

    kprintf("[gfx] framebuffer ready; handing display to GUI\n");

    /* New full GUI: init subsystem, run self-test, then kick off compositor
     * thread that pumps mouse/keyboard events into windows and re-renders
     * the screen at ~30 Hz. */
    kprintf("[boot] initialising GUI subsystem...\n");
    gui_init();
    gui_self_test();
    extern void gui_compositor_thread(void *arg);
    kthread_create(gui_compositor_thread, NULL, "gui-compositor");

    /* The software 3D renderer, exercised.
     *
     * drivers/framebuffer/render3d.c shipped r3d_demo() and NOTHING called it,
     * so test_3d_render's two assertions ("[[3d]] rendering 3D demo" and
     * "[[3d]] demo complete") could never pass -- they were asserting on a
     * demo no boot ever ran.  The old comment here said the 3D demo was
     * "intentionally skipped" to avoid flicker over the boot splash; that is
     * true of the splash phase, which has already ended by this point
     * (boot_splash_stop() ran above and the GUI owns the framebuffer).
     *
     * It runs AFTER gui_self_test() so the composition receipt is unaffected,
     * and for a handful of frames so boot time does not move: this is a
     * "the renderer executes on the target" gate, not a screensaver. */
    {
        extern void r3d_demo(int frames);
        extern void gui_render_now(void);
        r3d_demo(3);
        /* The demo draws straight to the framebuffer, so it OWNS the screen
         * while it runs.  Give it back: gui_lane_smoke captures a screendump
         * right after boot and asserts the bottom 28-pixel band is the
         * compositor's taskbar, and a stray 3D frame there reads as "no
         * taskbar band — compositor chrome missing" (the failure this very
         * change produced the first time it was tried: the band analysed as
         * pure (0,16,16) with the demo's (206,0,0) cube in the reference
         * strip).  Repainting the desktop costs one composition and keeps
         * every framebuffer gate looking at the GUI. */
        gui_render_now();
    }

    /* Phase 15: per-process address spaces — self-test. */
    kprintf("[boot] testing per-process address spaces...\n");
    process_self_test();

    /* RESIDUE3 C2: the two accounting receipts the phase owes.  The heap's
     * large-page census prints what ORDER the kernel allocations actually
     * use (and the 1 GiB refusal as a number), and the address_space object
     * counters print the live/refcount census so "every zombie was reaped"
     * is a boot line rather than a reading of the code. */
    kheap_largepage_report();
    kprintf("[aspace] live %llu, shared %llu, last-puts %llu, double-puts %llu, "
            "untracked %llu; zombies queued %llu, reaped %llu\n",
            (unsigned long long)aspace_live_spaces(),
            (unsigned long long)aspace_shared_spaces(),
            (unsigned long long)aspace_last_puts(),
            (unsigned long long)aspace_double_puts(),
            (unsigned long long)aspace_untracked_puts(),
            (unsigned long long)thread_zombies_queued_total(),
            (unsigned long long)thread_zombies_reaped_total());

    /* RESIDUE3 C2: arm the ABI probe.  The IRQ half fires on the next timer
     * tick, the syscall half on the shell's first system call; both print a
     * PASS line that test_stack_alignment.sh pins. */
    abi_probe_arm();

    kprintf("[boot] starting init shell (Ring 3)...\n");
    user_mode_self_test();

    /* OPT_PLAN.md O0: the boot-latency stamp.  One counter, one greppable
     * line — test_perf_smoke.sh and the §6 table in the plan read this, so
     * the format is an interface. */
    {
        uint64_t boot_ticks = timer_get_ticks();
        uint32_t hz = timer_get_frequency();
        if (hz == 0) hz = 100;
        perfstat_set(PERF_BOOT_TICKS_TO_SHELL, boot_ticks);
        kprintf("[perf] boot-to-shell: %llu ticks (~%llu ms @ %u Hz)\n",
                (unsigned long long)boot_ticks,
                (unsigned long long)(boot_ticks * 1000ULL / hz),
                (unsigned)hz);
    }

    /* The shell is now running interactively. kmain yields forever, giving
     * the shell scheduling slots. When the shell exits, kmain + idle remain. */
    kprintf("\n[kernel] shell active; kmain idling.\n");
    /* O7: the old yield-forever loop kept kmain permanently runnable —
     * a whole CPU's worth of scheduler churn to flush a log buffer.
     * A blocking 100 ms sleep flushes klog at 10 Hz and gives the CPU
     * to the idle loop the other 99% of the time (measured: idle busy%
     * fell from ~36 to single digits with the O7 set). */
    for (;;) {
        /* RESIDUE2 T5: the idle RX drain.  Nobody else owns the NIC
         * between syscalls, so unsolicited frames land here: answered
         * (ARP/NDP) or consumed and discarded — never left to clog the
         * 64-slot software queue until it overflows and floods the log.
         * Runs in process context with IRQs on (the passive handlers
         * may transmit), and yields to a blocking consumer the instant
         * one appears (the driver's atomic waiter check). */
        netdev_passive_drain();
        klog_flush();
        timer_sleep_ms(100);
    }
}
