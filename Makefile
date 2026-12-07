# =============================================================================
# AuraLite OS — Top-level Makefile
# Toolchain: Clang (--target=x86_64-elf) + LLD + NASM, booted by the custom
# BIOS/UEFI loader chain (BL2..BL7) shipped in this repository.
# =============================================================================

ARCH        := x86_64
TARGET      := $(ARCH)-elf
CC          := clang
LD          := ld.lld
AS          := nasm
AR          := ar
HOST_CC     := cc

BUILD_DIR   := build

# mformat/mcopy are needed by mkisoimage_bios.sh / mkisoimage_dual.sh
# to build the FAT32 partition; lld-link is needed by `make efi` to
# link BOOTX64.EFI as PE32+.
### RUST: add rustc to required tools
REQUIRED_TOOLS := $(CC) $(LD) $(AS) $(HOST_CC) python3 tar \
                  mformat mcopy lld-link llvm-rc rustc
KERNEL_ELF  := $(BUILD_DIR)/kernel.elf
ISO_IMAGE   := $(BUILD_DIR)/auralite.iso

RUSTC := rustc

# MSYS2 rustc may print Windows paths (e.g. C:\Users\...); GNU make needs
# POSIX paths for wildcard/prerequisite handling.  Paths containing spaces
# remain unsupported by this Makefile; place RUSTUP_HOME and the tree in paths
# without spaces.
AURALITE_MSYS ?= $(if $(filter MSYS% MINGW% UCRT% CLANG%,$(shell uname -s)),1,0)
ifeq ($(AURALITE_MSYS),1)
rust_libdir = $(shell p="$$($(RUSTC) --print target-libdir --target=$(1))"; test -z "$$p" || cygpath -u "$$p")
else
rust_libdir = $(shell $(RUSTC) --print target-libdir --target=$(1))
endif

# -mcmodel=kernel: code lives in the top 2 GiB (negative addresses); required so
#   clang emits relocations valid for the higher-half link address.
# -mno-red-zone: the 128-byte red zone is unsafe under interrupts.
# -mno-sse/mmx: we never initialise the FPU/SSE unit in the kernel.
CFLAGS      := --target=$(TARGET) \
               -std=c11 -ffreestanding -fstack-protector-strong \
               -fno-pie -fno-pic -mcmodel=kernel -mno-red-zone \
               -mno-mmx -mno-sse -mno-sse2 \
               -fno-omit-frame-pointer \
               -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
               -O2 -g \
               -DARCH_X86_64 -I . -I $(BUILD_DIR) -I w32/include

# OPT_O8 (OPT_PLAN.md): every function/datum gets its own section so the
# linker can collect what nothing reaches.  The roots are ENTRY(_start)
# plus every relocation from the NASM objects (ISR stubs -> C dispatch,
# syscall entry -> syscall_dispatch, ...); the audit of what needs
# KEEP() lives in kernel.ld and lib/libc/user.ld.
CFLAGS      += -ffunction-sections -fdata-sections

# OPT_O8: opt-in ThinLTO lane -- `make LTO=1`.  Off by default: it must
# earn default status by a full green suite lane first (recorded in the
# plan; do not flip this without one).
ifeq ($(LTO),1)
CFLAGS      += -flto=thin
endif

# FIX_R8 (FIXES_PLAN.md): compile-time keyboard layout selection.  This only
# picks the layout that is active at boot; the `kbd` shell command switches
# at runtime (syscall SYS_KBD_LAYOUT) regardless of this setting.
# Usage:  make KEYMAP=de
KEYMAP ?= us
ifeq ($(KEYMAP),de)
CFLAGS      += -DKEYBOARD_DEFAULT_LAYOUT=keymap_de
endif

# OTA_PLAN O2: overridable version identity.  The same define reaches the
# kernel (kernel.c's boot receipt) and userspace (init's banner, `uname`),
# so one build knob moves every version print together.  Usage:
#   make iso AURALITE_VERSION=0.0.2-ota
AURALITE_VERSION ?= 0.0.1
VERSION_DEFINE    := -DAURALITE_VERSION='"$(AURALITE_VERSION)"'
CFLAGS           += $(VERSION_DEFINE)

# OPT_O2 (OPT_PLAN.md): build-default boot self-test intensity.  This is
# what real hardware (no fw_cfg) gets; a QEMU boot can override it at run
# time with -fw_cfg name=opt/auralite.selftest,string=full|fast|off, which
# is how the integration lib pins CI boots to `full`.
# Usage:  make SELFTEST=full
SELFTEST ?= fast
ifeq ($(SELFTEST),full)
CFLAGS      += -DSELFTEST_DEFAULT_FULL
endif
ifeq ($(SELFTEST),off)
CFLAGS      += -DSELFTEST_DEFAULT_OFF
endif

# FSFULL_F1 (FSFULL_PLAN.md): build-default auto-format gate for the
# experimental filesystems (ext4/f2fs/btrfs).  Default is 0 = REFUSE:
# a foreign or unreadable superblock is never formatted or written to.
# A QEMU boot can override it at run time with
# -fw_cfg name=opt/auralite.fsformat,string=1, which is how the
# integration cases drive the format lane.
# Usage:  make iso FS_MOUNT_FORMAT=1
FS_MOUNT_FORMAT ?= 0
ifeq ($(FS_MOUNT_FORMAT),1)
CFLAGS      += -DFS_MOUNT_FORMAT_DEFAULT=1
endif

ASFLAGS     := -f elf64 -I $(BUILD_DIR)/

# The linker script fixes the higher-half address; no --image-base needed.
LDFLAGS     := -m elf_x86_64 -nostdlib -static -T kernel.ld -z max-page-size=4096 --gc-sections

# A1 (ARM64_PLAN): kernel/dt/ is excluded too -- the shared DTB walker
# belongs to the DTB-consuming kernels (riscv64, aarch64), which list
# it explicitly in their KERNEL*_SHARED variables.  x86 has no DTB and
# no dt_phys_to_virt definition; the A0 lesson (this find IS the
# shared build logic) caught its second victim here, at link time.
# A7 [AMEND-1]: kernel/drivers/ excluded the same way, IN THE SAME
# PATCH that created it (the promoted virtio-mmio transport lives
# there; the MMIO-transport kernels list it in their SHARED
# variables, and x86 device access is PCI).  The trap predicted in
# the amendment instead of stepped on a third time.
KERNEL_SRCS := $(shell find kernel drivers -name '*.c' -not -path 'kernel/arch/i386/*' -not -path 'kernel/arch/riscv64/*' -not -path 'kernel/arch/aarch64/*' -not -path 'kernel/dt/*' -not -path 'kernel/drivers/*') w32/src/w32_pe.c
# WIN32_PLAN.md W32-3: the kernel PE loader calls the same parser the host
# unit test and fuzz corpus exercise (D2 -- one implementation, tested once).
# w32/src/ is freestanding C with no libc dependency, so it compiles with the
# kernel CFLAGS unchanged.
# I386_PLAN I1: kernel/arch/i386/ is excluded from the x86_64 kernel -- it
# builds through the separate kernel32 target with the i686 toolchain flags.
KERNEL_ASMS := $(shell find kernel drivers -name '*.asm' -not -path 'kernel/arch/i386/*' -not -path 'kernel/arch/riscv64/*' -not -path 'kernel/arch/aarch64/*' -not -path 'kernel/drivers/*')
# NOTE: a .c and .asm file MUST NOT share a base name (e.g. foo.c + foo.asm),
# because both compile to the same object path build/.../foo.o, which would
# collide and double-link. Keep assembly stubs named distinctly (e.g.
# foo_stubs.asm). ISR stubs live in isr_stubs.asm for this reason.

### RUST: x86-64 core libraries
RUST_TARGET_LIBDIR := $(call rust_libdir,x86_64-unknown-none)

RUST_CORE_RLIB := $(firstword $(wildcard $(RUST_TARGET_LIBDIR)/libcore-*.rlib))
RUST_COMPILER_BUILTINS_RLIB := $(firstword $(wildcard $(RUST_TARGET_LIBDIR)/libcompiler_builtins-*.rlib))

# =============================================================================
# Aura GUI Rust migration (GUIRust)
# =============================================================================
GUI_DIR          := kernel/gui
GUI_LIB          := $(GUI_DIR)/lib.rs
GUI_RUST_OBJ     := $(BUILD_DIR)/gui_core.o
GUI_ATLAS        := $(GUI_DIR)/sdf/atlas.bin
GUI_RUST_SOURCES := $(shell find $(GUI_DIR) -type f -name '*.rs')

GUI_RUSTFLAGS = $(RUSTFLAGS) -C panic=abort

KERNEL_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(KERNEL_SRCS)) \
               $(patsubst %.asm,$(BUILD_DIR)/%.o,$(KERNEL_ASMS)) \
               $(GUI_RUST_OBJ) \
               $(RUST_CORE_RLIB) \
               $(RUST_COMPILER_BUILTINS_RLIB)

.PHONY: all kernel user iso usb vbox vmware vm-configs run run-usb-msc clean \
        deps-check test-unit test-integration test-integration-fast test \
        libs sdk sdk-check w32-sdk w32-sdk-check

all: iso

# SELFHOST_PLAN.md D5: the in-guest tools/selfhost/Selfhost.mk must name
# exactly this set.  check_selfhost_claims.py compares the two lists so
# the host Makefile and the guest build description cannot drift.
SELFHOST_TARGETS := kernel initrd iso user


# Fail early with actionable messages instead of a later "command not found".
deps-check:
	@missing=0; \
	for tool in $(REQUIRED_TOOLS); do \
		if ! command -v $$tool >/dev/null 2>&1; then \
			echo "[deps] missing required tool: $$tool"; \
			missing=1; \
		fi; \
	done; \
	if [ $$missing -ne 0 ]; then \
		echo "[deps] Debian/Ubuntu: sudo apt install clang lld nasm qemu-system-x86 mtools ovmf make gcc python3"; \
		echo "[deps] Also install Rust via: curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh"; \
		echo "[deps] Then: rustup target add $(RUST_TARGET)"; \
		exit 127; \
	fi
	@if ! $(RUSTC) --target=$(RUST_TARGET) --print target-libdir >/dev/null 2>&1; then \
		echo "[deps] missing Rust target: $(RUST_TARGET)"; \
		echo "[deps] install it with: rustup target add $(RUST_TARGET)"; \
		exit 127; \
	fi
	@# The rustc ceiling (docs/build_and_run.md, "The rustc ceiling").  From
	@# rustc 1.99 the `x86_softfloat_sse` lint is a hard error
	@# (rust-lang/rust#117938): kernel/gui/drawing.rs enables SSE2 with
	@# `#[target_feature(enable = "sse2")]` on the soft-float
	@# x86_64-unknown-none target, so `make iso` dies at build/gui_core.o.
	@# Suppressing the lint is not a workaround -- the LLVM backend then
	@# aborts on the same functions ("Do not know how to split the result of
	@# this operator!").  Refusing HERE names the cause at minute zero
	@# instead of letting the compiler say it in the middle of a build.
	@# This is a WARNING, not an error: 1.99+ may well build some other
	@# part of the tree, and a future drawing.rs fix legitimately lifts the
	@# ceiling -- but today it fails, so say so loudly.
	@rv=$$($(RUSTC) --version 2>/dev/null | sed -n 's/^rustc 1\.\([0-9]*\)\..*/\1/p'); \
	if [ -n "$$rv" ] && [ "$$rv" -ge 99 ]; then \
		echo "[deps] WARNING: rustc 1.$$rv is past the measured ceiling 1.98.0"; \
		echo "[deps]   kernel/gui/drawing.rs needs #[target_feature(enable = \"sse2\")] and"; \
		echo "[deps]   rustc >= 1.99 rejects it on x86_64-unknown-none (hard error since"; \
		echo "[deps]   rust-lang/rust#117938; -A x86_softfloat_sse reaches an LLVM abort)."; \
		echo "[deps]   build/gui_core.o -- and therefore make iso -- is expected to fail."; \
		echo "[deps]   Fix: rustup toolchain install 1.98.0 --profile minimal && rustup default 1.98.0"; \
		echo "[deps]   (then re-add the three bare-metal targets), or land the cfg-gate fix"; \
		echo "[deps]   recorded in TODO.md under Infrastructure and docs."; \
	fi
	@# RISCV_PLAN V0: qemu-system-riscv64 is OPTIONAL, the mingw pattern --
	@# absent means the rv64 smoke test skips loudly, not that the build
	@# fails.  clang/lld already cross-compile to riscv64, so building
	@# kernelrv needs no new tools at all; only *running* it does.
	@if ! command -v qemu-system-riscv64 >/dev/null 2>&1; then \
		echo "[deps] optional tool absent: qemu-system-riscv64 (rv64 boot tests will skip)"; \
		echo "[deps] Debian: sudo apt install qemu-system-misc; Ubuntu 26.04+: sudo apt install qemu-system-riscv"; \
	fi
	@# ARM64_PLAN A0: qemu-system-aarch64 is OPTIONAL, the same pattern --
	@# clang/lld already cross-compile to aarch64, so building kernela64
	@# needs no new tools at all; only *running* it does.
	@if ! command -v qemu-system-aarch64 >/dev/null 2>&1; then \
		echo "[deps] optional tool absent: qemu-system-aarch64 (a64 boot tests will skip)"; \
		echo "[deps] Debian/Ubuntu: sudo apt install qemu-system-arm"; \
	fi

kernel: $(KERNEL_ELF)

# =============================================================================
# I386_PLAN I2: the i386 kernel (KERNEL32.ELF).
#
# Same clang/lld toolchain, one width down (--target=i686-elf, nasm -f
# elf32, ld.lld -m elf_i386) -- deps-check does not grow.  I1 booted a
# ~60-line stub through this target; I2 replaced the stub with the real
# bring-up kernel (GDT/TSS, 256-gate IDT, PIC, PIT, named exception
# diagnostics), built from everything under kernel/arch/i386/.
#
# -malign-double: the i386 System V psABI aligns uint64_t to 4 bytes, the
# AMD64 one to 8.  boot_info_t is written by 16-bit assembly against
# offsets generated from the 64-bit layout (build/boot_offsets.inc), so a
# plain -m32 compile silently reads mmap[] 8 bytes early -- measured: the
# I1 stub printed "mmap entries: 0" until this flag landed.  With
# -malign-double both ABIs agree on every offset in the struct, and the
# boot log asserts that at runtime via the magic + mmap_count checks.
# =============================================================================
KERNEL32_ELF  := $(BUILD_DIR)/kernel32.elf
KERNEL32_DIR  := kernel/arch/i386
# I8: the first SHARED sources compiled into the 32-bit kernel -- the
# proof of the I6 thesis.  drivers/pci/pci.c includes arch.h (migrated
# in the I6 batch) and compiles for both widths unchanged; every file
# added to this list is portable code that now has i386 as a second
# consumer.  Growth rule: a file lands here only when something on
# this side actually calls it.
KERNEL32_SHARED := drivers/pci/pci.c kernel/net/miniproto.c \
                   kernel/lib/kprintf.c kernel/lib/spinlock.c kernel/fs/blkdev.c kernel/fs/vfsmount.c kernel/net/tcp.c kernel/net/netl3.c kernel/net/netdev.c kernel/fs/ext2.c kernel/fs/fscheck.c kernel/fs/buffer_cache.c kernel/lib/string.c kernel/fs/tmpfs.c kernel/fs/devfs.c kernel/lib/selftest.c kernel/lib/perfstat.c kernel/lib/fbgeom.c kernel/boot_info.c drivers/framebuffer/fb.c drivers/framebuffer/psf.c drivers/framebuffer/graphics.c
KERNEL32_SRCS := $(shell find $(KERNEL32_DIR) -name '*.c') $(KERNEL32_SHARED)
KERNEL32_ASMS := $(shell find $(KERNEL32_DIR) -name '*.asm')
KERNEL32_OBJS := $(patsubst %.c,$(BUILD_DIR)/k32/%.o,$(KERNEL32_SRCS)) \
                 $(patsubst %.asm,$(BUILD_DIR)/k32/%.o,$(KERNEL32_ASMS))
# -Werror + truncation warnings promoted (I6 gate): the i386 build is
# where a 64-bit value silently narrowing IS the bug class the width
# sweep exists for, so here it is fatal.  -Wshorten-64-to-32 is the
# clang spelling; -Wconversion is deliberately NOT enabled (it flags
# benign integer promotions and would bury the signal).
CFLAGS32      := --target=i686-elf \
                 -std=c11 -ffreestanding -fno-stack-protector \
                 -fno-pie -fno-pic -mno-mmx -mno-sse -mno-sse2 \
                 -malign-double \
                 -fno-omit-frame-pointer \
                 -Wall -Wextra -Wno-unused-parameter \
                 -Wno-unused-function \
                 -Werror -Wshorten-64-to-32 \
                 -O2 -g -I .

# Depend on every i386 header: the tree is small enough that a full
# rebuild on any header edit is cheaper than the stale-object hunt it
# prevents (measured: a KHEAP32_BASE move in paging32.h left kheap32.o
# compiled against the old constant and the heap failed to commit).
KERNEL32_HDRS := $(shell find $(KERNEL32_DIR) -name '*.h') boot/shared/boot_info.h

$(BUILD_DIR)/k32/%.o: %.c $(KERNEL32_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS32) -c $< -o $@

$(BUILD_DIR)/k32/%.o: %.asm
	@mkdir -p $(dir $@)
	$(AS) -f elf32 -o $@ $<

$(KERNEL32_ELF): $(KERNEL32_OBJS) $(KERNEL32_DIR)/kernel32.ld
	$(LD) -m elf_i386 -nostdlib -static -T $(KERNEL32_DIR)/kernel32.ld \
	    $(KERNEL32_OBJS) -o $@
	@echo "  [kernel32] $@ ($$(du -h $@ | cut -f1))"

.PHONY: kernel32
kernel32: $(KERNEL32_ELF)

# =============================================================================
# RISCV_PLAN V0: the rv64 kernel (kernelrv.elf).
#
# Same clang/lld toolchain, third target (--target=riscv64 -march=rv64gc,
# ld.lld -m elf64lriscv) -- REQUIRED_TOOLS does not grow.  Assembly is
# .S through clang's integrated GNU as: there is no NASM on this arch.
#
# -mcmodel=medany: the code must be linkable anywhere in the low 2 GiB
#   span around PC (the medlow model caps at +-2 GiB of address zero,
#   which 0x80200000 violates).
# -mno-relax: linker relaxation rewrites call sequences against gp; the
#   kernel never sets __global_pointer$ (see kernelrv.ld), so relaxation
#   must be off or the linker would emit gp-relative accesses to a
#   register containing garbage.
# -mabi=lp64d: rv64gc's D extension is real; the FPU context story is
#   costed into V4 (plan risk: the M1 lesson).
# =============================================================================
KERNELRV_ELF  := $(BUILD_DIR)/kernelrv.elf
KERNELRV_DIR  := kernel/arch/riscv64
# V7: kernel/net/miniproto.c is the SHARED bring-up protocol file --
# the second consumer (net32.c is the first); the whole point of the
# lift is that both NICs prove the same packets.
# A1 (ARM64_PLAN): kernel/dt/fdt.c is the SHARED DTB walker, promoted
# out of kernel/arch/riscv64/ -- both DTB-consuming kernels compile
# this one file, and the claim checkers assert it (a promotion that
# forked would be worse than no promotion).
# H0 (HW_PLAN): kernel/lib/string.c adopted -- the OPT §7 residue line
# ("8-byte loops ready for shared-tree adoption") paid; membench_rv
# measures exactly these linked bodies, and H1 makes them word-wide.
KERNELRV_SHARED := kernel/net/miniproto.c kernel/dt/fdt.c kernel/drivers/virtio_mmio.c kernel/lib/string.c \
                   kernel/lib/kprintf.c kernel/lib/spinlock.c kernel/fs/blkdev.c kernel/fs/vfsmount.c kernel/fs/ext2.c kernel/fs/fscheck.c kernel/fs/buffer_cache.c kernel/fs/tmpfs.c kernel/fs/devfs.c \
                   kernel/drivers/pci_ecam.c kernel/drivers/virtio_pci.c
KERNELRV_SRCS := $(shell find $(KERNELRV_DIR) -name '*.c' 2>/dev/null) $(KERNELRV_SHARED)
KERNELRV_ASMS := $(shell find $(KERNELRV_DIR) -name '*.S' 2>/dev/null)
KERNELRV_OBJS := $(patsubst %.c,$(BUILD_DIR)/krv/%.o,$(KERNELRV_SRCS)) \
                 $(patsubst %.S,$(BUILD_DIR)/krv/%.o,$(KERNELRV_ASMS))
KERNELRV_HDRS := $(shell find $(KERNELRV_DIR) -name '*.h' 2>/dev/null) boot/shared/boot_info.h kernel/dt/fdt.h kernel/drivers/virtio_mmio.h drivers/virtio/virtio_common.h kernel/net/miniproto.h kernel/lib/string.h \
                 kernel/lib/kprintf.h kernel/lib/spinlock.h kernel/fs/blkdev.h kernel/fs/ext2.h kernel/fs/vfs.h kernel/fs/tmpfs.h kernel/fs/devfs.h \
                 kernel/drivers/pci_ecam.h kernel/drivers/virtio_pci.h
CFLAGSRV      := --target=riscv64 -march=rv64gc -mabi=lp64d \
                 -mcmodel=medany -mno-relax \
                 -std=c11 -ffreestanding -fno-stack-protector \
                 -fno-pie -fno-pic \
                 -Wall -Wextra -Wno-unused-parameter \
                 -Werror \
                 -O2 -g -I .

$(BUILD_DIR)/krv/%.o: %.c $(KERNELRV_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSRV) -c $< -o $@

$(BUILD_DIR)/krv/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSRV) -c $< -o $@

$(KERNELRV_ELF): $(KERNELRV_OBJS) $(KERNELRV_DIR)/kernelrv.ld
	$(LD) -m elf64lriscv -nostdlib -static -T $(KERNELRV_DIR)/kernelrv.ld \
	    $(KERNELRV_OBJS) -o $@
	@echo "  [kernelrv] $@ ($$(du -h $@ | cut -f1))"

.PHONY: kernelrv
kernelrv: $(KERNELRV_ELF)

# Convenience: boot the rv64 kernel under QEMU (serial on stdio).
.PHONY: run-rv
run-rv: kernelrv
	qemu-system-riscv64 -machine virt -m 256M \
	    -display none -serial stdio -no-reboot \
	    -kernel $(KERNELRV_ELF) \
	    $(if $(wildcard $(BUILD_DIR)/initrd.tar),-initrd $(BUILD_DIR)/initrd.tar)

# =============================================================================
# ARM64_PLAN A0: the aarch64 kernel (kernela64.elf).
#
# Same clang/lld toolchain, fourth target (--target=aarch64-unknown-
# none-elf, ld.lld -m aarch64linux) -- REQUIRED_TOOLS does not grow.
# Assembly is .S through clang's integrated GNU as, like riscv64.
#
# -mstrict-align: LOAD-BEARING before the MMU (plan Fact 5.1).  With
#   SCTLR_EL1.M clear all memory is Device-nGnRnE and an unaligned
#   access faults -- with no vector table installed yet, that is a
#   silent hang, not a message.  A3 measures whether the flag can be
#   dropped once paging is on; until a measurement says so, it stays.
# -mgeneral-regs-only: no FP/SIMD registers in kernel code -- the
#   compiler must not spill through q-registers the context switch
#   does not save yet.  A4 owns the FPU story (the M1 lesson, costed).
# =============================================================================
KERNELA64_ELF  := $(BUILD_DIR)/kernela64.elf
KERNELA64_DIR  := kernel/arch/aarch64
# A1: the shared DTB walker -- the same object list entry the rv64
# kernel carries; both consumers, one file (the promotion's whole point).
# A5a [AMEND-2]: the OPT O1 portable string bodies (compiled under
# #ifndef ARCH_X86_64) join the aarch64 kernel -- the fdt.c promotion
# shape: shared source, single object, claim-checked.  Without it the
# first clang-lowered memcpy CALL is a link error in ambush.
# A7: the promoted virtio-mmio transport and the shared miniproto
# join -- the fourth tenant's blk/net drivers ride the SAME transport
# object the rv64 pair switched to in this patch, and the THIRD
# miniproto consumer proves the same packets.
KERNELA64_SHARED := kernel/dt/fdt.c kernel/lib/string.c kernel/net/miniproto.c kernel/drivers/virtio_mmio.c \
                    kernel/lib/kprintf.c kernel/lib/spinlock.c kernel/fs/blkdev.c kernel/fs/vfsmount.c kernel/fs/ext2.c kernel/fs/fscheck.c kernel/fs/buffer_cache.c kernel/fs/tmpfs.c kernel/fs/devfs.c \
                    kernel/drivers/pci_ecam.c kernel/drivers/virtio_pci.c kernel/lib/selftest.c
KERNELA64_SRCS := $(shell find $(KERNELA64_DIR) -name '*.c' 2>/dev/null) $(KERNELA64_SHARED)
KERNELA64_ASMS := $(shell find $(KERNELA64_DIR) -name '*.S' 2>/dev/null)
KERNELA64_OBJS := $(patsubst %.c,$(BUILD_DIR)/ka64/%.o,$(KERNELA64_SRCS)) \
                  $(patsubst %.S,$(BUILD_DIR)/ka64/%.o,$(KERNELA64_ASMS))
KERNELA64_HDRS := $(shell find $(KERNELA64_DIR) -name '*.h' 2>/dev/null) boot/shared/boot_info.h kernel/dt/fdt.h kernel/lib/string.h kernel/drivers/virtio_mmio.h drivers/virtio/virtio_common.h kernel/net/miniproto.h drivers/uart/uart_ring.h \
                  kernel/lib/kprintf.h kernel/lib/spinlock.h kernel/fs/blkdev.h kernel/fs/ext2.h kernel/fs/vfs.h kernel/fs/tmpfs.h kernel/fs/devfs.h \
                  kernel/drivers/pci_ecam.h kernel/drivers/virtio_pci.h
CFLAGSA64      := --target=aarch64-unknown-none-elf \
                  -mstrict-align -mgeneral-regs-only \
                  -std=c11 -ffreestanding -fno-stack-protector \
                  -fno-pie -fno-pic \
                  -Wall -Wextra -Wno-unused-parameter \
                  -Werror \
                  -O2 -g -I .

$(BUILD_DIR)/ka64/%.o: %.c $(KERNELA64_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSA64) -c $< -o $@

$(BUILD_DIR)/ka64/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSA64) -c $< -o $@

$(KERNELA64_ELF): $(KERNELA64_OBJS) $(KERNELA64_DIR)/kernela64.ld
	$(LD) -m aarch64linux -nostdlib -static -T $(KERNELA64_DIR)/kernela64.ld \
	    $(KERNELA64_OBJS) -o $@
	@echo "  [kernela64] $@ ($$(du -h $@ | cut -f1))"

.PHONY: kernela64
kernela64: $(KERNELA64_ELF)

# Convenience: boot the aarch64 kernel under QEMU (serial on stdio).
.PHONY: run-a64
run-a64: kernela64
	qemu-system-aarch64 -machine virt -cpu cortex-a72 -m 256M \
	    -display none -serial stdio -no-reboot \
	    -kernel $(KERNELA64_ELF) \
	    $(if $(wildcard $(BUILD_DIR)/initrd.tar),-initrd $(BUILD_DIR)/initrd.tar)

# A5a: the raw-Image packaging -- llvm-objcopy -O binary of the ELF IS
# the Image (the header lives in boot.S, text_offset places it at the
# ELF link address, so one binary layout serves both boot paths).  This
# is the boot path that makes -initrd real on this board: A1 measured
# that QEMU's ELF loader never loads it.
KERNELA64_IMG := $(BUILD_DIR)/kernela64.img
$(KERNELA64_IMG): $(KERNELA64_ELF)
	@if ! command -v llvm-objcopy >/dev/null 2>&1; then \
		echo "[kernela64-img] SKIP: llvm-objcopy not found (apt install llvm)"; \
		exit 127; \
	fi
	llvm-objcopy -O binary $(KERNELA64_ELF) $@
	@echo "  [kernela64-img] $@ ($$(du -h $@ | cut -f1))"

.PHONY: kernela64-img run-a64-img
kernela64-img: $(KERNELA64_IMG)

run-a64-img: kernela64-img $(BUILD_DIR)/initrd.tar
	qemu-system-aarch64 -machine virt -cpu cortex-a72 -m 256M \
	    -display none -serial stdio -no-reboot \
	    -kernel $(KERNELA64_IMG) \
	    -initrd $(BUILD_DIR)/initrd.tar

SMALLSH_SRC     := userspace/system/smallsh/smallsh.c
SMALLSH_DEFS32  := -DAURA_LIBC='"lib/libc32/libc32.h"' \
                   -DAURA_PUTS=puts32 \
                   -DAURA_UNAME='"AuraLite OS i386 (protected mode, higher half, I386_PLAN I7)"' \
                   -DAURA_RUN_EXAMPLE='"bin32/init32"'
SMALLSH_DEFSRV  := -DAURA_LIBC='"lib/libcrv/libcrv.h"' \
                   -DAURA_PUTS=puts_rv \
                   -DAURA_UNAME='"AuraLite OS riscv64 (Sv39 higher half, RISCV_PLAN V5)"' \
                   -DAURA_RUN_EXAMPLE='"binrv/init"'
SMALLSH_DEFSA64 := -DAURA_LIBC='"lib/libca64/libca64.h"' \
                   -DAURA_PUTS=puts_a64 \
                   -DAURA_UNAME='"AuraLite OS aarch64 (TTBR1 higher half, ARM64_PLAN A5)"' \
                   -DAURA_RUN_EXAMPLE='"bina64/init"'

# =============================================================================
# RISCV_PLAN V5: the rv64 userspace (initrv + smallsh over libcrv).
#
# The I5 pattern at the third width: crt0 + ecall wrapper + a static
# ELF at 0x08048000 (user_rv.ld), the shell at 0x30000000 (shellrv.ld,
# the same parent/child address treaty as shell32.ld).  smallsh is the
# PROMOTED shell32.c -- one source, two arches, seam = AURA_LIBC.
# =============================================================================
USERRV_BUILD := $(BUILD_DIR)/userrv
INITRV_ELF   := $(USERRV_BUILD)/init
SHELLRV_ELF  := $(USERRV_BUILD)/smallsh

CFLAGSRV_USER := --target=riscv64 -march=rv64gc -mabi=lp64d \
                 -mcmodel=medany -mno-relax \
                 -std=c11 -ffreestanding -fno-stack-protector \
                 -fno-pie -fno-pic \
                 -Wall -Wextra -Wno-unused-parameter \
                 -Werror \
                 -O2 -g -I .

$(USERRV_BUILD)/crt0_rv.o: lib/libcrv/crt0_rv.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSRV_USER) -c $< -o $@

$(USERRV_BUILD)/syscall_rv.o: lib/libcrv/syscall_rv.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSRV_USER) -c $< -o $@

$(USERRV_BUILD)/initrv.o: userspace/system/initrv/initrv.c lib/libcrv/libcrv.h lib/libcmini/libcmini.h lib/abi/fsabi.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSRV_USER) -c $< -o $@

$(INITRV_ELF): $(USERRV_BUILD)/crt0_rv.o $(USERRV_BUILD)/initrv.o $(USERRV_BUILD)/syscall_rv.o lib/libcrv/user_rv.ld
	$(LD) -m elf64lriscv -nostdlib -static -T lib/libcrv/user_rv.ld \
	    $(USERRV_BUILD)/crt0_rv.o $(USERRV_BUILD)/initrv.o $(USERRV_BUILD)/syscall_rv.o -o $@
	@echo "  [userrv] $@"

$(USERRV_BUILD)/smallsh.o: $(SMALLSH_SRC) lib/libcrv/libcrv.h lib/libcmini/libcmini.h lib/abi/fsabi.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSRV_USER) $(SMALLSH_DEFSRV) -c $< -o $@

$(SHELLRV_ELF): $(USERRV_BUILD)/crt0_rv.o $(USERRV_BUILD)/smallsh.o $(USERRV_BUILD)/syscall_rv.o lib/libcrv/shellrv.ld
	$(LD) -m elf64lriscv -nostdlib -static -T lib/libcrv/shellrv.ld \
	    $(USERRV_BUILD)/crt0_rv.o $(USERRV_BUILD)/smallsh.o $(USERRV_BUILD)/syscall_rv.o -o $@
	@echo "  [userrv] $@"

.PHONY: userrv
FSIORV_ELF   := $(USERRV_BUILD)/fsio
$(USERRV_BUILD)/fsiorv.o: userspace/tests/fsio/fsio.c lib/libcrv/libcrv.h lib/libcmini/libcmini.h lib/abi/fsabi.h
	@mkdir -p $(USERRV_BUILD)
	$(CC) $(CFLAGSRV_USER) -DAURA_LIBC='"lib/libcrv/libcrv.h"' -c $< -o $@
$(FSIORV_ELF): $(USERRV_BUILD)/crt0_rv.o $(USERRV_BUILD)/fsiorv.o $(USERRV_BUILD)/syscall_rv.o lib/libcrv/user_rv.ld
	$(LD) -m elf64lriscv -nostdlib -static -T lib/libcrv/user_rv.ld \
	    $(USERRV_BUILD)/crt0_rv.o $(USERRV_BUILD)/fsiorv.o $(USERRV_BUILD)/syscall_rv.o -o $@


### RSBR (Rust System Bridge Runtime) — RV64 edition.
### Rust runtime and system API for AuraLite-OS.

RUST_TARGET_RV := riscv64gc-unknown-none-elf

RUSTFLAGSRV := --target=$(RUST_TARGET_RV) \
	-C relocation-model=static \
	-C opt-level=2 \
	-C debug-assertions=no

RSBRRV_DIR  := lib/rsbr
RSBRRV_LIB  := $(RSBRRV_DIR)/lib.rs
RSBRRV_RLIB := $(BUILD_DIR)/librsbr_rv.rlib

### RUST: RV64 core libraries
RUST_LIBDIR_RV := $(call rust_libdir,$(RUST_TARGET_RV))

RUST_CORE_RLIB_RV := $(firstword $(wildcard $(RUST_LIBDIR_RV)/libcore-*.rlib))
RUST_BUILTINS_RLIB_RV := $(firstword $(wildcard $(RUST_LIBDIR_RV)/libcompiler_builtins-*.rlib))

RUSTESRV_ELF := $(USERRV_BUILD)/rustes
RSBR_PARITY_RV_ELF := $(USERRV_BUILD)/rsbr_parity
RSBR_PARITY_SRC := userspace/tests/rsbr_parity/rsbr_parity.rs

$(RSBRRV_RLIB): $(shell find $(RSBRRV_DIR) -name '*.rs')
	@mkdir -p $(dir $@)
	$(RUSTC) $(RUSTFLAGSRV) \
		--edition=2021 \
		--crate-name rsbr \
		--crate-type rlib \
		-o $@ \
		$(RSBRRV_LIB)
	@echo "[rustc] $@"


### RSBR: compile the demo and parity test for RV64
$(USERRV_BUILD)/rustes.o: userspace/apps/rustes/rustes.rs
$(USERRV_BUILD)/rsbr_parity.o: $(RSBR_PARITY_SRC)
$(USERRV_BUILD)/rustes.o $(USERRV_BUILD)/rsbr_parity.o: $(RSBRRV_RLIB)
	@mkdir -p $(dir $@)
	$(RUSTC) $(RUSTFLAGSRV) \
		--edition=2021 \
		--crate-type lib \
		--emit obj \
		--extern rsbr=$(RSBRRV_RLIB) \
		-o $@ $(filter %.rs,$^)
	@echo "[rustc] $@"



$(RUSTESRV_ELF) $(RSBR_PARITY_RV_ELF): %: %.o $(RSBRRV_RLIB) lib/libcrv/user_rv.ld
	@mkdir -p $(dir $@)
	$(LD) -m elf64lriscv -nostdlib -static \
		-T lib/libcrv/user_rv.ld \
		$< \
		$(RSBRRV_RLIB) \
		$(RUST_CORE_RLIB_RV) \
		$(RUST_BUILTINS_RLIB_RV) \
		-o $@
	@echo "  [userrv] $@"


userrv: $(INITRV_ELF) $(SHELLRV_ELF) $(FSIORV_ELF) $(RUSTESRV_ELF) $(RSBR_PARITY_RV_ELF)

# =============================================================================
# ARM64_PLAN A5b: the aarch64 userland (inita64 + smallsh over libca64),
# FOURTH tenant under /bina64.  The V5 pattern at the fourth trap
# mechanism: crt0 + svc wrapper + static-inline libc + the SHARED shell
# source -- no forked shell, the AURA_LIBC seam is the whole per-arch
# surface.  [AMEND-7]: --gc-sections on the link lines from birth (the
# O8 measurement transfers; a fourth tenant has no legacy to protect).
# =============================================================================
USERA64_BUILD := $(BUILD_DIR)/usera64
INITA64_ELF   := $(USERA64_BUILD)/init
SHELLA64_ELF  := $(USERA64_BUILD)/smallsh

CFLAGSA64_USER := --target=aarch64-unknown-none-elf \
                  -std=c11 -ffreestanding -fno-stack-protector \
                  -fno-pie -fno-pic \
                  -Wall -Wextra -Wno-unused-parameter \
                  -Werror \
                  -O2 -g -I . \
                  -ffunction-sections -fdata-sections

$(USERA64_BUILD)/crt0_a64.o: lib/libca64/crt0_a64.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSA64_USER) -c $< -o $@

$(USERA64_BUILD)/syscall_a64.o: lib/libca64/syscall_a64.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSA64_USER) -c $< -o $@

$(USERA64_BUILD)/inita64.o: userspace/system/inita64/inita64.c lib/libca64/libca64.h lib/libcmini/libcmini.h lib/abi/fsabi.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSA64_USER) -c $< -o $@

$(INITA64_ELF): $(USERA64_BUILD)/crt0_a64.o $(USERA64_BUILD)/inita64.o $(USERA64_BUILD)/syscall_a64.o lib/libca64/user_a64.ld
	$(LD) -m aarch64linux -nostdlib -static --gc-sections -T lib/libca64/user_a64.ld \
	    $(USERA64_BUILD)/crt0_a64.o $(USERA64_BUILD)/inita64.o $(USERA64_BUILD)/syscall_a64.o -o $@
	@echo "  [usera64] $@"

$(USERA64_BUILD)/smallsh.o: $(SMALLSH_SRC) lib/libca64/libca64.h lib/libcmini/libcmini.h lib/abi/fsabi.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGSA64_USER) $(SMALLSH_DEFSA64) -c $< -o $@

$(SHELLA64_ELF): $(USERA64_BUILD)/crt0_a64.o $(USERA64_BUILD)/smallsh.o $(USERA64_BUILD)/syscall_a64.o lib/libca64/shella64.ld
	$(LD) -m aarch64linux -nostdlib -static --gc-sections -T lib/libca64/shella64.ld \
	    $(USERA64_BUILD)/crt0_a64.o $(USERA64_BUILD)/smallsh.o $(USERA64_BUILD)/syscall_a64.o -o $@
	@echo "  [usera64] $@"

.PHONY: usera64
FSIOA64_ELF  := $(USERA64_BUILD)/fsio
$(USERA64_BUILD)/fsioa64.o: userspace/tests/fsio/fsio.c lib/libca64/libca64.h lib/libcmini/libcmini.h lib/abi/fsabi.h
	@mkdir -p $(USERA64_BUILD)
	$(CC) $(CFLAGSA64_USER) -DAURA_LIBC='"lib/libca64/libca64.h"' -c $< -o $@
$(FSIOA64_ELF): $(USERA64_BUILD)/crt0_a64.o $(USERA64_BUILD)/fsioa64.o $(USERA64_BUILD)/syscall_a64.o lib/libca64/user_a64.ld
	$(LD) -m aarch64linux -nostdlib -static -T lib/libca64/user_a64.ld \
	    $(USERA64_BUILD)/crt0_a64.o $(USERA64_BUILD)/fsioa64.o $(USERA64_BUILD)/syscall_a64.o -o $@

### RUST (RESIDUE R8): AArch64 edition
RUST_TARGET_A64 := aarch64-unknown-none

RUSTFLAGSA64 := --target=$(RUST_TARGET_A64) \
	-C relocation-model=static \
	-C opt-level=2 \
	-C debug-assertions=no

RSBRA64_DIR  := lib/rsbr
RSBRA64_LIB  := $(RSBRA64_DIR)/lib.rs
RSBRA64_RLIB := $(BUILD_DIR)/librsbr_a64.rlib

RUST_LIBDIR_A64 := $(call rust_libdir,$(RUST_TARGET_A64))
RUST_CORE_RLIB_A64 := $(firstword $(wildcard $(RUST_LIBDIR_A64)/libcore-*.rlib))
RUST_BUILTINS_RLIB_A64 := $(firstword $(wildcard $(RUST_LIBDIR_A64)/libcompiler_builtins-*.rlib))

RUSTESA64_ELF := $(USERA64_BUILD)/rustes
RSBR_PARITY_A64_ELF := $(USERA64_BUILD)/rsbr_parity


### RSBR: build library for AArch64
$(RSBRA64_RLIB): $(shell find $(RSBRA64_DIR) -name '*.rs')
	@mkdir -p $(dir $@)
	$(RUSTC) $(RUSTFLAGSA64) \
		--edition=2021 \
		--crate-name rsbr \
		--crate-type rlib \
		-o $@ \
		$(RSBRA64_LIB)
	@echo "[rustc] $@"


### RSBR: compile the demo and parity test for AArch64
$(USERA64_BUILD)/rustes.o: userspace/apps/rustes/rustes.rs
$(USERA64_BUILD)/rsbr_parity.o: $(RSBR_PARITY_SRC)
$(USERA64_BUILD)/rustes.o $(USERA64_BUILD)/rsbr_parity.o: $(RSBRA64_RLIB)
	@mkdir -p $(dir $@)
	$(RUSTC) $(RUSTFLAGSA64) \
		--edition=2021 \
		--crate-type lib \
		--emit obj \
		--extern rsbr=$(RSBRA64_RLIB) \
		-o $@ $(filter %.rs,$^)
	@echo "[rustc] $@"


### RSBR: link the demo and parity test for AArch64
$(RUSTESA64_ELF) $(RSBR_PARITY_A64_ELF): %: %.o $(RSBRA64_RLIB) lib/libca64/user_a64.ld
	@mkdir -p $(dir $@)
	$(LD) -m aarch64linux -nostdlib -static \
		-T lib/libca64/user_a64.ld \
		$< \
		$(RSBRA64_RLIB) \
		$(RUST_CORE_RLIB_A64) \
		$(RUST_BUILTINS_RLIB_A64) \
		-o $@
	@echo "  [usera64] $@"

usera64: $(INITA64_ELF) $(SHELLA64_ELF) $(FSIOA64_ELF) $(RUSTESA64_ELF) $(RSBR_PARITY_A64_ELF)

# =============================================================================
# I386_PLAN I5: the 32-bit userspace (init32 + libc32).
#
# Linked at 0x08048000 (the classic i386 ET_EXEC base, inside the
# loader's [ELF32_USER_MIN, ELF32_USER_MAX) window) with -Ttext rather
# than a script: two segments, no ambition -- the full user linker
# script arrives with the real libc port (I6).  The binaries land in
# the SHARED initrd under /bin32, so one archive serves both kernels
# and each loader refuses the other's ELF class.
# =============================================================================
USER32_BUILD := $(BUILD_DIR)/user32
INIT32_ELF   := $(USER32_BUILD)/init32

$(USER32_BUILD)/crt0_32.o: lib/libc32/crt0_32.asm
	@mkdir -p $(dir $@)
	$(AS) -f elf32 -o $@ $<

$(USER32_BUILD)/syscall32.o: lib/libc32/syscall32.asm
	@mkdir -p $(dir $@)
	$(AS) -f elf32 -o $@ $<

$(USER32_BUILD)/init32.o: userspace/system/init32/init32.c lib/libc32/libc32.h lib/libcmini/libcmini.h lib/abi/fsabi.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS32) -c $< -o $@

$(INIT32_ELF): $(USER32_BUILD)/crt0_32.o $(USER32_BUILD)/init32.o $(USER32_BUILD)/syscall32.o lib/libc32/user32.ld
	$(LD) -m elf_i386 -nostdlib -static -T lib/libc32/user32.ld \
	    $(USER32_BUILD)/crt0_32.o $(USER32_BUILD)/init32.o $(USER32_BUILD)/syscall32.o -o $@
	@echo "  [user32] $@"

# RESIDUE2 T8 (RES-18): the static-PIE receipt program.  -fPIE code +
# ld.lld -pie + pie32.ld (image base 0) -> ET_DYN with .rel.dyn
# R_386_RELATIVE entries; the i386 tenant's elf32load seats it at
# ELF32_PIE_BASE and relocates.  Gate: i386_pie_smoke.sh.
PIE32_ELF := $(USER32_BUILD)/pie32

$(USER32_BUILD)/pie32.o: userspace/tests/pie32/pie32.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS32) -fPIE -c $< -o $@

$(PIE32_ELF): $(USER32_BUILD)/crt0_32.o $(USER32_BUILD)/pie32.o lib/libc32/pie32.ld
	$(LD) -m elf_i386 -nostdlib -pie -T lib/libc32/pie32.ld \
	    $(USER32_BUILD)/crt0_32.o $(USER32_BUILD)/pie32.o -o $@
	@echo "  [user32-pie] $@"

# I7: the interactive shell.  Linked at 0x30000000 (shell32.ld) so the
# children it spawns at 0x08048000 share the address space -- see the
# script's header for the treaty.
#
# RISCV_PLAN V5 promoted the source: shell32.c became
# userspace/system/smallsh/smallsh.c, ONE portable-C shell compiled
# for both bring-up arches.  The libc seam (AURA_LIBC + the identity
# strings) is the whole per-arch surface; the i386 binary must behave
# byte-identically and i386_shell_smoke.sh is the gate that proves it.
SHELL32_ELF := $(USER32_BUILD)/shell32

$(USER32_BUILD)/shell32.o: $(SMALLSH_SRC) lib/libc32/libc32.h lib/libcmini/libcmini.h lib/abi/fsabi.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS32) $(SMALLSH_DEFS32) -c $< -o $@

$(SHELL32_ELF): $(USER32_BUILD)/crt0_32.o $(USER32_BUILD)/shell32.o $(USER32_BUILD)/syscall32.o lib/libc32/shell32.ld
	$(LD) -m elf_i386 -nostdlib -static -T lib/libc32/shell32.ld \
	    $(USER32_BUILD)/crt0_32.o $(USER32_BUILD)/shell32.o $(USER32_BUILD)/syscall32.o -o $@
	@echo "  [user32] $@"

.PHONY: user32
FSIO32_ELF   := $(USER32_BUILD)/fsio32
$(USER32_BUILD)/fsio32.o: userspace/tests/fsio/fsio.c lib/libc32/libc32.h lib/libcmini/libcmini.h lib/abi/fsabi.h
	@mkdir -p $(USER32_BUILD)
	$(CC) $(CFLAGS32) -DAURA_LIBC='"lib/libc32/libc32.h"' -c $< -o $@
$(FSIO32_ELF): $(USER32_BUILD)/crt0_32.o $(USER32_BUILD)/fsio32.o $(USER32_BUILD)/syscall32.o lib/libc32/user32.ld
	$(LD) -m elf_i386 -nostdlib -static -T lib/libc32/user32.ld \
	    $(USER32_BUILD)/crt0_32.o $(USER32_BUILD)/fsio32.o $(USER32_BUILD)/syscall32.o -o $@

user32: $(INIT32_ELF) $(SHELL32_ELF) $(FSIO32_ELF)

# =============================================================================
# BL2: BIOS Stage 1 (MBR) -- flat 512-byte binary.
# =============================================================================
BOOT_BIOS_DIR   := boot/bios
MBR_BIN         := $(BUILD_DIR)/boot/mbr.bin
MBR_DUAL_BIN    := $(BUILD_DIR)/boot/mbr_dual.bin
STAGE2_BIN      := $(BUILD_DIR)/boot/stage2.bin

.PHONY: mbr mbr-dual stage2 boot-offsets
mbr:      $(MBR_BIN)
mbr-dual: $(MBR_DUAL_BIN)
stage2:   $(STAGE2_BIN)

$(MBR_BIN): $(BOOT_BIOS_DIR)/stage1/mbr.asm
	@mkdir -p $(dir $@)
	$(AS) -f bin -o $@ $<
	@sz=$$(wc -c < $@); \
	  if [ "$$sz" -ne 512 ]; then \
	    echo "[mbr]  ERROR: $@ is $$sz bytes, expected 512"; exit 1; \
	  fi
	@sig=$$(od -An -tx1 -N2 -j510 $@ | tr -d ' \n'); \
	  if [ "$$sig" != "55aa" ]; then \
	    echo "[mbr]  ERROR: bad boot signature $$sig (expected 55aa)"; exit 1; \
	  fi
	@printf "  [mbr] %-40s %d bytes, sig=0x55AA\n" $@ 512

$(MBR_DUAL_BIN): $(BOOT_BIOS_DIR)/stage1/mbr_dual.asm
	@mkdir -p $(dir $@)
	$(AS) -f bin -o $@ $<
	@sz=$$(wc -c < $@); \
	  [ "$$sz" -eq 512 ] || { echo "[mbr-dual] ERROR: $@ is $$sz bytes"; exit 1; }
	@sig=$$(od -An -tx1 -N2 -j510 $@ | tr -d ' \n'); \
	  [ "$$sig" = "55aa" ] || { echo "[mbr-dual] ERROR: bad sig $$sig"; exit 1; }
	@printf "  [mbr-dual] %-35s %d bytes, sig=0x55AA\n" $@ 512

# ---- BL3: BIOS Stage 2 -----------------------------------------------------
# Stage 2 is a single flat binary assembled from stage2_start.asm which
# %includes every submodule (uart16.inc, e820.inc, a20.inc, ...).  There is
# no linker involved: nasm -f bin outputs raw code ready to load at ORG.
# Max size: 63 KiB (126 sectors) -- enforced below.
STAGE2_SRC      := $(BOOT_BIOS_DIR)/stage2/stage2_start.asm
STAGE2_INCS     := $(wildcard $(BOOT_BIOS_DIR)/stage2/*.inc)
BOOT_OFFSETS_GEN := $(BUILD_DIR)/gen_boot_offsets
BOOT_OFFSETS_INC := $(BUILD_DIR)/boot_offsets.inc
BOOT_OFFSETS_H   := $(BUILD_DIR)/boot_offsets.h

boot-offsets: $(BOOT_OFFSETS_INC) $(BOOT_OFFSETS_H)

$(BOOT_OFFSETS_GEN): tools/gen_boot_offsets.c boot/shared/boot_info.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -I . $< -o $@

# SH7d host build of the MBR+GPT+FAT32 image writer (same source as the guest
# /bin/mkiso).  `make iso` uses this instead of mkisoimage_dual.sh + mtools so
# the host and the guest assemble the boot image with one C implementation.
MKISO_HOST := $(BUILD_DIR)/mkiso
$(MKISO_HOST): tools/selfhost/mkiso.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 \
	           -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L $< -o $@
	@echo "  [mkiso] $@"

$(BOOT_OFFSETS_INC): $(BOOT_OFFSETS_GEN)
	@mkdir -p $(dir $@)
	$< --asm > $@
	@echo "  [offsets] $@"

$(BOOT_OFFSETS_H): $(BOOT_OFFSETS_GEN)
	@mkdir -p $(dir $@)
	$< --c > $@
	@echo "  [offsets] $@"

$(STAGE2_BIN): $(STAGE2_SRC) $(STAGE2_INCS) $(BOOT_OFFSETS_INC)
	@mkdir -p $(dir $@)
	$(AS) -f bin -I . -I $(BUILD_DIR)/ -o $@ $<
	@sz=$$(wc -c < $@); \
	  maxsz=$$((126*512)); \
	  if [ "$$sz" -gt "$$maxsz" ]; then \
	    echo "[stage2] FATAL: $@ is $$sz bytes; MBR loads max $$maxsz"; \
	    rm -f $@; \
	    exit 1; \
	  fi; \
	  printf "  [stage2] %-38s %d / %d bytes\n" $@ $$sz $$maxsz

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# =============================================================================
# GUIRust: compile the complete kernel GUI Rust crate.
#
# lib.rs is the crate root and includes gui_drawing, gui_dirty and gui_sdf.
# All Rust modules are compiled into one relocatable object.
# =============================================================================

$(GUI_RUST_OBJ): $(GUI_LIB) $(GUI_RUST_SOURCES) $(GUI_ATLAS)
	@mkdir -p $(dir $@)
	$(RUSTC) $(GUI_RUSTFLAGS) \
		--edition=2021 \
		--crate-name gui_core \
		--crate-type lib \
		--emit obj \
		-o $@ \
		$(GUI_LIB)
	@echo "[rustc] $@ ($$(du -h $@ | cut -f1))"

# TinyCC cannot compile Rust. Stage the real GUI object and its selected Rust
# runtime members as ET_REL; aulink still performs the final kernel link.
.PHONY: selfhost-gui-input
selfhost-gui-input: $(BUILD_DIR)/selfhost/gui-core-link.o
$(BUILD_DIR)/selfhost/gui-core-link.o: $(GUI_RUST_OBJ) $(RUST_CORE_RLIB) $(RUST_COMPILER_BUILTINS_RLIB)
	@mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -r --strip-debug -o $@ $^

# USB_PLAN U2: -Wunreachable-code, as an error, for the USB drivers.
#
# Not a style preference.  xhci_control_transfer() carried a complete, real
# TRB implementation that was shadowed by a `return data_len;` on the line
# above it, and clang had been reporting exactly that -- "code will never be
# executed" at xhci.c:887 -- for as long as the fabrication existed.  The
# warning is off by default in -Wall/-Wextra, so nobody saw it.  Turning it
# on here means that particular shape of mistake cannot come back quietly.
$(BUILD_DIR)/drivers/usb/%.o: drivers/usb/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Wunreachable-code -Werror=unreachable-code -c $< -o $@

# Special rule for render3d.c: needs SSE for float math.
$(BUILD_DIR)/drivers/framebuffer/render3d.o: drivers/framebuffer/render3d.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -msse -msse2 -mfpmath=sse -c $< -o $@

$(BUILD_DIR)/%.o: %.asm
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

# Auto-generated nasm struct-offset include (keeps hand-written asm in sync
# with tcb_t).  Built by a tiny host program using offsetof().
ifeq ($(AURALITE_MSYS),1)
# Use the kernel ABI, not the Windows LLP64 ABI, for TCB/CPU field offsets.
# The compiled assembly is inspected on the host; target code is never run.
$(BUILD_DIR)/asm_offsets_target.s: tools/gen_asm_offsets_cross.c $(shell find kernel -name '*.h')
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -S $< -o $@

$(BUILD_DIR)/asm_offsets.inc: $(BUILD_DIR)/asm_offsets_target.s tools/gen_asm_offsets_cross.py
	python3 tools/gen_asm_offsets_cross.py $< $@
else
$(BUILD_DIR)/gen_asm_offsets: tools/gen_asm_offsets.c kernel/proc/thread.h \
                                kernel/arch/x86_64/cpu_local.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -I . $< -o $@

$(BUILD_DIR)/asm_offsets.inc: $(BUILD_DIR)/gen_asm_offsets
	@mkdir -p $(dir $@)
	$< $@
endif

# context.asm %includes asm_offsets.inc for TCB field offsets;
# syscall_entry.asm %includes it for the per-CPU struct cpu_local slots.
$(BUILD_DIR)/kernel/proc/context.o: $(BUILD_DIR)/asm_offsets.inc
$(BUILD_DIR)/kernel/arch/x86_64/syscall_entry.o: $(BUILD_DIR)/asm_offsets.inc

# ---- SMP AP trampoline (raw 16-bit blob embedded into the kernel) ----
# boot/smp/ap_trampoline.asm assembles to a flat position-fixed binary
# (org 0x8000; same pattern as stage2: nasm -f bin, no linker).  smp.c
# embeds the bytes via the generated build/ap_trampoline.inc header and
# copies them to SMP_TRAMPOLINE_CODE_PHYS before sending SIPIs.
AP_TRAMPOLINE_SRC := boot/smp/ap_trampoline.asm
AP_TRAMPOLINE_BIN := $(BUILD_DIR)/boot/ap_trampoline.bin
AP_TRAMPOLINE_INC := $(BUILD_DIR)/ap_trampoline.inc

$(AP_TRAMPOLINE_BIN): $(AP_TRAMPOLINE_SRC)
	@mkdir -p $(dir $@)
	$(AS) -f bin -o $@ $<

# SH5d: C twin of the old Python emitter.  Its optional output argument is
# also what lets the guest build produce this header without shell redirects.
$(BUILD_DIR)/gen_ap_trampoline_inc: tools/gen_ap_trampoline_inc.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 $< -o $@

$(AP_TRAMPOLINE_INC): $(AP_TRAMPOLINE_BIN) $(BUILD_DIR)/gen_ap_trampoline_inc
	@mkdir -p $(dir $@)
	$(BUILD_DIR)/gen_ap_trampoline_inc $< $@
	@echo "  [ap-trampoline] $@"

# smp.c #includes build/ap_trampoline.inc directly.
$(BUILD_DIR)/kernel/arch/x86_64/smp.o: $(AP_TRAMPOLINE_INC)

$(KERNEL_ELF): $(KERNEL_OBJS) kernel.ld $(USER_BIN_H)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) $(KERNEL_OBJS) -o $@
	@echo "[link] $(KERNEL_ELF)"

# ---- User-space program build (compiled with host cc, linked with LLD) ----
# Two ELF binaries:
#   init.elf  — the interactive shell, embedded in the kernel AND in the initrd
#   hello.elf — a simple test program, in the initrd only
USER_BUILD   := $(BUILD_DIR)/user

# MSYS2's host cc produces Windows/COFF objects and pulls in UCRT headers.
# AuraLite user programs need the freestanding ELF ABI instead.  Keep HOST_CC
# unchanged for build-time generators, and select the cross compiler only for
# user object recipes.  `private` prevents this setting leaking to prerequisites.
ifeq ($(AURALITE_MSYS),1)
$(USER_BUILD)/%.o: private HOST_CC := $(CC) --target=x86_64-elf
$(USER_BUILD)/%.o: private USER_CFLAGS += -Wno-self-assign -Wno-c23-extensions -Wno-unused-but-set-variable
endif
INIT_ELF     := $(USER_BUILD)/init.elf
HELLO_ELF    := $(USER_BUILD)/hello.elf
USER_BIN_H   := $(BUILD_DIR)/init_bin.h

USER_CFLAGS  := -D__AURALITE__ -ffreestanding -fno-stack-protector -fno-pie -fno-pic \
                -O2 -Wall -Wextra -Werror -I . -I lib/libc/include \
                -ffunction-sections -fdata-sections
# OTA_PLAN O2: the version define reaches userspace too (init's banner,
# `uname`); see the AURALITE_VERSION block near the top of this file.
USER_CFLAGS  += $(VERSION_DEFINE)
# OPT_O8: user ELFs get section GC too -- the whole libc archive is
# linked --whole-archive into every program, so unreferenced libc code
# was shipped in every initrd binary until now (measured: init.elf
# 133 KB -> 81 KB, initrd.tar -30%).  .init_array survives GC because
# lld roots SHT_INIT_ARRAY sections by built-in rule -- the plan's
# negative control proved the KEEP in user.ld is belt-and-braces, not
# load-bearing (recorded there).
USER_LDFLAGS := -m elf_x86_64 -nostdlib -static -T lib/libc/user.ld -z max-page-size=4096 --gc-sections

### RUST: compiler and flags for Rust
RUST_TARGET := x86_64-unknown-none
RUSTFLAGS   := --target=$(RUST_TARGET) -C relocation-model=static -C opt-level=2 -C debug-assertions=no

# Common objects shared by all user programs.
# Extra libc translation units (each its own object, all linked into every
# user program via USER_COMMON).  These provide the P9/P10 surface: pthreads,
# dirent, regex, env, getopt, pwd, utsname, getrlimit, and the math/stdio/
# stdlib/string extensions.
LIBC_EXTRA_OBJS := $(USER_BUILD)/pthread.o $(USER_BUILD)/rwlock.o $(USER_BUILD)/barrier.o $(USER_BUILD)/spin.o $(USER_BUILD)/dirent.o \
                   $(USER_BUILD)/regex.o $(USER_BUILD)/env.o \
                   $(USER_BUILD)/getopt.o $(USER_BUILD)/pwd.o \
                   $(USER_BUILD)/utsname.o $(USER_BUILD)/resource.o \
                   $(USER_BUILD)/math_extra.o $(USER_BUILD)/stdio_extra.o \
                   $(USER_BUILD)/stdlib_extra.o $(USER_BUILD)/string_extra.o \
                   $(USER_BUILD)/time_extra.o \
                   $(USER_BUILD)/posix_extra.o $(USER_BUILD)/posix_spawn.o $(USER_BUILD)/q10_stubs.o \
                   $(USER_BUILD)/progpath.o $(USER_BUILD)/apkg.o \
                   $(USER_BUILD)/epoll.o \
                   $(USER_BUILD)/readline.o

# The C runtime objects, as one list.  This is the ONLY place they are
# enumerated: the archive is built from it and the link line names the
# archive, so the two cannot drift apart (SDK_PLAN phase S0).
#
# crt0.o is deliberately NOT in the archive.  It defines exactly one symbol,
# _start, which nothing references -- it is the ELF entry point, reached
# through e_entry rather than through a relocation.  An archive member that
# resolves no undefined symbol is never pulled in, so archiving crt0 would
# silently produce programs with no entry code.  Real toolchains keep crt0.o
# a standalone object for the same reason, and it is named explicitly on the
# link line below.
LIBAURAC_OBJS := $(USER_BUILD)/syscall.o $(USER_BUILD)/libc.o \
                 $(USER_BUILD)/malloc.o $(USER_BUILD)/sigreturn.o \
                 $(USER_BUILD)/setjmp.o $(USER_BUILD)/compat.o \
                 $(LIBC_EXTRA_OBJS)

USER_LIBDIR  := $(BUILD_DIR)/lib
LIBAURAC     := $(USER_LIBDIR)/libaurac.a
LIBAURAGUI   := $(USER_LIBDIR)/libauragui.a
LIBAGL       := $(USER_LIBDIR)/libaGL.a

# Two names, because they are two different things and conflating them is how
# a linker flag ends up in a prerequisite list:
#
#   USER_COMMON     — the FILES to depend on (make prerequisites)
#   USER_COMMON_LNK — the ARGUMENTS to pass to the linker
#
# --whole-archive on libaurac.a preserves the PREVIOUS behaviour exactly.
# Before S0 all 26 objects were named on the link line, so every one was
# linked unconditionally.  Plain archive semantics -- pull a member only if it
# resolves an undefined symbol -- would silently change that.
#
# Measured, not assumed.  Linking calc.o against the archive WITHOUT the flag
# drops q10_stubs.o entirely: `closelog` disappears and the binary shrinks
# from 96936 to 58472 bytes.  Those stubs exist precisely so that a program
# calling a not-yet-implemented POSIX function links instead of failing, which
# is a promise that only holds if the member is present.  (sigreturn.o
# survives either way -- libc.c references __sigreturn for sa_restorer -- so
# it is not the example to cite here.)
#
# The cost is that every program carries the whole libc.  That is exactly what
# happened before archiving, so nothing regressed; making libc granular is a
# separate change with its own risks.
USER_COMMON     := $(USER_BUILD)/crt0.o $(LIBAURAC)
USER_COMMON_LNK := $(USER_BUILD)/crt0.o \
                   --whole-archive $(LIBAURAC) --no-whole-archive

USER_CFLAGS_INC := lib/libc/include/unistd.h lib/libc/include/string.h lib/libc/include/stdio.h lib/libc/include/stdlib.h \
                   lib/libc/include/errno.h lib/libc/include/limits.h lib/libc/include/stdbool.h \
                   lib/libc/include/ctype.h lib/libc/include/math.h lib/libc/include/assert.h
# Augment include path so user apps can include "auragui.h".
USER_CFLAGS += -I lib/libauragui/include

# Application ELFs.
### RUST: add rustes.elf to the list
USER_APPS := $(USER_BUILD)/calc.elf $(USER_BUILD)/sysinfo.elf \
             $(USER_BUILD)/w32run.elf \
             $(USER_BUILD)/dlltest.elf $(USER_BUILD)/filesize.elf \
             $(USER_BUILD)/guiacl.elf \
             $(USER_BUILD)/editor.elf $(USER_BUILD)/http.elf \
             $(USER_BUILD)/ota.elf \
             $(USER_BUILD)/weather.elf \
             $(USER_BUILD)/trustinfo.elf \
             $(USER_BUILD)/clock.elf $(USER_BUILD)/guess.elf \
             $(USER_BUILD)/snake.elf $(USER_BUILD)/browser.elf \
             $(USER_BUILD)/selftest.elf \
             $(USER_BUILD)/proctest.elf $(USER_BUILD)/fdtest.elf \
             $(USER_BUILD)/p10test.elf $(USER_BUILD)/argv_echo.elf \
             $(USER_BUILD)/execve_child.elf \
             $(USER_BUILD)/execvetest.elf \
             $(USER_BUILD)/gcalc.elf $(USER_BUILD)/gedit.elf \
             $(USER_BUILD)/gfiles.elf $(USER_BUILD)/gterm.elf \
             $(USER_BUILD)/gsysmon.elf $(USER_BUILD)/gabout.elf \
             $(USER_BUILD)/grbfi.elf \
             $(USER_BUILD)/gweather.elf \
             $(USER_BUILD)/gtaskmgr.elf $(USER_BUILD)/gtheme.elf \
             $(USER_BUILD)/glaunch.elf \
             $(USER_BUILD)/apm.elf $(USER_BUILD)/matrix.elf \
             $(USER_BUILD)/life.elf $(USER_BUILD)/fetch.elf \
             $(USER_BUILD)/play.elf $(USER_BUILD)/gaudio.elf \
             $(USER_BUILD)/gusb.elf \
             $(USER_BUILD)/gclip.elf \
             $(USER_BUILD)/gbrowser.elf \
             $(USER_BUILD)/aoffice.elf $(USER_BUILD)/aosheet.elf $(USER_BUILD)/aoslide.elf \
             $(USER_BUILD)/lxrun.elf \
             $(USER_BUILD)/tcpserver.elf $(USER_BUILD)/elfperm.elf \
             $(USER_BUILD)/udptest.elf $(USER_BUILD)/timestest.elf \
             $(USER_BUILD)/fifolinktest.elf $(USER_BUILD)/stackguard.elf \
             $(USER_BUILD)/stoptest.elf $(USER_BUILD)/insttest.elf $(USER_BUILD)/hostilearg.elf \
             $(USER_BUILD)/socktest.elf \
             $(USER_BUILD)/tcpx5test.elf \
             $(USER_BUILD)/tcpordtest.elf \
             $(USER_BUILD)/fpustress.elf \
             $(USER_BUILD)/siginfotest.elf \
             $(USER_BUILD)/auxvtest.elf \
             $(USER_BUILD)/fdsharetest.elf \
             $(USER_BUILD)/conformtest.elf \
             $(USER_BUILD)/ctortest.elf $(USER_BUILD)/errnotest.elf \
                $(USER_BUILD)/cryptotest.elf $(USER_BUILD)/x509test.elf \
                $(USER_BUILD)/tlstest.elf $(USER_BUILD)/httpx6.elf \
                $(USER_BUILD)/https6.elf \
                $(USER_BUILD)/rustes.elf \
                $(USER_BUILD)/usertest.elf $(USER_BUILD)/aurafsfd.elf \
                $(USER_BUILD)/smpstress.elf \
                $(USER_BUILD)/irqapwake.elf \
                $(USER_BUILD)/mmapshare.elf \
                $(USER_BUILD)/mmapfile.elf \
                $(USER_BUILD)/membench.elf $(USER_BUILD)/gpubench.elf

# auragui, linked into every GUI app.  As with libaurac, the archive is what
# the link line names; --whole-archive is not needed here because every
# auragui symbol a program uses is a genuine link-time reference.
USER_GUI_OBJ := $(LIBAURAGUI)

# ---- OpenGL (libgl) -- see GL_PLAN.md ----
# libgl is linked ONLY into GL applications, not into every user program, so
# the other 38 binaries in the initrd do not grow.  Add new libgl translation
# units here as the phases land.
LIBGL_OBJS := $(USER_BUILD)/glmath.o $(USER_BUILD)/auraglx.o \
              $(USER_BUILD)/glstate.o $(USER_BUILD)/glmatrix.o \
              $(USER_BUILD)/glimm.o $(USER_BUILD)/glraster.o \
              $(USER_BUILD)/glclip.o $(USER_BUILD)/gllight.o \
              $(USER_BUILD)/gltexture.o $(USER_BUILD)/glfrag.o \
              $(USER_BUILD)/glarray.o $(USER_BUILD)/gllist.o \
              $(USER_BUILD)/glu.o $(USER_BUILD)/glbackend.o \
              $(USER_BUILD)/glvirgl.o $(USER_BUILD)/virgl_cmd.o \
              $(USER_BUILD)/glfbo.o \
              $(USER_BUILD)/glsl_lex.o $(USER_BUILD)/glsl_type.o \
              $(USER_BUILD)/glsl_parse.o $(USER_BUILD)/glsl_sema.o \
              $(USER_BUILD)/glsl_exec.o \
              $(USER_BUILD)/glshader.o $(USER_BUILD)/glshaderpipe.o \
              $(USER_BUILD)/gloracle.o
# H6: the oracle hashes with the KERNEL's SHA-256 (kernel/lib/sha256.c), so
# the host lane and the guest lane hash with the same code and their digests
# are comparable.  It is compiled into the same archive because gloracle.o
# calls it; nothing else in libgl does.
LIBGL_OBJS += $(USER_BUILD)/sha256_user.o
USER_GL_OBJ := $(LIBAGL)
USER_CFLAGS += -I lib/libgl/include

# GL applications: linked with libgl in addition to libauragui.
# glshade (GL2_PLAN.md L5): the same cube as glcube, lit from GLSL.
USER_GL_APPS := $(USER_BUILD)/gltest.elf $(USER_BUILD)/glcube.elf \
                $(USER_BUILD)/glshade.elf \
                $(USER_BUILD)/glgears.elf $(USER_BUILD)/glrunner.elf

# ---- libatls (INTERNET_PLAN.md phase N1) ----
# The TLS crypto primitives live in userspace (decision D2): a bug in an
# ASN.1 parser must be a killed process, not a kernel panic.  Linked only
# into programs that actually use it (today: /tests/cryptotest; from N3,
# the TLS stack), never into every binary.
LIBATLS_OBJS := $(USER_BUILD)/atls_common.o $(USER_BUILD)/atls_sha256.o \
                $(USER_BUILD)/atls_sha512.o $(USER_BUILD)/atls_hmac.o \
                $(USER_BUILD)/atls_hkdf.o $(USER_BUILD)/atls_chacha20.o \
                $(USER_BUILD)/atls_poly1305.o $(USER_BUILD)/atls_aead.o \
                $(USER_BUILD)/atls_fe.o $(USER_BUILD)/atls_x25519.o \
                $(USER_BUILD)/atls_ed25519.o \
                $(USER_BUILD)/atls_der.o $(USER_BUILD)/atls_x509.o \
                $(USER_BUILD)/atls_tls_keys.o $(USER_BUILD)/atls_tls.o \
                $(USER_BUILD)/atls_rsa.o $(USER_BUILD)/atls_certval.o \
                $(USER_BUILD)/atls_ecdsa.o $(USER_BUILD)/atls_pem.o \
                $(USER_BUILD)/atls_sha3.o $(USER_BUILD)/atls_mlkem.o
LIBATLS      := $(USER_LIBDIR)/libatls.a
USER_CFLAGS  += -I lib/libatls/include

# ---- libahttp (INTERNET_PLAN.md phase N6) ----
# HTTP/1.1 client over plain TCP or TLS.  Linked only into apps that
# fetch URLs, never into every binary.
LIBAHTTP_OBJS := $(USER_BUILD)/ahttp.o
LIBAHTTP     := $(USER_LIBDIR)/libahttp.a
USER_CFLAGS  += -I lib/libahttp/include

# ---- Static libraries (SDK_PLAN phase S0) ----
#
# An archive is the one artefact a link command can name without knowing what
# is inside it.  Before this, linking a program meant naming 26 object files
# in the right place in build/user, which is why building an application
# outside this repository was effectively impossible.
#
# `ar rcs` is deterministic here: the member list comes from a fixed variable,
# not a wildcard, so the archive contents do not depend on what happens to be
# in the build directory.
$(LIBAURAC): $(LIBAURAC_OBJS)
	@mkdir -p $(dir $@)
	@rm -f $@
	$(AR) rcs $@ $(LIBAURAC_OBJS)
	@echo "[ar] $@ ($(words $(LIBAURAC_OBJS)) objects)"

$(LIBAURAGUI): $(USER_BUILD)/auragui.o
	@mkdir -p $(dir $@)
	@rm -f $@
	$(AR) rcs $@ $(USER_BUILD)/auragui.o
	@echo "[ar] $@"

$(LIBAGL): $(LIBGL_OBJS)
	@mkdir -p $(dir $@)
	@rm -f $@
	$(AR) rcs $@ $(LIBGL_OBJS)
	@echo "[ar] $@ ($(words $(LIBGL_OBJS)) objects)"

$(LIBATLS): $(LIBATLS_OBJS)
	@mkdir -p $(dir $@)
	@rm -f $@
	$(AR) rcs $@ $(LIBATLS_OBJS)
	@echo "[ar] $@ ($(words $(LIBATLS_OBJS)) objects)"

$(LIBAHTTP): $(LIBAHTTP_OBJS)
	@mkdir -p $(dir $@)
	@rm -f $@
	$(AR) rcs $@ $(LIBAHTTP_OBJS)
	@echo "[ar] $@"

libs: $(LIBAURAC) $(LIBAURAGUI) $(LIBAGL) $(LIBATLS) $(LIBAHTTP)

user: $(INIT_ELF) $(HELLO_ELF) $(USER_APPS) $(USER_GL_APPS)

# WIN32_PLAN.md W32-4: the w32 personality's user-space objects.  Built with
# the user CFLAGS plus -I w32/include; kernel32.c is plain freestanding C over
# the AuraLite libc, and w32_pe.c is the same parser the kernel uses.
W32_USER_OBJ := $(USER_BUILD)/w32_kernel32.o $(USER_BUILD)/w32_errno.o \
                $(USER_BUILD)/w32_handle.o  $(USER_BUILD)/w32_bind.o \
                $(USER_BUILD)/w32_peu.o     $(USER_BUILD)/w32_user32.o \
                $(USER_BUILD)/w32_crt.o     $(USER_BUILD)/w32_argv.o \
                $(USER_BUILD)/w32_seh.o \
                $(USER_BUILD)/w32_module.o \
                $(USER_BUILD)/w32_reloc.o \
                $(USER_BUILD)/w32_oleaut32.o $(USER_BUILD)/w32_imm32.o \
                $(USER_BUILD)/w32_ole32.o $(USER_BUILD)/w32_ole_drag.o $(USER_BUILD)/w32_clipfmt.o \
                $(USER_BUILD)/w32_uxtheme.o $(USER_BUILD)/w32_manifest.o $(USER_BUILD)/w32_stubs_gen.o \
                $(USER_BUILD)/w32_kernel32_fs.o $(USER_BUILD)/w32_kernel32_ps.o \
                $(USER_BUILD)/w32_kernel32_loc.o $(USER_BUILD)/w32_msg.o \
                $(USER_BUILD)/w32_utf.o $(USER_BUILD)/w32_kernel32_thr.o \
                $(USER_BUILD)/w32_user32_win.o \
                $(USER_BUILD)/w32_rsrc.o \
                $(USER_BUILD)/w32_dlg.o \
                $(USER_BUILD)/w32_gdi.o \
                $(USER_BUILD)/w32_comctl32.o \
                $(USER_BUILD)/w32_advapi32.o \
                $(USER_BUILD)/w32_shlwapi.o $(USER_BUILD)/w32_shell32.o \
                $(USER_BUILD)/w32_shell32_ns.o \
                $(USER_BUILD)/w32_comdlg32.o $(USER_BUILD)/w32_version.o \
                $(USER_BUILD)/w32_w32aux.o \
                $(USER_BUILD)/w32_ws2_32.o \
                $(USER_BUILD)/w32_msvcrt.o \
                $(USER_BUILD)/w32_kernel32_con.o

$(USER_BUILD)/w32_kernel32.o: w32/src/kernel32.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_errno.o: w32/src/w32_errno.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_handle.o: w32/src/w32_handle.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_bind.o: w32/src/w32_bind.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_peu.o: w32/src/w32_pe.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32-5: USER32/GDI32 need the libauragui headers as well.
$(USER_BUILD)/w32_user32.o: w32/src/user32.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32APP_PLAN.md W32A-5: the W-first window/message core.  user32.c keeps the
# DC half and calls into it; both translation units must be listed in
# W32_USER_OBJ above (the host suite amalgamates the .c files directly, so it
# cannot catch a missing object -- CI #385's lesson).
$(USER_BUILD)/w32_user32_win.o: w32/src/user32_win.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32APP_PLAN.md W32A-6: resource walk (FindResource/LoadString/etc.) and
# dialog/menu/timer/caret/clipboard/hook/DrawText breadth, respectively.
$(USER_BUILD)/w32_rsrc.o: w32/src/w32_rsrc.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_dlg.o: w32/src/w32_dlg.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32APP_PLAN.md W32A-7: the GDI32 engine -- DCs, blits, regions, fonts,
# palettes, icon decode.  Listed in W32_USER_OBJ above (CI #385's lesson:
# the host suite amalgamates .c files and cannot catch a missing object).
$(USER_BUILD)/w32_gdi.o: w32/src/w32_gdi.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32APP_PLAN.md W32A-8: the common controls -- WC_* classes, PropertySheetW,
# ImageList (incl. drag), subclass ordinals, and the comctl version seam.
# Listed in W32_USER_OBJ above (CI #385's lesson: the host suite amalgamates
# the .c files and cannot catch a missing object).
$(USER_BUILD)/w32_comctl32.o: w32/src/comctl32.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32APP_PLAN.md W32A-9: the registry + security engine.  Links against
# libatls (the hash set) -- see the w32run.elf rule below.
$(USER_BUILD)/w32_advapi32.o: w32/src/advapi32.c w32/include/w32/advapi32.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32APP_PLAN.md W32A-10: the shell furniture -- shlwapi path/colour
# engine, shell32 (folders/PIDL/file-ops/notify/execute), the common
# dialogs (comdlg32.c also hosts SHBrowseForFolderW for SHELL32, the
# IsTextUnicode forwarder shape), the VERSION reader, and the small
# modules (wininet/dbghelp/dwmapi/sensapi/wintrust/crypt32 in w32aux.c).
# All listed in W32_USER_OBJ above (CI #385's lesson: the host suite
# amalgamates the .c files and cannot catch a missing object).
$(USER_BUILD)/w32_shlwapi.o: w32/src/shlwapi.c w32/include/w32/shlwapi.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_shell32.o: w32/src/shell32.c w32/include/w32/shell32.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# WR-1 (W32RUN_PLAN.md): the shell namespace TU that backs SHGetDesktopFolder
# and the SHGetFileInfoW PIDL branch (ns_get_desktop_folder / ns_pidl_to_path).
$(USER_BUILD)/w32_shell32_ns.o: w32/src/shell32_ns.c w32/include/w32/shell32_priv.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_comdlg32.o: w32/src/comdlg32.c w32/include/w32/comdlg32.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_version.o: w32/src/version.c w32/include/w32/version.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_w32aux.o: w32/src/w32aux.c w32/include/w32/w32aux.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32APP_PLAN.md W32A-12: WS2_32 WinSock, a thin adapter over the native
# socket stack (syscalls 300-307) + the DNS/inet parser layer.
$(USER_BUILD)/w32_ws2_32.o: w32/src/ws2_32.c w32/include/w32/ws2_32.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32APP_PLAN.md W32A-13: the msvcrt bridge — malloc/free/realloc onto the
# process heap (heap unity), _beginthreadex onto CreateThread, the CRT
# startup/exit surface, and the C++ EH residue onto W32A-4's unwinder.
$(USER_BUILD)/w32_msvcrt.o: w32/src/msvcrt.c w32/include/w32/msvcrt.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32APP_PLAN.md W32A-14 (PuTTY app gate): the console (mode/codepage/wide-IO/
# SetStdHandle) + serial (COMM, fail-clean) slice PuTTY imports.  Shadows the
# W32A-1 TODO stubs of the same names via w32_bind.c.
$(USER_BUILD)/w32_kernel32_con.o: w32/src/kernel32_con.c w32/include/w32/kernel32.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@

# W32-6: CRT startup (TLS callbacks, .CRT$XC*, setjmp-based __try/__except)
# and Win32 command-line splitting.
$(USER_BUILD)/w32_crt.o: w32/src/w32_crt.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32A-4: table-driven SEH (RtlVirtualUnwind and family).
$(USER_BUILD)/w32_seh.o: w32/src/w32_seh.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -fno-builtin-setjmp -fno-builtin-longjmp -I w32/include -c $< -o $@
$(USER_BUILD)/w32_argv.o: w32/src/w32_argv.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32-7: LoadLibrary/GetProcAddress/FreeLibrary over real DLL files.
$(USER_BUILD)/w32_module.o: w32/src/w32_module.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# RESIDUE3 C8: base relocation, shared by the EXE loader (w32run) and the DLL
# loader (w32_module.c).  Streams the directory, so the fixed 16384-entry
# buffer both used to carry is gone -- Audacity 3.7.5's 90932 relocations were
# the measured case that made it fatal.
$(USER_BUILD)/w32_reloc.o: w32/src/w32_reloc.c w32/include/w32/w32_reloc.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@

# W32APP_PLAN.md W32A-1: BSTR/VARIANT (real), the manifest prober, and the
# generated ordinal/stub tables.  w32_stubs_gen.c regenerates from the
# committed TSVs; the W32A-1 unit gate fails if it drifts from them.
$(USER_BUILD)/w32_oleaut32.o: w32/src/w32_oleaut32.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32A-11: typed FAIL-CLEAN exports, no IME context or composition engine.
$(USER_BUILD)/w32_imm32.o: w32/src/imm32.c w32/include/w32/imm32.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32A-11: per-thread COM init and CoTaskMem ownership; CLSID gate pending.
$(USER_BUILD)/w32_ole32.o: w32/src/ole32.c w32/include/w32/ole32.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# In-process drag engine, kept separate from the COM init host amalgam.
$(USER_BUILD)/w32_ole_drag.o: w32/src/w32_ole_drag.c w32/include/w32/ole32.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_clipfmt.o: w32/src/w32_clipfmt.c w32/include/w32/user32.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
# W32A-11: initial theme part matrix; the other UxTheme imports stay TODO.
$(USER_BUILD)/w32_uxtheme.o: w32/src/uxtheme.c w32/include/w32/uxtheme.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_manifest.o: w32/src/w32_manifest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_stubs_gen.o: w32/src/w32_stubs_gen.c w32/include/w32/w32_gen.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@

# W32APP_PLAN.md W32A-2: the kernel32 breadth split -- files, processes,
# locales, and the FormatMessage table.  Every new w32 translation unit
# must land here AND in W32_USER_OBJ above: the host suite amalgamates
# the .c files directly, so it cannot catch a missing object (CI #385
# proved it -- w32run.elf failed to link with 20+ undefined symbols).
$(USER_BUILD)/w32_kernel32_fs.o: w32/src/kernel32_fs.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_kernel32_ps.o: w32/src/kernel32_ps.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_kernel32_loc.o: w32/src/kernel32_loc.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_msg.o: w32/src/w32_msg.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_utf.o: w32/src/w32_utf.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@
$(USER_BUILD)/w32_kernel32_thr.o: w32/src/kernel32_thr.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@

$(USER_BUILD)/w32run.o: userspace/apps/w32run/w32run.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@

# W32A-9: + $(LIBATLS) -- advapi32's CryptoAPI maps onto the libatls
# hashes (the http.elf precedent for linking it into a user program).
$(USER_BUILD)/w32run.elf: $(USER_BUILD)/w32run.o $(W32_USER_OBJ) \
                          $(USER_COMMON) $(USER_GUI_OBJ) $(LIBATLS) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/w32run.o $(W32_USER_OBJ) \
	      $(USER_COMMON_LNK) $(USER_GUI_OBJ) $(LIBATLS) -o $@
	@echo "[link] $@ (w32 personality)"

# W32-6: the SEH shim exercised from native code, so a failure is the shim's
# and not the PE loader's.
# W32-7: the module layer exercised from native code.
# filesize: the read-path regression gate; see the file's own comment.
$(USER_BUILD)/filesize.o: userspace/tests/filesize/filesize.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/filesize.elf: $(USER_BUILD)/filesize.o $(USER_COMMON) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/filesize.o $(USER_COMMON_LNK) -o $@

# guiacl: RESIDUE2 T7 GUI-global-state ACL probe (clipboard/theme/notify/icon).
# Links through the generic GUI app pattern rule ($(USER_GUI_OBJ) included).
$(USER_BUILD)/guiacl.o: userspace/tests/guiacl/guiacl.c lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# membench: the OPT_PLAN O0 copy-engine microbenchmark (O1's gate tooling).
$(USER_BUILD)/membench.o: userspace/tests/membench/membench.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/membench.elf: $(USER_BUILD)/membench.o $(USER_COMMON) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/membench.o $(USER_COMMON_LNK) -o $@

# gpubench: the GPU_ACCEL_PLAN H1 present-path decision bench.  Reads
# /proc/perf and /proc/fb (both H1 artefacts) and prints the fixed-format
# GPUBENCH table the integration case and the plan's §5 read.
$(USER_BUILD)/gpubench.o: userspace/tests/gpubench/gpubench.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/gpubench.elf: $(USER_BUILD)/gpubench.o $(USER_COMMON) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/gpubench.o $(USER_COMMON_LNK) -o $@

$(USER_BUILD)/dlltest.o: userspace/apps/w32run/dlltest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I w32/include -c $< -o $@

$(USER_BUILD)/dlltest.elf: $(USER_BUILD)/dlltest.o $(W32_USER_OBJ) \
                           $(USER_COMMON) $(USER_GUI_OBJ) $(LIBATLS) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/dlltest.o $(W32_USER_OBJ) \
	      $(USER_COMMON_LNK) $(USER_GUI_OBJ) $(LIBATLS) -o $@
	@echo "[link] $@ (w32 module loader)"

# Pattern rule for linking user ELFs (each links with crt0 + syscall + libc).
# GUI apps additionally link the libauragui object.
$(USER_BUILD)/%.elf: $(USER_BUILD)/%.o $(USER_COMMON) $(USER_GUI_OBJ) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/$*.o $(USER_COMMON_LNK) $(USER_GUI_OBJ) -o $@
	@echo "[link] $@"

# /http links libahttp + libatls (REALINTERNET_PLAN X2): it is the HTTPS
# client, so it needs the TLS library and the HTTP library, unlike the
# generic pattern rule above.
$(USER_BUILD)/http.elf: $(USER_BUILD)/http.o $(USER_BUILD)/ahttp.o \
                        $(USER_COMMON) $(LIBATLS) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/http.o $(USER_BUILD)/ahttp.o \
	      $(USER_COMMON_LNK) $(LIBATLS) -o $@
	@echo "[link] $@ (libahttp + libatls)"

# ota — OTA_PLAN O4: the update tool.  Links libahttp (the manifest fetch,
# HTTPS-capable) + libatls (payload digest) + the shared manifest parser
# (the same translation unit the host unit test compiles).
$(USER_BUILD)/ota.o: userspace/apps/ota/ota.c userspace/apps/ota/ota_manifest.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/ota_manifest.o: userspace/apps/ota/ota_manifest.c \
                              userspace/apps/ota/ota_manifest.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/ota.elf: $(USER_BUILD)/ota.o $(USER_BUILD)/ota_manifest.o \
                        $(USER_BUILD)/ahttp.o $(USER_COMMON) $(LIBATLS) \
                        lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/ota.o $(USER_BUILD)/ota_manifest.o \
	      $(USER_BUILD)/ahttp.o $(USER_COMMON_LNK) $(LIBATLS) -o $@
	@echo "[link] $@ (libahttp + libatls)"

# trustinfo — REALINTERNET_PLAN X8: print the shipped trust store's roots and
# their expiry dates.  Links libatls (the same X.509 parser the TLS stack uses).
$(USER_BUILD)/trustinfo.o: userspace/apps/trustinfo/trustinfo.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/trustinfo.elf: $(USER_BUILD)/trustinfo.o $(USER_COMMON) $(LIBATLS) \
                             lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/trustinfo.o $(USER_COMMON_LNK) \
	      $(LIBATLS) -o $@
	@echo "[link] $@ (libatls)"

# Compile rules for each application.
$(USER_BUILD)/calc.o: userspace/apps/calc/calc.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/sysinfo.o: userspace/apps/sysinfo/sysinfo.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/editor.o: userspace/apps/editor/editor.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/http.o: userspace/apps/http/http.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/weather.o: userspace/apps/weather/weather.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/tcpserver.o: userspace/tests/tcpserver/tcpserver.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/hostilearg.o: userspace/tests/hostilearg/hostilearg.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# M4 (MATURITY_PLAN.md): MAP_SHARED across fork, with MAP_PRIVATE as the
# control.  Added by AUDIT_A1 -- M4's gate had no program to run.
$(USER_BUILD)/mmapshare.o: userspace/tests/mmapshare/mmapshare.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# A6 (TESTAUDIT_PLAN.md): file-backed MAP_SHARED round trip -- store,
# msync, munmap, reopen -- with MAP_PRIVATE as the write-through control.
$(USER_BUILD)/mmapfile.o: userspace/tests/mmapfile/mmapfile.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# M6k: userspace AuraFS FD/OFD lifetime gate.
$(USER_BUILD)/aurafsfd.o: userspace/tests/aurafsfd/aurafsfd.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# M3 (MATURITY_PLAN.md): fault-recovering uaccess negative test battery.
$(USER_BUILD)/usertest.o: userspace/tests/usertest/usertest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/ctortest.o: userspace/tests/ctortest/ctortest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/errnotest.o: userspace/tests/errnotest/errnotest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/stoptest.o: userspace/tests/stoptest/stoptest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/socktest.o: userspace/tests/socktest/socktest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/tcpx5test.o: userspace/tests/tcpx5test/tcpx5test.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# RESIDUE2 T5: the ordering/throughput gate's guest peer (see
# tests/integration/cases/test_tcp_ordering.sh).
$(USER_BUILD)/tcpordtest.o: userspace/tests/tcpordtest/tcpordtest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# M1 (MATURITY_PLAN.md): FPU/SSE context-switch regression test.  -ffp-contract=off
# keeps the worker and the reference bit-comparable (no FMA fusion surprise).
$(USER_BUILD)/fpustress.o: userspace/tests/fpustress/fpustress.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -ffp-contract=off -c $< -o $@

# M5 (MATURITY_PLAN.md): SA_SIGINFO regression test.
$(USER_BUILD)/siginfotest.o: userspace/tests/siginfotest/siginfotest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# M5 (MATURITY_PLAN.md): auxiliary-vector (getauxval) test.
$(USER_BUILD)/auxvtest.o: userspace/tests/auxvtest/auxvtest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# LX_COMPAT L1: the lx personality's front door -- a native console
# program whose only job is execve(argv[1]), so the /linux path-prefix
# rule (not this binary) selects the personality.
$(USER_BUILD)/lxrun.o: userspace/apps/lxrun/lxrun.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# M5 (MATURITY_PLAN.md): shared-OFD (fork/dup) + close_range gate.
$(USER_BUILD)/fdsharetest.o: userspace/tests/fdsharetest/fdsharetest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/conformtest.o: userspace/tests/conformtest/conformtest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/insttest.o: userspace/tests/insttest/insttest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@


### RSBR (Rust System Bridge Runtime) — x86-64 edition.
### Rust runtime and system API for AuraLite-OS.

RSBR_DIR  := lib/rsbr
RSBR_LIB  := $(RSBR_DIR)/lib.rs
RSBR_RLIB := $(BUILD_DIR)/librsbr.rlib

$(RSBR_RLIB): $(shell find $(RSBR_DIR) -name '*.rs')
	@mkdir -p $(dir $@)
	$(RUSTC) $(RUSTFLAGS) \
		--edition=2021 \
		--crate-name rsbr \
		--crate-type rlib \
		-o $@ \
		$(RSBR_LIB)
	@echo "[rustc] $@"

### RUST: compile rustes.rs with RSBR
$(USER_BUILD)/rustes.o: userspace/apps/rustes/rustes.rs $(RSBR_RLIB)
	@mkdir -p $(dir $@)
	$(RUSTC) $(RUSTFLAGS) \
		--edition=2021 \
		--crate-type lib \
		--emit obj \
		--extern rsbr=$(RSBR_RLIB) \
		-o $@ $<
	@echo "[rustc] $@"



$(USER_BUILD)/rustes.elf: $(USER_BUILD)/rustes.o $(RSBR_RLIB) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) \
		$(USER_BUILD)/rustes.o \
		$(RSBR_RLIB) \
		$(RUST_CORE_RLIB) \
		$(RUST_COMPILER_BUILTINS_RLIB) \
		-o $@
	@echo "[link] $@"


# ---- cryptotest (INTERNET_PLAN.md N1): in-guest libatls smoke test ----
$(USER_BUILD)/cryptotest.o: userspace/tests/cryptotest/cryptotest.c \
                            lib/libatls/include/atls/atls.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# Explicit link rule: cryptotest additionally pulls in libatls.
$(USER_BUILD)/cryptotest.elf: $(USER_BUILD)/cryptotest.o $(USER_COMMON) \
                              $(LIBATLS) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/cryptotest.o $(USER_COMMON_LNK) \
	      $(LIBATLS) -o $@
	@echo "[link] $@ (libatls)"

# ---- fsbench (FSMODERN_PLAN.md M0): the in-guest filesystem benchmark ----
# The host lane (tests/unit/test_fsbench.c) links the shipped block layer
# against a RAM array, so every MiB/s it prints is RAM-to-RAM.  This binary
# is the lane where the numbers are real: it runs in the guest, through the
# VFS, on an emulated disk.
$(USER_BUILD)/fsbench.o: tools/fsbench/fsbench.c tools/fsbench/clock_math.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/fsbench.elf: $(USER_BUILD)/fsbench.o $(USER_COMMON) \
                           lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/fsbench.o $(USER_COMMON_LNK) -o $@
	@echo "[link] $@"

# ---- sha256sum (SELFHOST_PLAN.md SH7a): in-guest hash tool ----
# The first SH7 C twin (image-tooling-in-C).  It adds no hash implementation:
# it calls the same libatls SHA-256 the TLS stack and cryptotest use, so the
# in-guest build loop has a coreutils-shaped `sha256sum` for its receipts with
# one implementation, tested once.  Host twin is test_sha256sum below.
$(USER_BUILD)/sha256sum.o: tools/selfhost/sha256sum.c \
                            lib/libatls/include/atls/atls.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/sha256sum.elf: $(USER_BUILD)/sha256sum.o $(USER_COMMON) \
                              $(LIBATLS) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/sha256sum.o $(USER_COMMON_LNK) \
	      $(LIBATLS) -o $@
	@echo "[link] $@ (libatls)"

# ---- mkinitrd (SELFHOST_PLAN.md SH7b): in-guest USTAR writer ----
# The SH7b C twin for host `tar`.  Pure freestanding C (stdio/libc only, no
# libatls) writing the exact USTAR layout kernel/fs/initrd.c parses.  The host
# twin test (test_mkinitrd below) #includes this same source with
# MKINITRD_NO_MAIN and proves GNU tar accepts the output and the kernel boots
# it -- "the bytes the guest ships are the bytes under test".
$(USER_BUILD)/mkinitrd.o: tools/selfhost/mkinitrd.c kernel/fs/initrd.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/mkinitrd.elf: $(USER_BUILD)/mkinitrd.o $(USER_COMMON) \
                            lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/mkinitrd.o $(USER_COMMON_LNK) -o $@
	@echo "[link] $@"

# ---- bootoffsets (SELFHOST_PLAN.md SH7c): in-guest boot_info_t offset
# generator/verifier.  Freestanding C over the SAME boot/shared/boot_info.h the
# host generator (tools/gen_boot_offsets.c) uses; computes offsets with
# offsetof() in the guest so the boot-offset header needs no host step.  Host
# twin test: tests/unit/test_bootoffsets_twin.c.
$(USER_BUILD)/bootoffsets.o: tools/selfhost/bootoffsets.c \
                            boot/shared/boot_info.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/bootoffsets.elf: $(USER_BUILD)/bootoffsets.o $(USER_COMMON) \
                              lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/bootoffsets.o $(USER_COMMON_LNK) -o $@
	@echo "[link] $@"

# ---- mkiso (SELFHOST_PLAN.md SH7d): in-guest MBR + GPT + FAT32 ESP writer
# The SH7d C twin for the host mkisoimage_dual.sh + mformat/mcopy + inline
# python3 BPB patch.  Pure freestanding C (stdio/libc only) that lays down the
# whole hybrid disk image the BIOS Stage 2 and OVMF both read.  The host twin
# test (test_mkiso below) #includes this same source with MKISO_NO_MAIN and
# parses the result back (MBR table, GPT CRCs, FAT32 BPB, file round-trip);
# the produced image also boots on SeaBIOS AND OVMF. */
$(USER_BUILD)/mkiso.o: tools/selfhost/mkiso.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/mkiso.elf: $(USER_BUILD)/mkiso.o $(USER_COMMON) \
                         lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/mkiso.o $(USER_COMMON_LNK) -o $@
	@echo "[link] $@"

# ---- x509test (INTERNET_PLAN.md N2): in-guest X.509 gate ----
# The crafted-DER builders are compiled once more, with guest flags, so the
# in-QEMU depth gate runs the identical bytes the host battery uses.
$(USER_BUILD)/x509test.o: userspace/tests/x509test/x509test.c \
                          lib/libatls/include/atls/x509.h tests/atls_test_certs.h \
                          $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/x509_testdata.o: tests/unit/atls_x509_testdata.c \
                               lib/libatls/src/atls_der.h \
                               lib/libatls/include/atls/atls.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -I lib/libatls/src -c $< -o $@

$(USER_BUILD)/x509test.elf: $(USER_BUILD)/x509test.o $(USER_BUILD)/x509_testdata.o \
                            $(USER_COMMON) $(LIBATLS) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/x509test.o $(USER_BUILD)/x509_testdata.o \
	      $(USER_COMMON_LNK) $(LIBATLS) -o $@
	@echo "[link] $@ (libatls)"
# ---- tlstest (INTERNET_PLAN.md N3): in-guest TLS 1.3 handshake gate ----
$(USER_BUILD)/tlstest.o: userspace/tests/tlstest/tlstest.c \
                         lib/libatls/include/atls/tls.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/tlstest.elf: $(USER_BUILD)/tlstest.o $(USER_COMMON) \
                           $(LIBATLS) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/tlstest.o $(USER_COMMON_LNK) \
	      $(LIBATLS) -o $@
	@echo "[link] $@ (libatls)"

# ---- httpx6 (REALINTERNET_PLAN X6): in-guest keep-alive/POST/redirect gate ----
$(USER_BUILD)/httpx6.o: userspace/tests/httpx6/httpx6.c \
                        lib/libahttp/include/ahttp/http.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/httpx6.elf: $(USER_BUILD)/httpx6.o $(USER_BUILD)/ahttp.o \
                          $(USER_COMMON) $(LIBATLS) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/httpx6.o $(USER_BUILD)/ahttp.o \
	      $(USER_COMMON_LNK) $(LIBATLS) -o $@
	@echo "[link] $@ (libahttp + libatls)"

# ---- https6 (REALINTERNET2 Y4): HTTPS-over-IPv6 guest receipt ----
$(USER_BUILD)/https6.o: userspace/tests/https6/https6.c \
                        lib/libahttp/include/ahttp/http.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/https6.elf: $(USER_BUILD)/https6.o $(USER_BUILD)/ahttp.o \
                          $(USER_COMMON) $(LIBATLS) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/https6.o $(USER_BUILD)/ahttp.o \
	      $(USER_COMMON_LNK) $(LIBATLS) -o $@
	@echo "[link] $@ (libahttp + libatls)"

$(USER_BUILD)/elfperm.o: userspace/tests/elfperm/elfperm.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/udptest.o: userspace/tests/udptest/udptest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/timestest.o: userspace/tests/timestest/timestest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/fifolinktest.o: userspace/tests/fifolinktest/fifolinktest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/stackguard.o: userspace/tests/stackguard/stackguard.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/clock.o: userspace/apps/clock/clock.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/guess.o: userspace/demos/guess/guess.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/snake.o: userspace/demos/snake/snake.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/browser.o: userspace/apps/browser/browser.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/selftest.o: userspace/tests/selftest/selftest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/proctest.o: userspace/tests/proctest/proctest.c lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/fdtest.o: userspace/tests/fdtest/fdtest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/p10test.o: userspace/tests/p10test/p10test.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/argv_echo.o: userspace/tests/argv_echo/argv_echo.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/execve_child.o: userspace/tests/execve_child/execve_child.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# RESIDUE2 T1: the SMP-sweep stress gate (O_APPEND / fork-wait / sig_pending).
$(USER_BUILD)/smpstress.o: userspace/tests/smpstress/smpstress.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# RESIDUE2 T4: execvpe/fexecve proof lanes (prototypes without callers prove
# nothing; see the program header).
$(USER_BUILD)/execvetest.o: userspace/tests/execvetest/execvetest.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# RESIDUE2 T2: the RES-16 receipt trigger (device IRQ wakes a hlt-ed AP).
$(USER_BUILD)/irqapwake.o: userspace/tests/irqapwake/irqapwake.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/apm.o: userspace/apps/apm/apm.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/matrix.o: userspace/demos/matrix/matrix.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/life.o: userspace/demos/life/life.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/fetch.o: userspace/demos/fetch/fetch.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/play.o: userspace/apps/play/play.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# ---- GUI applications and libauragui ----
$(USER_BUILD)/auragui.o: lib/libauragui/src/auragui.c lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# ---- libgl (OpenGL) translation units -- see GL_PLAN.md ----
$(USER_BUILD)/glmath.o: lib/libgl/src/glmath.c lib/libgl/include/GL/glmath.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/auraglx.o: lib/libgl/src/auraglx.c lib/libgl/include/GL/auraglx.h \
                         lib/libgl/src/glcontext.h lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glstate.o: lib/libgl/src/glstate.c lib/libgl/src/glcontext.h \
                         lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glmatrix.o: lib/libgl/src/glmatrix.c lib/libgl/src/glcontext.h \
                          lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glimm.o: lib/libgl/src/glimm.c lib/libgl/src/glcontext.h \
                       lib/libgl/src/glvertex.h lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glraster.o: lib/libgl/src/glraster.c lib/libgl/src/glcontext.h \
                          lib/libgl/src/glvertex.h lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glclip.o: lib/libgl/src/glclip.c lib/libgl/src/glcontext.h \
                        lib/libgl/src/glvertex.h lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/gllight.o: lib/libgl/src/gllight.c lib/libgl/src/glcontext.h \
                         lib/libgl/src/glvertex.h lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/gltexture.o: lib/libgl/src/gltexture.c lib/libgl/src/glcontext.h \
                           lib/libgl/src/glvertex.h lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glfrag.o: lib/libgl/src/glfrag.c lib/libgl/src/glcontext.h \
                        lib/libgl/src/glvertex.h lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glarray.o: lib/libgl/src/glarray.c lib/libgl/src/glcontext.h \
                         lib/libgl/src/glvertex.h lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/gllist.o: lib/libgl/src/gllist.c lib/libgl/src/glcontext.h \
                        lib/libgl/src/glvertex.h lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# glu.c is built purely on the public GL API: no glcontext.h dependency.
$(USER_BUILD)/glu.o: lib/libgl/src/glu.c lib/libgl/include/GL/glu.h \
                     lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glbackend.o: lib/libgl/src/glbackend.c lib/libgl/include/GL/glbackend.h \
                           lib/libgl/src/glcontext.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# The VirGL backend shares the kernel's GPU ABI header rather than duplicating
# the struct layouts, so it needs the repository root on the include path.
$(USER_BUILD)/glvirgl.o: lib/libgl/src/glvirgl.c lib/libgl/include/GL/glbackend.h \
                         lib/libgl/src/glcontext.h kernel/gpu/gpu_syscalls.h \
                         drivers/gpu/virgl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -I . -c $< -o $@

# GPU_ACCEL_PLAN H6: the frame oracle.  It sits in libgl rather than in the
# test binary because BOTH lanes need it -- /gltest renders the scene in the
# guest, and the host unit test renders the same scene through the same
# software path -- and because the hash it uses (ksha256) is the kernel's own,
# compiled here for user space.
$(USER_BUILD)/gloracle.o: lib/libgl/src/gloracle.c lib/libgl/src/gloracle.h \
                          kernel/lib/sha256.h lib/libgl/src/glcontext.h \
                          $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -I . -c $< -o $@

$(USER_BUILD)/sha256_user.o: kernel/lib/sha256.c kernel/lib/sha256.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -I . -c $< -o $@

# GPU_ACCEL_PLAN H3: the VirGL packet builders are pure dword encoders, so
# they link into BOTH the kernel driver and libgl.  One definition of the wire
# format in the tree was the G13 lesson; a second copy in glvirgl.c would be
# the drift this rule exists to prevent.
$(USER_BUILD)/virgl_cmd.o: drivers/gpu/virgl_cmd.c drivers/gpu/virgl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -I . -c $< -o $@

$(USER_BUILD)/glfbo.o: lib/libgl/src/glfbo.c lib/libgl/src/glcontext.h \
                       lib/libgl/src/glvertex.h lib/libgl/include/GL/gl.h \
                       $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# The GLSL front end (phase G11a).  It depends on glsl.h and the public GL
# types only -- deliberately not on glcontext.h, so the compiler can be built
# and tested with no rendering context in sight.
$(USER_BUILD)/glsl_%.o: lib/libgl/src/glsl_%.c lib/libgl/src/glsl.h \
                        lib/libgl/include/GL/gl.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# The shader object model and the pipeline seam (phase G11c).  Unlike the
# compiler these DO know about the GL context, so they depend on glcontext.h.
$(USER_BUILD)/glshader.o: lib/libgl/src/glshader.c lib/libgl/src/glcontext.h \
                          lib/libgl/src/glvertex.h lib/libgl/src/glsl.h \
                          $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glshaderpipe.o: lib/libgl/src/glshaderpipe.c lib/libgl/src/glcontext.h \
                              lib/libgl/src/glvertex.h lib/libgl/src/glsl.h \
                              $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# ---- libahttp (N6) ----
$(USER_BUILD)/ahttp.o: lib/libahttp/src/ahttp.c lib/libahttp/include/ahttp/http.h \
                       $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# ---- libatls objects (INTERNET_PLAN.md N1) ----
# One scoped pattern rule instead of eleven copies: every translation unit
# has the same dependency (the public header), and atls_fe.h resolves
# relative to each including file.
$(USER_BUILD)/atls_%.o: lib/libatls/src/atls_%.c \
                        lib/libatls/include/atls/atls.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# ---- GL applications ----
# /gltest reaches into lib/libgl/src for glsl.h: it is libgl's own regression
# suite, and the GLSL front end has no public entry point until phase G11c.
$(USER_BUILD)/gltest.o: userspace/tests/gltest/gltest.c lib/libauragui/include/auragui.h \
                        lib/libgl/src/glsl.h lib/libgl/src/gloracle.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -I lib/libgl/src -c $< -o $@

$(USER_BUILD)/glcube.o: userspace/demos/glcube/glcube.c lib/libauragui/include/auragui.h \
                        lib/libgl/include/GL/gl.h lib/libgl/include/GL/auraglx.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glshade.o: userspace/demos/glshade/glshade.c \
                         lib/libauragui/include/auragui.h \
                         lib/libgl/include/GL/gl.h \
                         lib/libgl/include/GL/auraglx.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glgears.o: userspace/demos/glgears/glgears.c lib/libauragui/include/auragui.h \
                         lib/libgl/include/GL/gl.h lib/libgl/include/GL/glu.h \
                         lib/libgl/include/GL/auraglx.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/glrunner.o: userspace/demos/glrunner/glrunner.c lib/libauragui/include/auragui.h \
                          lib/libgl/include/GL/gl.h lib/libgl/include/GL/glu.h \
                          lib/libgl/include/GL/auraglx.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# Explicit link rule: GL apps additionally pull in libgl.  This overrides the
# generic %.elf pattern rule below for these targets.
$(USER_GL_APPS): $(USER_BUILD)/%.elf: $(USER_BUILD)/%.o $(USER_COMMON) \
                                      $(USER_GUI_OBJ) $(USER_GL_OBJ) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/$*.o $(USER_COMMON_LNK) $(USER_GUI_OBJ) \
	      $(USER_GL_OBJ) -o $@
	@echo "[link] $@ (libgl)"

$(USER_BUILD)/gcalc.o:   userspace/apps/gui-calc/gcalc.c     lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@

### RUST: compile gui apps with RSBR (gterm, gfiles, gedit)
$(USER_BUILD)/gedit.o: userspace/apps/gui-edit/gedit.rs $(RSBR_RLIB)
	@mkdir -p $(dir $@)
	$(RUSTC) $(RUSTFLAGS) \
		--edition=2021 \
		--crate-type lib \
		--emit obj \
		--extern rsbr=$(RSBR_RLIB) \
		-o $@ $<
	@echo "[rustc] $@"

$(USER_BUILD)/gfiles.o: userspace/apps/gui-files/gfiles.rs $(RSBR_RLIB)
	@mkdir -p $(dir $@)
	$(RUSTC) $(RUSTFLAGS) \
		--edition=2021 \
		--crate-type lib \
		--emit obj \
		--extern rsbr=$(RSBR_RLIB) \
		-o $@ $<
	@echo "[rustc] $@"

$(USER_BUILD)/gterm.o: userspace/apps/gui-term/gterm.rs $(RSBR_RLIB)
	@mkdir -p $(dir $@)
	$(RUSTC) $(RUSTFLAGS) \
		--edition=2021 \
		--crate-type lib \
		--emit obj \
		--extern rsbr=$(RSBR_RLIB) \
		-o $@ $<
	@echo "[rustc] $@"


### RUST: link rsbr apps
$(USER_BUILD)/gedit.elf: $(USER_BUILD)/gedit.o $(RSBR_RLIB) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) \
		$(USER_BUILD)/gedit.o \
		$(RSBR_RLIB) \
		$(RUST_CORE_RLIB) \
		$(RUST_COMPILER_BUILTINS_RLIB) \
		-o $@
	@echo "[link] $@"

$(USER_BUILD)/gfiles.elf: $(USER_BUILD)/gfiles.o $(RSBR_RLIB) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) \
		$(USER_BUILD)/gfiles.o \
		$(RSBR_RLIB) \
		$(RUST_CORE_RLIB) \
		$(RUST_COMPILER_BUILTINS_RLIB) \
		-o $@
	@echo "[link] $@"

$(USER_BUILD)/gterm.elf: $(USER_BUILD)/gterm.o $(RSBR_RLIB) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) \
		$(USER_BUILD)/gterm.o \
		$(RSBR_RLIB) \
		$(RUST_CORE_RLIB) \
		$(RUST_COMPILER_BUILTINS_RLIB) \
		-o $@
	@echo "[link] $@"

$(USER_BUILD)/gsysmon.o: userspace/apps/gui-sysmon/gsysmon.c lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/gabout.o:  userspace/apps/gui-about/gabout.c   lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
# issue #16: the RBFI panel.  It is a normal GUI app on purpose -- see
# firmware/rbfi/README.md for why the handoff itself cannot be an app.
$(USER_BUILD)/grbfi.o:   userspace/apps/gui-rbfi/grbfi.c     lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/gweather.o: userspace/apps/gui-weather/gweather.c lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/gtaskmgr.o: userspace/apps/gui-taskmgr/gtaskmgr.c lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/glaunch.o: userspace/apps/gui-launcher/glaunch.c lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/gaudio.o: userspace/apps/gui-audio/gaudio.c lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/gusb.o: userspace/apps/gui-usb/gusb.c lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/gclip.o: userspace/apps/gui-clip/gclip.c lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
# OFFICE_PLAN OF0: the office suite's start centre.  libaodoc is a separate
# object because it is the shared core the Writer/Sheet/Slide binaries will
# link in OF2..OF6, and because tests/unit/test_aodoc_canvas.c grades that
# same object on the host.
$(USER_BUILD)/aodoc.o: userspace/office/libaodoc/aodoc.c \
                       userspace/office/libaodoc/aodoc.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
# OFFICE_PLAN OF1: libaoglyph is the text layer -- BDF/PSF2 loaders, coverage,
# style synthesis, greedy wrap.  Pure C over libaodoc's arena, so
# tests/unit/test_ao_glyph.c compiles this same object on the host.
$(USER_BUILD)/aoglyph.o: userspace/office/libaoglyph/aoglyph.c \
                         userspace/office/libaoglyph/aoglyph.h \
                         userspace/office/libaodoc/aodoc.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@
# OF2: the Writer's document core.  Same objects the host unit tests compile,
# so a bug in the model is caught on the build machine before a guest sees it.
$(USER_BUILD)/aomodel.o: userspace/office/libaodoc/aomodel.c \
                         userspace/office/libaodoc/aomodel.h \
                         userspace/office/libaodoc/aodoc.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@
# OF6: the presentation model and its strict XML codec.
$(USER_BUILD)/aodeck.o: userspace/office/libaodoc/aodeck.c \
                        userspace/office/libaodoc/aodeck.h \
                        userspace/office/libaodoc/aomodel.h \
                        userspace/office/libaodoc/aodoc.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@
$(USER_BUILD)/aoundo.o: userspace/office/libaodoc/aoundo.c \
                        userspace/office/libaodoc/aoundo.h \
                        userspace/office/libaodoc/aomodel.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@
$(USER_BUILD)/aolayout.o: userspace/office/libaodoc/aolayout.c \
                         userspace/office/libaodoc/aolayout.h \
                         userspace/office/libaodoc/aomodel.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@

$(USER_BUILD)/aoio.o: userspace/office/libaodoc/aoio.c \
                      userspace/office/libaodoc/aoio.h \
                      userspace/office/libaodoc/aomodel.h \
                      userspace/office/libaodoc/aoxml.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@
$(USER_BUILD)/aoinflate.o: userspace/office/libaodoc/aoinflate.c \
                           userspace/office/libaodoc/aoinflate.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@
$(USER_BUILD)/aoxml.o: userspace/office/libaodoc/aoxml.c \
                       userspace/office/libaodoc/aoxml.h \
                       userspace/office/libaodoc/aodoc.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@
$(USER_BUILD)/aozip.o: userspace/office/libaodoc/aozip.c \
                       userspace/office/libaodoc/aozip.h \
                       userspace/office/libaodoc/aoinflate.h \
                       userspace/office/libaodoc/aodoc.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@
$(USER_BUILD)/aopackage.o: userspace/office/libaodoc/aopackage.c \
                           userspace/office/libaodoc/aopackage.h \
                           userspace/office/libaodoc/aozip.h \
                           userspace/office/libaodoc/aoio.h \
                           userspace/office/libaodoc/aoxml.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@
$(USER_BUILD)/aoffice.o: userspace/office/office/aoffice.c \
                         userspace/office/libaodoc/aodoc.h \
                         userspace/office/libaodoc/aomodel.h \
                         userspace/office/libaodoc/aoundo.h \
                         userspace/office/libaodoc/aoio.h \
                         userspace/office/libaodoc/aopackage.h \
                         userspace/office/libaodoc/aolayout.h \
                         userspace/office/libaoglyph/aoglyph.h \
                         lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -I userspace/office/libaoglyph -I userspace/apps/gbrowser -c $< -o $@
# OFFICE_PLAN OF4: the Sheet engine, headless.  libaodoc/aocalc is the
# engine; this program is its receipt printer (--eval/--csv/--demo).
# OF8: the .docx bridge, linked into the Writer (and covered on the host by
# tests/unit/test_ao_ooxml.c).
$(USER_BUILD)/aodox.o: userspace/office/libaodoc/aodox.c \
                       userspace/office/libaodoc/aodox.h \
                       userspace/office/libaodoc/aozip.h \
                       userspace/office/libaodoc/aoxml.h \
                       userspace/office/libaodoc/aomodel.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@

# OF8: the .xlsx bridge, linked into the Sheet (and covered on the host by
# tests/unit/test_ao_xlsx.c).  It pulls in the engine too (aocalc.h), because
# a cell is translated through it: a formula crosses as typed input and the
# engine is what turns it into the cached value we write.
$(USER_BUILD)/aoxlsx.o: userspace/office/libaodoc/aoxlsx.c \
                        userspace/office/libaodoc/aoxlsx.h \
                        userspace/office/libaodoc/aocalc.h \
                        userspace/office/libaodoc/aozip.h \
                        userspace/office/libaodoc/aoxml.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@

$(USER_BUILD)/aocalc.o: userspace/office/libaodoc/aocalc.c \
                      userspace/office/libaodoc/aocalc.h \
                      userspace/office/libaodoc/aodoc.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@

$(USER_BUILD)/aogrid.o: userspace/office/libaodoc/aogrid.c \
                      userspace/office/libaodoc/aogrid.h \
                      userspace/office/libaodoc/aocalc.h \
                      userspace/office/libaodoc/aodoc.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@

$(USER_BUILD)/aosheet.o: userspace/office/office/aosheet.c \
                      userspace/office/libaodoc/aocalc.h \
                      userspace/office/libaodoc/aogrid.h \
                      userspace/office/libaodoc/aodoc.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I userspace/office/libaodoc -c $< -o $@

$(USER_BUILD)/aoslide.o: userspace/office/office/aoslide.c \
                        userspace/office/libaodoc/aodeck.h \
                        userspace/office/libaodoc/aolayout.h \
                        userspace/office/libaoglyph/aoglyph.h \
                        userspace/apps/gbrowser/wv_image.h \
                        lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) \
	      -I userspace/office/libaodoc -I userspace/office/libaoglyph \
	      -I userspace/apps/gbrowser -I lib/libauragui/include -c $< -o $@

$(USER_BUILD)/aosheet.elf: $(USER_BUILD)/aosheet.o $(USER_BUILD)/aocalc.o \
                           $(USER_BUILD)/aogrid.o $(USER_BUILD)/aodoc.o \
                           $(USER_BUILD)/aoxlsx.o $(USER_BUILD)/aozip.o \
                           $(USER_BUILD)/aoxml.o $(USER_BUILD)/aoinflate.o \
                           $(USER_COMMON) $(USER_GUI_OBJ) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/aosheet.o $(USER_BUILD)/aocalc.o \
	      $(USER_BUILD)/aogrid.o $(USER_BUILD)/aodoc.o \
	      $(USER_BUILD)/aoxlsx.o $(USER_BUILD)/aozip.o \
	      $(USER_BUILD)/aoxml.o $(USER_BUILD)/aoinflate.o \
	      $(USER_COMMON_LNK) $(USER_GUI_OBJ) -o $@
	@echo "[link] $@"

$(USER_BUILD)/aoslide.elf: $(USER_BUILD)/aoslide.o $(USER_BUILD)/aodeck.o \
                           $(USER_BUILD)/aomodel.o $(USER_BUILD)/aolayout.o \
                           $(USER_BUILD)/aoglyph.o $(USER_BUILD)/aodoc.o \
                           $(USER_BUILD)/aoinflate.o $(USER_BUILD)/wv_inflate.o \
                           $(USER_BUILD)/wv_image.o \
                           $(USER_COMMON) $(USER_GUI_OBJ) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/aoslide.o $(USER_BUILD)/aodeck.o \
	      $(USER_BUILD)/aomodel.o $(USER_BUILD)/aolayout.o \
	      $(USER_BUILD)/aoglyph.o $(USER_BUILD)/aodoc.o \
	      $(USER_BUILD)/aoinflate.o $(USER_BUILD)/wv_inflate.o \
	      $(USER_BUILD)/wv_image.o $(USER_COMMON_LNK) $(USER_GUI_OBJ) -o $@
	@echo "[link] $@"

$(USER_BUILD)/aoffice.elf: $(USER_BUILD)/aoffice.o $(USER_BUILD)/aodoc.o \
                           $(USER_BUILD)/aoglyph.o $(USER_BUILD)/aomodel.o \
                           $(USER_BUILD)/aoundo.o $(USER_BUILD)/aoio.o \
                           $(USER_BUILD)/aopackage.o $(USER_BUILD)/aozip.o \
                           $(USER_BUILD)/aoxml.o $(USER_BUILD)/aolayout.o \
                           $(USER_BUILD)/aodox.o \
                           $(USER_BUILD)/aoinflate.o $(USER_BUILD)/wv_inflate.o \
                           $(USER_BUILD)/wv_image.o \
                           $(USER_COMMON) $(USER_GUI_OBJ) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/aoffice.o $(USER_BUILD)/aodoc.o \
	      $(USER_BUILD)/aoglyph.o $(USER_BUILD)/aomodel.o \
	      $(USER_BUILD)/aoundo.o $(USER_BUILD)/aoio.o \
	      $(USER_BUILD)/aopackage.o $(USER_BUILD)/aozip.o \
	      $(USER_BUILD)/aoxml.o $(USER_BUILD)/aolayout.o \
	      $(USER_BUILD)/aodox.o \
	      $(USER_BUILD)/aoinflate.o $(USER_BUILD)/wv_inflate.o \
	      $(USER_BUILD)/wv_image.o $(USER_COMMON_LNK) $(USER_GUI_OBJ) -o $@
	@echo "[link] $@"

$(USER_BUILD)/gbrowser.o: userspace/apps/gbrowser/gbrowser.c lib/libauragui/include/auragui.h \
                         userspace/apps/gbrowser/wv_html.h userspace/apps/gbrowser/wv_dom.h \
                         userspace/apps/gbrowser/wv_image.h userspace/apps/gbrowser/wv_paint.h \
                         lib/libahttp/include/ahttp/http.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/wv_html.o: userspace/apps/gbrowser/wv_html.c userspace/apps/gbrowser/wv_html.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/wv_dom.o: userspace/apps/gbrowser/wv_dom.c userspace/apps/gbrowser/wv_dom.h \
                        userspace/apps/gbrowser/wv_html.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/wv_layout.o: userspace/apps/gbrowser/wv_layout.c userspace/apps/gbrowser/wv_layout.h \
                          userspace/apps/gbrowser/wv_dom.h userspace/apps/gbrowser/wv_html.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/wv_paint.o: userspace/apps/gbrowser/wv_paint.c userspace/apps/gbrowser/wv_paint.h \
                          userspace/apps/gbrowser/wv_layout.h \
                          drivers/framebuffer/psf2_default_font.inc \
                          userspace/apps/gbrowser/wv_cp1251_font.inc
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/wv_css.o: userspace/apps/gbrowser/wv_css.c userspace/apps/gbrowser/wv_css.h \
                        userspace/apps/gbrowser/wv_dom.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/wv_url.o: userspace/apps/gbrowser/wv_url.c userspace/apps/gbrowser/wv_url.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/wv_http.o: userspace/apps/gbrowser/wv_http.c userspace/apps/gbrowser/wv_http.h \
                         userspace/apps/gbrowser/wv_url.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/wv_canvas.o: userspace/apps/gbrowser/wv_canvas.c userspace/apps/gbrowser/wv_canvas.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -I lib/libgl/include -c $< -o $@
$(USER_BUILD)/wv_inflate.o: userspace/apps/gbrowser/wv_inflate.c \
                            userspace/apps/gbrowser/wv_inflate.h \
                            userspace/office/libaodoc/aoinflate.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/wv_image.o: userspace/apps/gbrowser/wv_image.c userspace/apps/gbrowser/wv_image.h \
                          userspace/apps/gbrowser/wv_inflate.h
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# gbrowser links the tokeniser + DOM builder + layout + painter + css; the
# generic %.elf pattern rule does not know about them, so give explicit
# prerequisites.
$(USER_BUILD)/gbrowser.elf: $(USER_BUILD)/gbrowser.o $(USER_BUILD)/wv_html.o \
                           $(USER_BUILD)/wv_dom.o $(USER_BUILD)/wv_layout.o \
                           $(USER_BUILD)/wv_paint.o $(USER_BUILD)/wv_css.o \
                           $(USER_BUILD)/wv_url.o $(USER_BUILD)/wv_http.o \
                           $(USER_BUILD)/wv_canvas.o \
                           $(USER_BUILD)/aoinflate.o $(USER_BUILD)/wv_inflate.o \
                           $(USER_BUILD)/wv_image.o $(USER_BUILD)/ahttp.o \
                           $(USER_COMMON) $(USER_GUI_OBJ) $(USER_GL_OBJ) \
                           $(LIBATLS) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/gbrowser.o $(USER_BUILD)/wv_html.o \
	      $(USER_BUILD)/wv_dom.o $(USER_BUILD)/wv_layout.o \
	      $(USER_BUILD)/wv_paint.o $(USER_BUILD)/wv_css.o \
	      $(USER_BUILD)/wv_url.o $(USER_BUILD)/wv_http.o \
	      $(USER_BUILD)/wv_canvas.o \
	      $(USER_BUILD)/aoinflate.o $(USER_BUILD)/wv_inflate.o \
	      $(USER_BUILD)/wv_image.o $(USER_BUILD)/ahttp.o \
	      $(USER_COMMON_LNK) $(USER_GUI_OBJ) $(USER_GL_OBJ) $(LIBATLS) -o $@
	@echo "[link] $@ (wv_* + images + libgl canvas + libahttp/libatls https X6)"
$(USER_BUILD)/gtheme.o: userspace/apps/gui-theme/theme.c lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@); $(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/hello.o: userspace/apps/hello/hello.c lib/libc/include/unistd.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/init.o: userspace/system/init/init.c \
                 userspace/system/init/sh_expand.h \
                 userspace/system/init/sh_parse.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/libc.o: lib/libc/src/libc.c lib/libc/include/unistd.h lib/libc/include/string.h \
                       lib/libc/include/stdio.h lib/libc/include/stdlib.h lib/libc/include/errno.h \
                       lib/libc/include/ctype.h lib/libc/include/math.h lib/libc/include/limits.h \
                       lib/libc/include/stdbool.h lib/libc/include/assert.h lib/libc/include/signal.h \
                       lib/libc/include/sys/uio.h lib/libc/include/fcntl.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/malloc.o: lib/libc/src/malloc.c lib/libc/include/stdlib.h lib/libc/include/unistd.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# Generic rule for the extra libc translation units in lib/libc/src/*.c.
$(USER_BUILD)/%.o: lib/libc/src/%.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

# The pthread runtime lives in a sub-directory.
$(USER_BUILD)/pthread.o: lib/libc/src/pthread/pthread.c lib/libc/include/pthread.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/rwlock.o: lib/libc/src/pthread/rwlock.c lib/libc/include/pthread.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/barrier.o: lib/libc/src/pthread/barrier.c lib/libc/include/pthread.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/spin.o: lib/libc/src/pthread/spin.c lib/libc/include/pthread.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/crt0.o: lib/libc/crt/crt0.asm
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

$(USER_BUILD)/syscall.o: lib/libc/src/syscall.asm
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

$(USER_BUILD)/sigreturn.o: lib/libc/crt/sigreturn.asm
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

$(USER_BUILD)/setjmp.o: lib/libc/crt/setjmp.asm
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

$(USER_BUILD)/compat.o: lib/libc/src/compat.c lib/libc/include/strings.h lib/libc/include/wctype.h \
                         lib/libc/include/inttypes.h lib/libc/include/setjmp.h lib/libc/include/threads.h \
                         lib/libc/include/uchar.h lib/libc/include/fenv.h lib/libc/include/complex.h
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@

$(INIT_ELF): $(USER_BUILD)/init.o $(USER_COMMON) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/init.o $(USER_COMMON_LNK) -o $@
	@echo "[link] $(INIT_ELF)"

$(HELLO_ELF): $(USER_BUILD)/hello.o $(USER_COMMON) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/hello.o $(USER_COMMON_LNK) -o $@
	@echo "[link] $(HELLO_ELF)"

# Embed init.elf into the kernel as a C array.  SH5d uses the same portable
# generator in-guest, so no Python-only binary emitter remains in this path.
$(BUILD_DIR)/gen_user_binary: tools/gen_user_binary.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 $< -o $@

$(USER_BIN_H): $(INIT_ELF) $(BUILD_DIR)/gen_user_binary
	@mkdir -p $(dir $@)
	$(BUILD_DIR)/gen_user_binary $(INIT_ELF) $@ init_bin

# user.c includes the generated init_bin.h; ensure it exists first.
$(BUILD_DIR)/kernel/proc/user.o: $(USER_BIN_H)

USB_IMAGE   := $(BUILD_DIR)/usb.img

# ---- BL6: UEFI bootloader (BOOTX64.EFI) -----------------------------------
# Freestanding C compiled for the Windows x64 ABI (RCX/RDX/... calling
# convention that UEFI uses), linked as PE32+ via ld.lld's pei output.
UEFI_DIR     := boot/uefi
EFI_BIN      := $(BUILD_DIR)/boot/BOOTX64.EFI
UEFI_CC      := $(CC) --target=x86_64-unknown-windows
UEFI_CFLAGS  := -ffreestanding -fno-stack-protector -fshort-wchar \
                -mno-red-zone -Wall -Wextra -O2 -I .
UEFI_SRCS    := $(UEFI_DIR)/efi_main.c \
                $(UEFI_DIR)/efi_paging.c \
                $(UEFI_DIR)/efi_elf.c \
                $(UEFI_DIR)/efi_acpi.c
UEFI_OBJS    := $(patsubst %.c,$(BUILD_DIR)/%.o,$(UEFI_SRCS))
UEFI_LD      := $(UEFI_DIR)/bootloader.ld

.PHONY: efi
efi: $(EFI_BIN)

$(BUILD_DIR)/$(UEFI_DIR)/%.o: $(UEFI_DIR)/%.c
	@mkdir -p $(dir $@)
	$(UEFI_CC) $(UEFI_CFLAGS) -c $< -o $@

$(EFI_BIN): $(UEFI_OBJS)
	@mkdir -p $(dir $@)
	lld-link -subsystem:efi_application \
	         -entry:efi_main \
	         -nodefaultlib \
	         -dll \
	         -out:$@ \
	         $(UEFI_OBJS)
	@printf "  [efi] %-40s %d bytes\n" $@ $$(wc -c < $@)

# ---- BL5: BIOS-only ISO built with our custom bootloader.
# Produces a hybrid MBR image that boots on QEMU (`-drive if=ide`) and
# on real hardware via USB stick (`dd if=... of=/dev/sdX`).  Legacy
# CD-ROM (`-cdrom`) boot is out of scope -- BL7 adds a dual-boot ISO
# that supports both.
BIOS_ISO_IMAGE := $(BUILD_DIR)/auralite-bios.iso

.PHONY: iso-bios
iso-bios: deps-check kernel $(MBR_BIN) $(STAGE2_BIN)
	@bash tools/mkisoimage_bios.sh $(KERNEL_ELF) $(BIOS_ISO_IMAGE)

# ---- BL7: dual-boot ISO combining BIOS + UEFI on one file -----------------
# The resulting image boots on legacy BIOS (SeaBIOS reads the hybrid
# MBR and runs Stage 2) AND on UEFI (OVMF walks the GPT to find the
# ESP and runs BOOTX64.EFI).  Both paths share the same KERNEL.ELF
# stored in the FAT32 partition at LBA 256.
DUAL_ISO_IMAGE := $(BUILD_DIR)/auralite-dual.iso

# Size of the FAT32 ESP inside the hybrid image, in MiB.  The final image is
# ESP_MB + 1 MiB (the extra MiB holds the MBR, Stage 2 and the GPT areas).
# The FAT32 floor is >65525 data clusters (below that OVMF rejects the
# volume as FAT16); 48 MiB was the smallest size clearing it while fitting
# kernel + initrd, each stored twice for the BIOS and UEFI lookup paths.
# The self-hosting closure outgrew 48: with /bin/tcc + /src staged, the
# initrd is ~20 MiB, and 2x(20 MiB initrd + ~4 MiB kernel) + the kernel32
# twin no longer fit.  80 MiB keeps the whole 32 MiB initrd slot storable
# twice (2x32 + kernels + EFI < 80) at any initrd size the BIOS loader
# still accepts.  Override for a roomier image:  make iso ESP_MB=256
ESP_MB ?= 80
export ESP_MB

.PHONY: iso-dual
# SH7d: the hybrid image is assembled by the C mkiso (same source as the
# guest /bin/mkiso), not the host mformat/mcopy + python mkisoimage_dual.sh.
iso-dual: deps-check kernel kernel32 $(BUILD_DIR)/initrd.tar $(MBR_DUAL_BIN) $(STAGE2_BIN) $(EFI_BIN) $(MKISO_HOST)
	@ESP_MB=$(ESP_MB) $(MKISO_HOST) --esp-mb $(ESP_MB) \
	    --mbr $(MBR_DUAL_BIN) --stage2 $(STAGE2_BIN) \
	    --kernel $(KERNEL_ELF) --efi $(EFI_BIN) \
	    --initrd $(BUILD_DIR)/initrd.tar --kernel32 $(BUILD_DIR)/kernel32.elf \
	    $(DUAL_ISO_IMAGE)

# ---- RBFI (issue #16): the optional raw-firmware boot path ---------------
# RBFI replaces the platform BIOS entirely: it does chipset bring-up, builds
# a 2 MiB identity page and runs the first 192 KiB of a USB image at 1 MiB.
# firmware/rbfi/rbfi_stage2.asm is the adapter that turns that into the
# boot_info_t contract kernel/arch/x86_64/boot.asm documents.
#
# This path is OPT-IN in three ways, all of them deliberate:
#   * make iso does NOT build it -- `iso` is unchanged;
#   * there is no QEMU target, because RBFI cannot run under QEMU (it drives
#     a real LGA-1150/1155 PCH; measured, see docs/rbfi.md);
#   * the only way to reach it is `make rbfi-image` plus a board told to
#     boot the stick.
RBFI_DIR        := $(BUILD_DIR)/rbfi
RBFI_ROM        := firmware/rbfi/RBFI_x86.nas
RBFI_STAGE_SRC  := firmware/rbfi/rbfi_stage2.asm
RBFI_STAGE_BIN  := $(RBFI_DIR)/rbfi_stage2.bin
RBFI_ROM_BIN    := $(RBFI_DIR)/RBFI.bin
RBFI_IMAGE      := $(BUILD_DIR)/auralite.rbfi

.PHONY: rbfi-rom rbfi-stage rbfi-image rbfi-check

# The vendored ROM does not assemble upstream (three defects, patched in the
# vendored copy and re-derived by tools/check_rbfi.py); this target is what
# proves the vendored copy is still coherent.
rbfi-rom: $(RBFI_ROM_BIN)

$(RBFI_ROM_BIN): $(RBFI_ROM)
	@mkdir -p $(dir $@)
	@nasm -f bin $< -o $@
	@printf "  [rbfi] %-38s %d bytes\n" $@ $$(stat -c%s $@)

rbfi-stage: $(RBFI_STAGE_BIN)

$(RBFI_STAGE_BIN): $(RBFI_STAGE_SRC) $(BOOT_OFFSETS_INC)
	@mkdir -p $(dir $@)
	@nasm -f bin -i $(BUILD_DIR)/ $< -o $@
	@sz=$$(stat -c%s $@); \
	 if [ "$$sz" -ne 196608 ]; then \
	   echo "[rbfi] FATAL: $@ is $$sz bytes, RBFI copies exactly 196608"; \
	   exit 1; \
	 fi
	@printf "  [rbfi] %-38s %d bytes\n" $@ 196608

# The image a USB stick gets: stage at LBA 0 (RBFI copies 192 KiB from there
# to 1 MiB), then the header + kernel ELF + initrd that the stage reads.
rbfi-image: $(RBFI_STAGE_BIN) kernel $(BUILD_DIR)/initrd.tar tools/mkrbfi.py
	@python3 tools/mkrbfi.py --kernel $(KERNEL_ELF) \
	    --initrd $(BUILD_DIR)/initrd.tar --stage $(RBFI_STAGE_BIN) \
	    --embed-stage --out $(RBFI_IMAGE)
	@echo "[rbfi] write this to a USB stick, then select it at reset:"
	@echo "[rbfi]   sudo dd if=$(RBFI_IMAGE) of=/dev/sdX bs=1M conv=fsync"

# The machine-checkable half of the integration (see tools/check_rbfi.py).
rbfi-check:
	@python3 tools/check_rbfi.py --check

# ---- BL8: `make iso` uses the custom dual-boot loader ---------------------
.PHONY: iso
iso: iso-dual
	@# Keep the historical build/auralite.iso path as the canonical local
	@# artefact.  The integration tests and run/debug targets consume it.
	@cp "$(DUAL_ISO_IMAGE)" "$(ISO_IMAGE)"
	@mkdir -p release
	@cp $(ISO_IMAGE) release/auralite.iso
	@cp $(BUILD_DIR)/kernel.elf release/kernel.elf
	@[ -f $(BUILD_DIR)/initrd.tar ] && cp $(BUILD_DIR)/initrd.tar release/initrd.tar || true
	@cd release && sha256sum auralite.iso kernel.elf $$( [ -f initrd.tar ] && echo initrd.tar) \
	    > SHA256SUMS
	@# The sums stay in release/.  Copying them over the git-tracked root
	@# SHA256SUMS dirtied the work tree on every build, and that file never
	@# matched a local build anyway (kernel.elf embeds __DATE__/__TIME__).
	@echo "[release] Wrote ISO, kernel.elf$$([ -f release/initrd.tar ] && echo ', initrd.tar'), and SHA256SUMS to 'release/' folder"

usb: iso
	@cp "$(ISO_IMAGE)" "$(USB_IMAGE)"
	@echo "[usb] wrote $(USB_IMAGE) ($(shell du -h $(USB_IMAGE) | cut -f1))"
	@echo "[usb] Boot: qemu-system-x86_64 -drive file=$(USB_IMAGE),format=raw -m 512M -serial stdio"
	@echo "[usb] Or write to USB: sudo dd if=$(USB_IMAGE) of=/dev/sdX bs=4M"

# Generate host-VM launcher/configuration files for desktop hypervisors.
# VirtualBox uses Intel PRO/1000 MT Desktop (82540EM); VMware uses e1000
# (usually 82545EM). Both IDs are accepted by the kernel e1000 driver.
vbox: iso
	@bash tools/mkvbox.sh $(ISO_IMAGE)

vmware: iso
	@bash tools/mkvmware.sh $(ISO_IMAGE)

vm-configs: vbox vmware

# Build the initrd (USTAR tarball of userspace binaries).
# ============================================================================
# SELFHOST_PLAN.md SH1 -- guest TinyCC toolchain (D8: tcc sources are
# FETCHED by `make selfhost-deps`, never vendored; the repo ships only
# AuraLite glue: tools/selfhost/tcc_glue.c and this wiring).
#
#   make selfhost-deps   fetch TinyCC (mob) into build/selfhost/tcc-src
#   make selfhost-tcc    build the guest tcc ELF + guest libtcc1.a
#
# The toolchain is OPTIONAL for a normal build: `make iso` stages it into
# the initrd only when the fetched source is present, so offline/CI builds
# are unchanged.  The self-host integration cases skip with a printed note
# when it is absent; wiring them into CI lands in SH9.
# ============================================================================
SELFHOST_DIR     := $(BUILD_DIR)/selfhost
SELFHOST_SRC     := $(SELFHOST_DIR)/tcc-src
# Pinned upstream commit (TinyCC 'mob' branch, 0.9.28rc).  Fetching by
# commit instead of '--branch mob' means a later push to the branch can
# never silently change the guest toolchain.  Bump deliberately.
SELFHOST_TCC_REPO   := https://github.com/TinyCC/tinycc.git
SELFHOST_TCC_COMMIT := 43c7708b85681a2fd4451c8a541af4494a8919b2
SELFHOST_OBJDIR  := $(SELFHOST_DIR)/obj
SELFHOST_TCC     := $(SELFHOST_DIR)/tcc.elf
SELFHOST_LIBTCC1 := $(SELFHOST_DIR)/libtcc1.a
# SH5d stages this complete source closure into the initrd.  Listing EVERY
# staged input (not merely kernel/) as a make prerequisite prevents a stale
# bootstrap image from claiming an in-guest build while compiling yesterday's
# libc/tool/header source.  The fetched tcc include tree is optional, just as
# the guest tcc itself is; suppress find's harmless absent-bootstrap warning.
SELFHOST_KERNEL_STAGE := $(shell find kernel drivers boot w32 \
                                      lib/libc/include lib/libc/src -type f) \
                         $(shell find $(SELFHOST_SRC)/include -type f 2>/dev/null) \
                         kernel.ld lib/libc/user.ld \
                         tools/mini-asm/mini-asm.c tools/aulink/aulink.c \
                         tools/shmake/shmake.c \
                         tools/selfhost/sh8_closure.sh \
                         tools/selfhost/gen_kernel_build.sh \
                         tools/selfhost/tcc_crt0.s tools/selfhost/tcc_builtins.c \
                         tools/selfhost/tcc_closure_runtime.c \
                         tools/selfhost/stdint.h tools/selfhost/hello.c \
                         tools/selfhost/userland_ok.c \
                         userspace/apps/sysinfo/sysinfo.c userspace/apps/editor/editor.c \
                         tools/gen_asm_offsets.c tools/gen_user_binary.c \
                         tools/gen_ap_trampoline_inc.c
# tccrun.c is deliberately excluded: -run is unsupported on AuraLite, and
# tools/selfhost/tcc_glue.c stubs tcc_run()/tcc_run_free().  tcctools.c is
# #included by tcc.c upstream, so it is not a separate object either.
SELFHOST_TCC_SRCS := tcc.c libtcc.c tccpp.c tccgen.c tccdbg.c tccelf.c \
                     tccasm.c x86_64-gen.c x86_64-link.c i386-asm.c
SELFHOST_TCC_OBJS := $(addprefix $(SELFHOST_OBJDIR)/,$(SELFHOST_TCC_SRCS:.c=.o)) \
                     $(SELFHOST_OBJDIR)/tcc_glue.o

SELFHOST_TCC_CFLAGS := --target=x86_64-elf -std=gnu11 -ffreestanding \
    -fno-stack-protector -fno-pie -fno-pic -O2 -g \
    -I $(SELFHOST_SRC) -I lib/libc/include \
    -DONE_SOURCE=0 -DCONFIG_TCC_STATIC \
    -Wall -Wno-unused-parameter -Wno-unused-function -Wno-unused-variable \
    -Wno-sign-compare -Wno-pointer-sign -Wno-unknown-pragmas \
    -Wno-deprecated-non-prototype

.PHONY: selfhost-deps selfhost-tcc
selfhost-deps:
	@if [ -d $(SELFHOST_SRC)/.git ] || [ -d $(SELFHOST_SRC) ]; then \
	    echo "[selfhost] tcc source already present at $(SELFHOST_SRC)"; \
	else \
	    echo "[selfhost] fetching TinyCC $(SELFHOST_TCC_COMMIT) (mob) -> $(SELFHOST_SRC)"; \
	    if ! { mkdir -p $(SELFHOST_SRC) && git -C $(SELFHOST_SRC) init -q \
	           && git -C $(SELFHOST_SRC) remote add origin $(SELFHOST_TCC_REPO) \
	           && git -C $(SELFHOST_SRC) fetch -q --depth 1 origin $(SELFHOST_TCC_COMMIT) \
	           && git -C $(SELFHOST_SRC) checkout -q FETCH_HEAD; }; then \
	        rm -rf $(SELFHOST_SRC); \
	        echo "[selfhost] FAILED to fetch TinyCC $(SELFHOST_TCC_COMMIT)" >&2; exit 1; \
	    fi; \
	fi
	@cd $(SELFHOST_SRC) && if [ ! -f config.h ] || ! grep -q 'CONFIG_TCCDIR "/apps/tcc"' config.h; then \
	    echo '[selfhost] generating minimal config.h for guest build'; \
	    printf '%s\n' '#define TCC_VERSION "0.9.28rc"' '#define TCC_TARGET_X86_64 1' '#define CONFIG_TCCDIR "/apps/tcc"' '#define CONFIG_TCC_PREDEFS 1' '#define CONFIG_TCC_CRTPREFIX "/usr/lib/x86_64-linux-gnu"' '#define CONFIG_TCC_LIBPATHS "/usr/lib/x86_64-linux-gnu:/usr/lib"' '#define CONFIG_TRIPLET "x86_64-linux-gnu"' '#define CONFIG_OS_RELEASE "Linux"' > config.h; \
	fi
	@cd $(SELFHOST_SRC) && if [ ! -f tccdefs_.h ]; then \
	    echo '[selfhost] generating tccdefs_.h'; \
	    $(HOST_CC) -DC2STR conftest.c -o c2str && ./c2str include/tccdefs.h tccdefs_.h && rm -f c2str; \
	fi
	@echo "[selfhost] tcc source ready: $$(cd $(SELFHOST_SRC) && cat VERSION) @ $$(git -C $(SELFHOST_SRC) rev-parse --short HEAD 2>/dev/null || echo n/a)"

# SH5a: a HOST tcc built from the same mob source the guest toolchain uses
# (in a private copy, so ./configure can never poison the guest tree).  The
# spike kernel and the SH5 host gates compile with this binary; the guest
# builds tcc itself from $(SELFHOST_SRC) at runtime.
SELFHOST_HOST_SRC := $(BUILD_DIR)/selfhost/host-tcc-src
SELFHOST_HOST_TCC := $(BUILD_DIR)/selfhost/host-tcc-src/tcc

.PHONY: selfhost-host-tcc
selfhost-host-tcc: $(SELFHOST_HOST_TCC)

$(SELFHOST_HOST_TCC): | selfhost-deps
	@if [ ! -d $(SELFHOST_HOST_SRC) ]; then \
	    echo "[selfhost] copying tcc source for the host build -> $(SELFHOST_HOST_SRC)"; \
	    cp -r $(SELFHOST_SRC) $(SELFHOST_HOST_SRC); \
	fi
	@cd $(SELFHOST_HOST_SRC) && \
	    ./configure --cc=gcc >/dev/null 2>&1 && \
	    $(MAKE) -j4 >/dev/null 2>&1 && \
	    test -x ./tcc
	@echo "  [selfhost] host tcc: $(SELFHOST_HOST_TCC) ($$($(SELFHOST_HOST_TCC) -v 2>&1 | head -1))"

$(SELFHOST_OBJDIR)/%.o: $(SELFHOST_SRC)/%.c | selfhost-deps
	@mkdir -p $(SELFHOST_OBJDIR)
	$(CC) $(SELFHOST_TCC_CFLAGS) -c $< -o $@
	@echo "  [selfhost] $@"

$(SELFHOST_OBJDIR)/tcc_glue.o: tools/selfhost/tcc_glue.c | selfhost-deps
	@mkdir -p $(SELFHOST_OBJDIR)
	$(CC) $(SELFHOST_TCC_CFLAGS) -c $< -o $@
	@echo "  [selfhost] $@"

$(SELFHOST_TCC): $(SELFHOST_TCC_OBJS) $(LIBAURAC) $(USER_BUILD)/crt0.o lib/libc/user.ld
	$(LD) -m elf_x86_64 -nostdlib -static -T lib/libc/user.ld \
	    -z max-page-size=4096 --gc-sections \
	    $(USER_BUILD)/crt0.o $(SELFHOST_TCC_OBJS) \
	    --whole-archive $(LIBAURAC) --no-whole-archive -o $@
	@echo "  [selfhost] $@"

# Guest libtcc1.a: the x86_64 runtime tcc links into the programs it builds
# (64-bit div/mod helpers, va_list save area, alloca, __dso_handle, ...).
# alloca-bt.o / bcheck / bt-* / runmain / tcov are backtrace/check/-run
# support this tree does not build.
SELFHOST_LIB1_OBJS := libtcc1.o stdatomic.o atomic.o builtin.o alloca.o va_list.o dsohandle.o
$(SELFHOST_LIBTCC1): $(addprefix $(SELFHOST_OBJDIR)/lib1/,$(SELFHOST_LIB1_OBJS))
	$(AR) rcs $@ $(addprefix $(SELFHOST_OBJDIR)/lib1/,$(SELFHOST_LIB1_OBJS))
	@echo "  [selfhost] $@"

$(SELFHOST_OBJDIR)/lib1/%.o: $(SELFHOST_SRC)/lib/%.c | selfhost-deps
	@mkdir -p $(SELFHOST_OBJDIR)/lib1
	$(CC) $(SELFHOST_TCC_CFLAGS) -c $< -o $@
	@echo "  [selfhost] $@"

$(SELFHOST_OBJDIR)/lib1/alloca.o: $(SELFHOST_SRC)/lib/alloca.S | selfhost-deps
	@mkdir -p $(SELFHOST_OBJDIR)/lib1
	$(CC) $(SELFHOST_TCC_CFLAGS) -c $< -o $@
	@echo "  [selfhost] $@"

$(SELFHOST_OBJDIR)/lib1/atomic.o: $(SELFHOST_SRC)/lib/atomic.S | selfhost-deps
	@mkdir -p $(SELFHOST_OBJDIR)/lib1
	$(CC) $(SELFHOST_TCC_CFLAGS) -c $< -o $@
	@echo "  [selfhost] $@"

selfhost-tcc: $(SELFHOST_TCC) $(SELFHOST_LIBTCC1)
	@echo "[selfhost] guest toolchain ready: $(SELFHOST_TCC) + $(SELFHOST_LIBTCC1)"

# SELFHOST SH5c: the x86_64 kernel, built by the self-host toolchain on the
# host (tcc compiles the C, mini-asm assembles the .asm, aulink links with
# the real kernel.ld; libtcc1 contributes the runtime helpers tcc's codegen
# calls).  Produces build/selfhost/kernel-tcc.elf (+ .iso with --iso) and
# prints the flag-delta measurements.  Gate: tests/unit/test_sh5c_kernel_tcc.sh
# (link + audits + layout parities); boot smoke:
# tests/integration/cases/test_selfhost_kernel_tcc.sh.  Requires
# selfhost-deps + selfhost-tcc + selfhost-host-tcc.
.PHONY: selfhost-kernel-tcc
selfhost-kernel-tcc:
	@bash tools/selfhost/build_kernel_tcc.sh $(EXTRA_SH5C_ARGS)

# SELFHOST SH3: aulink -- the self-host ELF linker (no ld.lld in-guest).
AULINK_DIR := tools/aulink
AULINK_SRC := $(AULINK_DIR)/aulink.c
AULINK_HOST := $(BUILD_DIR)/aulink
AULINK_GUEST := $(BUILD_DIR)/selfhost/aulink.elf
$(AULINK_HOST): $(AULINK_SRC)
	@mkdir -p $(dir $@)
	cc -std=c99 -O2 -o $@ $<
	@echo "  [aulink] $@"
$(AULINK_GUEST): $(AULINK_SRC) $(LIBAURAC) $(USER_BUILD)/crt0.o lib/libc/user.ld | selfhost-deps
	@mkdir -p $(dir $@) $(SELFHOST_OBJDIR)/aulink
	$(CC) --target=x86_64-elf -std=gnu11 -ffreestanding -fno-stack-protector -fno-pie -fno-pic -O2 -g -I lib/libc/include -c $< -o $(SELFHOST_OBJDIR)/aulink/aulink.o
	$(LD) -m elf_x86_64 -nostdlib -static -T lib/libc/user.ld -z max-page-size=4096 --gc-sections $(USER_BUILD)/crt0.o $(SELFHOST_OBJDIR)/aulink/aulink.o --whole-archive $(LIBAURAC) --no-whole-archive -o $@
	@echo "  [selfhost] $@"
.PHONY: selfhost-aulink
selfhost-aulink: $(AULINK_HOST) $(AULINK_GUEST)
	@echo "[selfhost] aulink ready: $(AULINK_HOST) + $(AULINK_GUEST)"

# SELFHOST SH6e: shmake -- POSIX-subset make (rules, vars, .PHONY, timestamps).
# Guest ELF is a normal user program so the SH6e gate never skips (no tcc fetch).
# Host binary is compiled by tests/unit/test_shmake.sh; the rule below is for
# `make build/shmake` and the test-unit script.
SHMAKE_SRC   := tools/shmake/shmake.c
SHMAKE_HOST  := $(BUILD_DIR)/shmake
SHMAKE_ELF   := $(USER_BUILD)/shmake.elf
SH6E_STAMP_ELF := $(USER_BUILD)/sh6e_stamp.elf
$(SHMAKE_HOST): $(SHMAKE_SRC)
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c99 -Wall -Wextra -Werror -O2 -o $@ $<
	@echo "  [shmake] $@"
$(USER_BUILD)/shmake.o: $(SHMAKE_SRC) $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(SHMAKE_ELF): $(USER_BUILD)/shmake.o $(USER_COMMON) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/shmake.o $(USER_COMMON_LNK) -o $@
	@echo "[link] $(SHMAKE_ELF)"
$(USER_BUILD)/sh6e_stamp.o: tools/selfhost/sh6e_stamp.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(SH6E_STAMP_ELF): $(USER_BUILD)/sh6e_stamp.o $(USER_COMMON) lib/libc/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) $(USER_BUILD)/sh6e_stamp.o $(USER_COMMON_LNK) -o $@
	@echo "[link] $(SH6E_STAMP_ELF)"

# OFFICE_PLAN OF1: the bitmap faces are data the initrd ships, so the
# initrd rule depends on them by name.  Without this, editing a .bdf
# rebuilt nothing and the image kept the previous staging of it.
OFFICE_FONTS := userspace/office/fonts/ao_sans_11.bdf \
                userspace/office/fonts/ao_mono_16.bdf

INITRD_DIR := $(USER_BUILD)/initrd_root
# ---- The runtime filesystem layout (FSLAYOUT_PLAN phase F3) ----
#
#   /bin    core system programs
#   /apps   applications
#   /demos  demonstrations
#   /tests  test programs
#   /pkg    package archives (apm's sources)
#   /opt    installed packages -- a tmpfs mount, not shipped here
#
# There are NO root-level aliases any more (phase F5).  Each program has
# exactly one location, and a command is found by name through the search
# path in lib/libc/src/progpath.c.  The hard-link support the aliases needed is
# kept in kernel/fs/initrd.c: it is tested, it costs nothing, and an image
# that wants two names for one file can still have them.
#
# INIT_BIN is deliberately NOT aliased anywhere but /bin: the bootloader path
# and the kernel's embedded copy are separate, and adding a second name for
# the one program the kernel starts by itself would invite confusion.

# name=source-basename pairs, grouped by destination directory.
INITRD_BIN   := init hello apm play sysinfo
INITRD_APPS  := calc editor http weather trustinfo clock browser w32run dlltest filesize gcalc gedit gfiles gterm \
                aosheet aoslide \
                gsysmon gabout grbfi gweather gtaskmgr gtheme glaunch gaudio gusb gclip gbrowser ota \
                aoffice
INITRD_DEMOS := guess snake glcube glshade glgears glrunner
INITRD_TESTS := selftest guiacl proctest fdtest p10test argv_echo execve_child \
                gltest tcpserver elfperm udptest timestest fifolinktest \
                stackguard stoptest insttest hostilearg ctortest errnotest rustes \
                socktest tcpx5test tcpordtest fpustress siginfotest auxvtest fdsharetest conformtest cryptotest x509test tlstest httpx6 https6 \
                usertest aurafsfd mmapshare mmapfile membench gpubench smpstress irqapwake execvetest

# WIN32_PLAN.md W32-3: a genuine PE32+ .exe for the kernel loader gate.
# Built with nasm -f win64 + lld-link, both already in REQUIRED_TOOLS (they
# build BOOTX64.EFI), so this adds no dependency.  Freestanding by design: it
# imports nothing, because imports are W32-4 and this gate is about the loader.
PETEST_EXE := $(BUILD_DIR)/user/petest.exe

# Both PE variants share one object.  Assemble it once as a proper
# prerequisite so parallel makes cannot overwrite it while lld-link reads it.
$(PETEST_EXE): $(BUILD_DIR)/user/petest.obj
	@mkdir -p $(dir $@)
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $< -out:$@
	@echo "  [pe] $@"

# WIN32_PLAN.md W32-4: a .exe that imports KERNEL32 through a real PE import
# table.  The import library comes from a .def via lld-link; no Microsoft file
# is involved and no DLL is shipped (w32/LICENSING.md).
K32TEST_EXE := $(BUILD_DIR)/user/k32test.exe
K32_IMPLIB  := $(BUILD_DIR)/user/kernel32.lib

$(K32_IMPLIB): w32/tests/kernel32.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 \
	         -out:$(BUILD_DIR)/user/kernel32.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"

$(K32TEST_EXE): w32/tests/kernel32_test.asm $(K32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/k32test.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/k32test.obj $(K32_IMPLIB) -out:$@
	@echo "  [pe] $@ (imports KERNEL32)"

# W32-5: a .exe that creates a window through USER32/GDI32.
U32TEST_EXE := $(BUILD_DIR)/user/u32test.exe
CRTTEST_EXE := $(BUILD_DIR)/user/crttest.exe
U32_IMPLIB  := $(BUILD_DIR)/user/user32.lib
G32_IMPLIB  := $(BUILD_DIR)/user/gdi32.lib

$(U32_IMPLIB): w32/tests/user32.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 \
	         -out:$(BUILD_DIR)/user/user32.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"

$(G32_IMPLIB): w32/tests/gdi32.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 \
	         -out:$(BUILD_DIR)/user/gdi32.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"

$(U32TEST_EXE): w32/tests/user32_test.asm $(K32_IMPLIB) $(U32_IMPLIB) $(G32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/u32test.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/u32test.obj $(K32_IMPLIB) $(U32_IMPLIB) \
	         $(G32_IMPLIB) -out:$@
	@echo "  [pe] $@ (imports USER32 + GDI32)"

# W32-6: a PE with a TLS directory and a .CRT$XC* initialiser table.  It is
# linked at a fixed base because the TLS directory holds VAs, and lld-link
# populates the TLS data directory from the _tls_used symbol -- the same way
# it would for a compiler-emitted image.
$(CRTTEST_EXE): w32/tests/crt_test.asm $(K32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/crttest.obj
	lld-link -subsystem:console -entry:start -nodefaultlib -base:0x140000000 \
	         $(BUILD_DIR)/user/crttest.obj $(K32_IMPLIB) -out:$@
	@echo "  [pe] $@ (TLS callbacks + .CRT static initialisers)"

# W32A-3: threads + TLS guest fixtures.  nasm -f win64 + lld-link against the
# in-tree kernel32.lib, like the W32-4/5/6 gates (nasm is unconditional, so
# there are no zero-byte placeholders here — a missing assembler fails loudly
# at build time).  The TLS fixture links at a fixed base because its TLS
# directory holds VAs, exactly like crttest.
W32A3T_EXE := $(BUILD_DIR)/user/w32a3_threads.exe
W32A3L_EXE := $(BUILD_DIR)/user/w32a3_tls.exe

$(W32A3T_EXE): w32/tests/w32a3_threads.asm $(K32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/w32a3_threads.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/w32a3_threads.obj $(K32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-3 threads guest fixture)"

$(W32A3L_EXE): w32/tests/w32a3_tls.asm $(K32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/w32a3_tls.obj
	lld-link -subsystem:console -entry:start -nodefaultlib -base:0x140000000 \
	         $(BUILD_DIR)/user/w32a3_tls.obj $(K32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-3 TLS guest fixture)"

# W32A-4: the SEH/unwind guest fixtures.  Nine NASM binaries with hand-written
# .pdata/.xdata (the tables llvm-readobj validates in the equivalence gate),
# linked against the in-tree kernel32.lib + msvcrt.lib; every fixture links
# both implibs (lld-link pulls only referenced symbols, so the unused half
# adds no imports), and the dialog fixture additionally takes user32.lib.
W32A4_NAMES := try unwind raise continue cxthrow filter crash term purecall dialog
W32A4_EXES := $(addprefix $(BUILD_DIR)/user/w32a4_,$(addsuffix .exe,$(W32A4_NAMES)))

# W32APP_PLAN.md phase W32A-5: the USER32 window/message guest fixture.  It is
# the only guest binary that links user32.lib without GDI, and the only one
# whose WNDPROC runs on a second thread (the cross-thread SendMessage claim).
W32A5_EXE := $(BUILD_DIR)/user/w32a5_win.exe

$(W32A5_EXE): w32/tests/w32a5_win.asm $(K32_IMPLIB) $(U32_IMPLIB) $(G32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/w32a5_win.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/w32a5_win.obj $(K32_IMPLIB) $(U32_IMPLIB) \
	         $(G32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-5 USER32 window/message fixture)"

# W32APP_PLAN.md phase W32A-6: dialog/menu/timer/caret/accel/clipboard/hook/
# DrawText/resource guest fixture.  Links K32+U32; exercises the surface
# that landed in w32/src/w32_dlg.c and w32/src/w32_rsrc.c.
W32A6_EXE := $(BUILD_DIR)/user/w32a6_dlg.exe
$(W32A6_EXE): w32/tests/w32a6_dlg.asm $(K32_IMPLIB) $(U32_IMPLIB) $(G32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/w32a6_dlg.obj
	lld-link -subsystem:console -entry:mainCRTStartup -nodefaultlib \
	         $(BUILD_DIR)/user/w32a6_dlg.obj $(K32_IMPLIB) $(U32_IMPLIB) \
	         $(G32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-6 USER32 dialog/menu/clipboard/resource fixture)"

# W32APP_PLAN.md phase W32A-7: the GDI engine gate.  One window, its
# DC, and the raster surface end to end: caps (incl. the unaware-app
# 96-DPI contract), stock objects, pen/brush lifetimes, a compatible
# bitmap drawn into (PatBlt/SetPixel/LineTo/shapes/ROP2/SaveDC), text
# through the shipped PSF2 font (metrics 8x16), regions, DIB sections
# (32bpp top-down + GetDIBits flip + SetDIBits), palettes realised into
# an 8bpp section, and the window-DC blit path (BitBlt SRCCOPY from a
# memory source + FillRect, each read back with GetPixel).
W32A7_EXE := $(BUILD_DIR)/user/w32a7_gdi.exe
$(W32A7_EXE): w32/tests/w32a7_gdi.asm $(K32_IMPLIB) $(U32_IMPLIB) $(G32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/w32a7_gdi.obj
	lld-link -subsystem:console -entry:mainCRTStartup -nodefaultlib \
	         $(BUILD_DIR)/user/w32a7_gdi.obj $(K32_IMPLIB) $(U32_IMPLIB) \
	         $(G32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-7 GDI raster engine fixture)"

# W32APP_PLAN.md phase W32A-8: the common-controls gate.  Every control
# class through the SendMessage path with WM_NOTIFY to the parent
# (toolbar clicks -> WM_COMMAND, treeview expand/select notifications in
# the documented order, tab switches, tooltips shown by relayed mouse
C32_IMPLIB := $(BUILD_DIR)/user/comctl32.lib

$(C32_IMPLIB): w32/tests/comctl32.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 \
	         -out:$(BUILD_DIR)/user/comctl32.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"

# moves), the ImageList set including drag, the subclass ordinals, and
# PropertySheetW driving two in-memory-template pages to IDOK with the
# PSN_APPLY lParam direction asserted per page.
W32A8_EXE := $(BUILD_DIR)/user/w32a8_comctl32.exe
$(W32A8_EXE): w32/tests/w32a8_comctl32.asm $(K32_IMPLIB) $(U32_IMPLIB) \
              $(G32_IMPLIB) $(C32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/w32a8_comctl32.obj
	lld-link -subsystem:console -entry:mainCRTStartup -nodefaultlib \
	         $(BUILD_DIR)/user/w32a8_comctl32.obj $(K32_IMPLIB) $(U32_IMPLIB) \
	         $(G32_IMPLIB) $(C32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-8 COMCTL32 common controls fixture)"

# W32APP_PLAN.md phase W32A-9: the registry + security gate.  One NASM PE
# (w32a9_registry.asm) drives the whole surface end to end -- hive CRUD +
# reopen (the persistence direction in-process), the HKLM write policy,
# the HKCR merge view, SID/descriptor building, CryptoAPI hashes against
# known vectors, RtlGenRandom, GetUserName, IsTextUnicode, the failclean
# refusals with their exact codes, and the torn-write refusal.  The
# cross-boot half (write in boot 1, read in boot 2, then corrupt + refuse)
# is the integration case; this exe is its driver.
A32_IMPLIB := $(BUILD_DIR)/user/advapi32.lib

$(A32_IMPLIB): w32/tests/advapi32.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 \
	         -out:$(BUILD_DIR)/user/advapi32.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"

# W32APP_PLAN.md phase W32A-10: the shell furniture import libraries.
SHLWAPI_IMPLIB := $(BUILD_DIR)/user/shlwapi.lib
SHELL32_IMPLIB := $(BUILD_DIR)/user/shell32.lib
COMDLG32_IMPLIB := $(BUILD_DIR)/user/comdlg32.lib
VERSION_IMPLIB := $(BUILD_DIR)/user/version.lib
WININET_IMPLIB := $(BUILD_DIR)/user/wininet.lib
DBGHELP_IMPLIB := $(BUILD_DIR)/user/dbghelp.lib
DWMAPI_IMPLIB := $(BUILD_DIR)/user/dwmapi.lib
SENSAPI_IMPLIB := $(BUILD_DIR)/user/sensapi.lib
WINTRUST_IMPLIB := $(BUILD_DIR)/user/wintrust.lib
CRYPT32_IMPLIB := $(BUILD_DIR)/user/crypt32.lib

$(SHLWAPI_IMPLIB): w32/tests/shlwapi.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 -out:$(BUILD_DIR)/user/shlwapi.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"
$(SHELL32_IMPLIB): w32/tests/shell32.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 -out:$(BUILD_DIR)/user/shell32.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"
$(COMDLG32_IMPLIB): w32/tests/comdlg32.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 -out:$(BUILD_DIR)/user/comdlg32.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"
$(VERSION_IMPLIB): w32/tests/version.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 -out:$(BUILD_DIR)/user/version.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"
$(WININET_IMPLIB): w32/tests/wininet.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 -out:$(BUILD_DIR)/user/wininet.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"
$(DBGHELP_IMPLIB): w32/tests/dbghelp.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 -out:$(BUILD_DIR)/user/dbghelp.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"
$(DWMAPI_IMPLIB): w32/tests/dwmapi.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 -out:$(BUILD_DIR)/user/dwmapi.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"
$(SENSAPI_IMPLIB): w32/tests/sensapi.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 -out:$(BUILD_DIR)/user/sensapi.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"
$(WINTRUST_IMPLIB): w32/tests/wintrust.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 -out:$(BUILD_DIR)/user/wintrust.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"
$(CRYPT32_IMPLIB): w32/tests/crypt32.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 -out:$(BUILD_DIR)/user/crypt32.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"

W32A10_IMPLIBS := $(SHLWAPI_IMPLIB) $(SHELL32_IMPLIB) $(COMDLG32_IMPLIB) $(VERSION_IMPLIB) $(WININET_IMPLIB) $(DBGHELP_IMPLIB) $(DWMAPI_IMPLIB) $(SENSAPI_IMPLIB) $(WINTRUST_IMPLIB) $(CRYPT32_IMPLIB)
W32A10_EXE := $(BUILD_DIR)/user/w32a10_furniture.exe
$(W32A10_EXE): w32/tests/w32a10_furniture.asm $(K32_IMPLIB) $(W32A10_IMPLIBS)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/w32a10_furniture.obj
	lld-link -subsystem:console -entry:winstart -nodefaultlib $(BUILD_DIR)/user/w32a10_furniture.obj $(K32_IMPLIB) $(W32A10_IMPLIBS) -out:$@
	@echo "  [pe] $@ (W32A-10 furniture fixture)"

# W32A-11 incremental guest gate: COM/BSTR/IME/clipboard + one real themed
# pixel differential.  Reuse the committed v6 manifest from W32A-1; the
# four *_a11.def import libraries are host-generated, NEVER shipped DLLs.
W32A11_IMPLIBS := $(addprefix $(USER_BUILD)/,ole32_a11.lib oleaut32_a11.lib imm32_a11.lib uxtheme_a11.lib)
W32A11_EXE := $(USER_BUILD)/w32a11_core.exe
W32A11_PROBE_EXE := $(USER_BUILD)/w32a11_probe.exe
W32A11_DRAG_EXE := $(USER_BUILD)/w32a11_drag.exe
W32A11_FILE_EXE := $(USER_BUILD)/w32a11_file_receiver.exe
W32A11_FILE_SOURCE := $(USER_BUILD)/w32a11_native_drop.elf
W32A11_TOKEN_SENDER := $(USER_BUILD)/w32a11_token_sender.elf
W32A11_TOKEN_RECEIVER := $(USER_BUILD)/w32a11_token_receiver.elf
W32A11_THEME_V5 := $(USER_BUILD)/w32a11_theme_v5.exe
W32A11_THEME_V6 := $(USER_BUILD)/w32a11_theme_v6.exe
$(USER_BUILD)/w32a11_token_sender.o: w32/tests/w32a11_token_sender.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/w32a11_token_receiver.o: w32/tests/w32a11_token_receiver.c $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(USER_BUILD)/w32a11_native_drop.o: w32/tests/w32a11_native_drop.c \
                                      lib/libauragui/include/auragui.h $(USER_CFLAGS_INC)
	@mkdir -p $(dir $@)
	$(HOST_CC) $(USER_CFLAGS) -c $< -o $@
$(W32A11_THEME_V5) $(W32A11_THEME_V6): $(USER_BUILD)/w32a11_theme_%.exe: \
        w32/tests/w32a11_theme_matrix.asm $(K32_IMPLIB) $(U32_IMPLIB) \
        $(G32_IMPLIB) $(USER_BUILD)/uxtheme_a11.lib $(USER_BUILD)/mantest_%.res
	@mkdir -p $(dir $@)
	$(AS) -f win64 $(if $(filter v5,$*),-D V5=1,) $< -o $(USER_BUILD)/w32a11_theme_$*.obj
	lld-link -subsystem:console -entry:winstart -nodefaultlib \
	         $(USER_BUILD)/w32a11_theme_$*.obj $(K32_IMPLIB) $(U32_IMPLIB) \
	         $(G32_IMPLIB) $(USER_BUILD)/uxtheme_a11.lib $(USER_BUILD)/mantest_$*.res -out:$@
	@echo "  [pe] $@ (W32A-11 v5/v6 themed pixel and animation fixture)"
$(W32A11_FILE_EXE): w32/tests/w32a11_file_receiver.asm $(K32_IMPLIB) $(U32_IMPLIB) $(SHELL32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(USER_BUILD)/w32a11_file_receiver.obj
	lld-link -subsystem:console -entry:winstart -nodefaultlib \
	         $(USER_BUILD)/w32a11_file_receiver.obj $(K32_IMPLIB) $(U32_IMPLIB) \
	         $(SHELL32_IMPLIB) -out:$@
# Synthetic activation gate: REAL ProgID resolution against the guest hive
# (seeded through ADVAPI32), the empty-table class-not-registered refusal
# and the typed context/argument vocabulary, WITHOUT treating fixture IDs
# as pinned-app observations.
$(W32A11_PROBE_EXE): w32/tests/w32a11_probe.asm $(K32_IMPLIB) $(USER_BUILD)/ole32_a11.lib $(A32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(USER_BUILD)/w32a11_probe.obj
	lld-link -subsystem:console -entry:winstart -nodefaultlib \
	         $(USER_BUILD)/w32a11_probe.obj $(K32_IMPLIB) \
	         $(USER_BUILD)/ole32_a11.lib $(A32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-11 activation/refusal fixture)"
$(W32A11_DRAG_EXE): w32/tests/w32a11_drag.asm $(K32_IMPLIB) $(U32_IMPLIB) $(USER_BUILD)/ole32_a11.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(USER_BUILD)/w32a11_drag.obj
	lld-link -subsystem:console -entry:winstart -nodefaultlib \
	         $(USER_BUILD)/w32a11_drag.obj $(K32_IMPLIB) $(U32_IMPLIB) \
	         $(USER_BUILD)/ole32_a11.lib -out:$@
$(W32A11_EXE): w32/tests/w32a11_core.asm $(K32_IMPLIB) $(U32_IMPLIB) \
               $(G32_IMPLIB) $(W32A11_IMPLIBS) $(USER_BUILD)/mantest_v6.res
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(USER_BUILD)/w32a11_core.obj
	lld-link -subsystem:console -entry:winstart -nodefaultlib \
	         $(USER_BUILD)/w32a11_core.obj $(K32_IMPLIB) $(U32_IMPLIB) \
	         $(G32_IMPLIB) $(W32A11_IMPLIBS) $(USER_BUILD)/mantest_v6.res -out:$@
	@echo "  [pe] $@ (W32A-11 incremental guest fixture)"

W32A9_EXE := $(BUILD_DIR)/user/w32a9_registry.exe
$(W32A9_EXE): w32/tests/w32a9_registry.asm $(K32_IMPLIB) $(A32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/w32a9_registry.obj
	lld-link -subsystem:console -entry:mainCRTStartup -nodefaultlib \
	         $(BUILD_DIR)/user/w32a9_registry.obj $(K32_IMPLIB) $(A32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-9 registry/advapi32 fixture)"

MCRT_IMPLIB := $(BUILD_DIR)/user/msvcrt.lib

$(MCRT_IMPLIB): w32/tests/msvcrt.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 \
	         -out:$(BUILD_DIR)/user/msvcrt.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"

$(BUILD_DIR)/user/w32a4_%.exe: w32/tests/w32a4_%.asm $(K32_IMPLIB) $(MCRT_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/w32a4_$*.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/w32a4_$*.obj $(K32_IMPLIB) $(MCRT_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-4 guest fixture)"

$(BUILD_DIR)/user/w32a4_dialog.exe: w32/tests/w32a4_dialog.asm $(K32_IMPLIB) $(MCRT_IMPLIB) $(U32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/w32a4_dialog.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/w32a4_dialog.obj $(K32_IMPLIB) $(MCRT_IMPLIB) $(U32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-4 dialog guest fixture)"

TESTDLL := $(BUILD_DIR)/user/testdll.dll

# W32-7: a real user-supplied DLL -- exports, its own KERNEL32 imports, and a
# DllMain.  Linked at a base far from where it will actually land, so the
# load path is genuinely relocating it.
$(TESTDLL): w32/tests/testdll.asm w32/tests/testdll.def $(K32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/testdll.obj
	lld-link -dll -def:w32/tests/testdll.def -entry:DllMain -nodefaultlib \
	         -machine:x64 -base:0x190000000 \
	         $(BUILD_DIR)/user/testdll.obj $(K32_IMPLIB) -out:$@
	@echo "  [pe] $@ (DLL: 3 exports, 2 imports, DllMain)"

# W32APP_PLAN.md W32A-1: the loader fixtures.  Import libraries come
# from committed .defs (no Microsoft file, no DLL shipped --
# w32/LICENSING.md); DLLs and exes from nasm -f win64 objects; .res
# files from committed .rc/.manifest pairs via llvm-rc.  Every DLL
# links at a distinct base far from where it will land, so the load
# path genuinely relocates each one (the W32-7 testdll precedent).
W32A1_DLLS := $(BUILD_DIR)/user/delaytarget.dll \
              $(BUILD_DIR)/user/chain_a.dll \
              $(BUILD_DIR)/user/chain_b.dll \
              $(BUILD_DIR)/user/cyc_c.dll \
              $(BUILD_DIR)/user/cyc_d.dll \
              $(BUILD_DIR)/user/datadll.dll \
              $(BUILD_DIR)/user/fwdtest.dll
W32A1_EXES := $(BUILD_DIR)/user/ordtest.exe \
              $(BUILD_DIR)/user/ordbadnum.exe \
              $(BUILD_DIR)/user/ordbadname.exe \
              $(BUILD_DIR)/user/delaytest_present.exe \
              $(BUILD_DIR)/user/delaytest_absent.exe \
              $(BUILD_DIR)/user/chainmain.exe \
              $(BUILD_DIR)/user/cycmain.exe \
              $(BUILD_DIR)/user/datamain.exe \
              $(BUILD_DIR)/user/fwdmain.exe \
              $(BUILD_DIR)/user/fwdstatic.exe \
              $(BUILD_DIR)/user/mantest_v6.exe \
              $(BUILD_DIR)/user/mantest_v5.exe \
              $(BUILD_DIR)/user/mantest_none.exe \
              $(BUILD_DIR)/user/mantest_admin.exe \
              $(BUILD_DIR)/user/mantest_bad.exe
W32A1_FIXTURES := $(W32A1_DLLS) $(W32A1_EXES)

# One pattern mints every W32A-1 import library from its committed
# .def.  The -out DLL is lld-link's mandatory by-product of minting
# an import library; it lands under a scratch name that is never
# shipped, so parallel builds cannot race the real DLL rules below.
$(BUILD_DIR)/user/%.lib: w32/tests/%.def
	@mkdir -p $(dir $@)
	lld-link -def:$< -dll -noentry -machine:x64 \
	         -out:$(BUILD_DIR)/user/$*.implib-stub.dll -implib:$@ >/dev/null
	@echo "  [pe] $@ (import library)"

# .rc -> .res via llvm-rc (-fo avoids MSYS2 rewriting /fo as a path).  The
# .manifest rides as a second prerequisite so an edited manifest
# rebuilds the .res; llvm-rc resolves it relative to the .rc's dir.
$(BUILD_DIR)/user/%.res: w32/tests/%.rc w32/tests/%.manifest
	@mkdir -p $(dir $@)
	llvm-rc -fo $@ $<
	@echo "  [pe] $@ (compiled resources)"

# W32A-1 DLL: delaytarget.  no imports; the delay-load target.
$(BUILD_DIR)/user/delaytarget.dll: w32/tests/delaytarget.asm w32/tests/delaytarget.def $(K32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/delaytarget.obj
	lld-link -dll -def:w32/tests/delaytarget.def -entry:DllMain -nodefaultlib \
	         -machine:x64 -base:0x1a0000000 \
	         $(BUILD_DIR)/user/delaytarget.obj $(K32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-1 DLL)"

# W32A-1 DLL: chain_b.  leaf of the recursive-load chain.
$(BUILD_DIR)/user/chain_b.dll: w32/tests/chain_b.asm w32/tests/chain_b.def $(K32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/chain_b.obj
	lld-link -dll -def:w32/tests/chain_b.def -entry:DllMain -nodefaultlib \
	         -machine:x64 -base:0x1a2000000 \
	         $(BUILD_DIR)/user/chain_b.obj $(K32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-1 DLL)"

# W32A-1 DLL: chain_a.  imports chain_b_fn.
$(BUILD_DIR)/user/chain_a.dll: w32/tests/chain_a.asm w32/tests/chain_a.def $(BUILD_DIR)/user/chain_b.lib $(K32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/chain_a.obj
	lld-link -dll -def:w32/tests/chain_a.def -entry:DllMain -nodefaultlib \
	         -machine:x64 -base:0x1a1000000 \
	         $(BUILD_DIR)/user/chain_a.obj $(BUILD_DIR)/user/chain_b.lib $(K32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-1 DLL)"

# W32A-1 DLL: cyc_c.  imports cyc_d_fn (the cycle).
$(BUILD_DIR)/user/cyc_c.dll: w32/tests/cyc_c.asm w32/tests/cyc_c.def $(BUILD_DIR)/user/cyc_d.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/cyc_c.obj
	lld-link -dll -def:w32/tests/cyc_c.def -entry:DllMain -nodefaultlib \
	         -machine:x64 -base:0x1a3000000 \
	         $(BUILD_DIR)/user/cyc_c.obj $(BUILD_DIR)/user/cyc_d.lib -out:$@
	@echo "  [pe] $@ (W32A-1 DLL)"

# W32A-1 DLL: cyc_d.  imports cyc_c_fn (the cycle).
$(BUILD_DIR)/user/cyc_d.dll: w32/tests/cyc_d.asm w32/tests/cyc_d.def $(BUILD_DIR)/user/cyc_c.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/cyc_d.obj
	lld-link -dll -def:w32/tests/cyc_d.def -entry:DllMain -nodefaultlib \
	         -machine:x64 -base:0x1a4000000 \
	         $(BUILD_DIR)/user/cyc_d.obj $(BUILD_DIR)/user/cyc_c.lib -out:$@
	@echo "  [pe] $@ (W32A-1 DLL)"

# W32A-1 DLL: datadll.  one DATA export plus one function.
$(BUILD_DIR)/user/datadll.dll: w32/tests/datadll.asm w32/tests/datadll.def
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/datadll.obj
	lld-link -dll -def:w32/tests/datadll.def -entry:DllMain -nodefaultlib \
	         -machine:x64 -base:0x1a5000000 \
	         $(BUILD_DIR)/user/datadll.obj -out:$@
	@echo "  [pe] $@ (W32A-1 DLL)"

# W32A-1 DLL: fwdtest.  one forwarded export, no code.
$(BUILD_DIR)/user/fwdtest.dll: w32/tests/fwdtest.asm w32/tests/fwdtest.def
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $(BUILD_DIR)/user/fwdtest.obj
	lld-link -dll -def:w32/tests/fwdtest.def -entry:DllMain -nodefaultlib \
	         -machine:x64 -base:0x1a6000000 \
	         $(BUILD_DIR)/user/fwdtest.obj -out:$@
	@echo "  [pe] $@ (W32A-1 DLL)"

$(BUILD_DIR)/user/delayhelper.obj: w32/tests/delayhelper.asm
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $@

$(BUILD_DIR)/user/mantest.obj: w32/tests/mantest.asm
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $@

# W32A-1 exe: ordtest.  ordinal imports incl. the BSTR round-trip + name/number alias.
$(BUILD_DIR)/user/ordtest.exe: w32/tests/ordtest.asm $(K32_IMPLIB) $(BUILD_DIR)/user/comctl32_ord.lib $(BUILD_DIR)/user/oleaut32_ord.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 w32/tests/ordtest.asm -o $(BUILD_DIR)/user/ordtest.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/ordtest.obj $(K32_IMPLIB) $(BUILD_DIR)/user/comctl32_ord.lib $(BUILD_DIR)/user/oleaut32_ord.lib -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: ordbadnum.  unmapped ordinal 9999: refused by number.
$(BUILD_DIR)/user/ordbadnum.exe: w32/tests/ordbadnum.asm $(K32_IMPLIB) $(BUILD_DIR)/user/comctl32_ord.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 w32/tests/ordbadnum.asm -o $(BUILD_DIR)/user/ordbadnum.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/ordbadnum.obj $(K32_IMPLIB) $(BUILD_DIR)/user/comctl32_ord.lib -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: ordbadname.  unknown name: refused by name.
$(BUILD_DIR)/user/ordbadname.exe: w32/tests/ordbadname.asm $(K32_IMPLIB) $(BUILD_DIR)/user/comctl32_named.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 w32/tests/ordbadname.asm -o $(BUILD_DIR)/user/ordbadname.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/ordbadname.obj $(K32_IMPLIB) $(BUILD_DIR)/user/comctl32_named.lib -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: delaytest_present.  delay-load hit: /delayload keeps delay_add off the classic table.
$(BUILD_DIR)/user/delaytest_present.exe: w32/tests/delaytest_present.asm $(BUILD_DIR)/user/delayhelper.obj $(K32_IMPLIB) $(BUILD_DIR)/user/delaytarget.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 w32/tests/delaytest_present.asm -o $(BUILD_DIR)/user/delaytest_present.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/delaytest_present.obj $(BUILD_DIR)/user/delayhelper.obj $(K32_IMPLIB) $(BUILD_DIR)/user/delaytarget.lib /delayload:delaytarget.dll -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: delaytest_absent.  delay-load miss: the helper exits 77 naming the DLL.
$(BUILD_DIR)/user/delaytest_absent.exe: w32/tests/delaytest_absent.asm $(BUILD_DIR)/user/delayhelper.obj $(K32_IMPLIB) $(BUILD_DIR)/user/nosuchdll.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 w32/tests/delaytest_absent.asm -o $(BUILD_DIR)/user/delaytest_absent.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/delaytest_absent.obj $(BUILD_DIR)/user/delayhelper.obj $(K32_IMPLIB) $(BUILD_DIR)/user/nosuchdll.lib /delayload:nosuchdll.dll -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: chainmain.  recursive load; attach order A-after-B, detach reversed.
$(BUILD_DIR)/user/chainmain.exe: w32/tests/chainmain.asm $(K32_IMPLIB) $(BUILD_DIR)/user/chain_a.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 w32/tests/chainmain.asm -o $(BUILD_DIR)/user/chainmain.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/chainmain.obj $(K32_IMPLIB) $(BUILD_DIR)/user/chain_a.lib -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: cycmain.  the import cycle: refused with the cycle named.
$(BUILD_DIR)/user/cycmain.exe: w32/tests/cycmain.asm $(K32_IMPLIB) $(BUILD_DIR)/user/cyc_c.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 w32/tests/cycmain.asm -o $(BUILD_DIR)/user/cycmain.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/cycmain.obj $(K32_IMPLIB) $(BUILD_DIR)/user/cyc_c.lib -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: datamain.  reads an imported DWORD through its __imp_ slot.
$(BUILD_DIR)/user/datamain.exe: w32/tests/datamain.asm $(K32_IMPLIB) $(BUILD_DIR)/user/datadll.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 w32/tests/datamain.asm -o $(BUILD_DIR)/user/datamain.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/datamain.obj $(K32_IMPLIB) $(BUILD_DIR)/user/datadll.lib -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: fwdmain.  dynamic forwarder: NULL + 127, target named.
$(BUILD_DIR)/user/fwdmain.exe: w32/tests/fwdmain.asm $(K32_IMPLIB)
	@mkdir -p $(dir $@)
	$(AS) -f win64 w32/tests/fwdmain.asm -o $(BUILD_DIR)/user/fwdmain.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/fwdmain.obj $(K32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: fwdstatic.  static forwarder: refused at bind, target named.
$(BUILD_DIR)/user/fwdstatic.exe: w32/tests/fwdstatic.asm $(K32_IMPLIB) $(BUILD_DIR)/user/fwdtest.lib
	@mkdir -p $(dir $@)
	$(AS) -f win64 w32/tests/fwdstatic.asm -o $(BUILD_DIR)/user/fwdstatic.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/fwdstatic.obj $(K32_IMPLIB) $(BUILD_DIR)/user/fwdtest.lib -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: mantest_v6.  comctl v6 + asInvoker + dpi + 2x supportedOS.
$(BUILD_DIR)/user/mantest_v6.exe:  $(BUILD_DIR)/user/mantest.obj $(K32_IMPLIB) $(BUILD_DIR)/user/mantest_v6.res
	@mkdir -p $(dir $@)
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/mantest.obj $(K32_IMPLIB) $(BUILD_DIR)/user/mantest_v6.res -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: mantest_v5.  comctl v5.82: the version discriminates.
$(BUILD_DIR)/user/mantest_v5.exe:  $(BUILD_DIR)/user/mantest.obj $(K32_IMPLIB) $(BUILD_DIR)/user/mantest_v5.res
	@mkdir -p $(dir $@)
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/mantest.obj $(K32_IMPLIB) $(BUILD_DIR)/user/mantest_v5.res -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: mantest_none.  no manifest: the gate stays silent.
$(BUILD_DIR)/user/mantest_none.exe:  $(BUILD_DIR)/user/mantest.obj $(K32_IMPLIB)
	@mkdir -p $(dir $@)
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/mantest.obj $(K32_IMPLIB) -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: mantest_admin.  requireAdministrator: refused before mapping.
$(BUILD_DIR)/user/mantest_admin.exe:  $(BUILD_DIR)/user/mantest.obj $(K32_IMPLIB) $(BUILD_DIR)/user/mantest_admin.res
	@mkdir -p $(dir $@)
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/mantest.obj $(K32_IMPLIB) $(BUILD_DIR)/user/mantest_admin.res -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"

# W32A-1 exe: mantest_bad.  malformed manifest: refused as malformed.
$(BUILD_DIR)/user/mantest_bad.exe:  $(BUILD_DIR)/user/mantest.obj $(K32_IMPLIB) $(BUILD_DIR)/user/mantest_bad.res
	@mkdir -p $(dir $@)
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         $(BUILD_DIR)/user/mantest.obj $(K32_IMPLIB) $(BUILD_DIR)/user/mantest_bad.res -out:$@
	@echo "  [pe] $@ (W32A-1 exe)"



# W32-8: the mingw-w64 examples.  Built only if the cross-compiler is
# installed -- the OS build must never require it -- but when it IS present
# the console example is copied into the initrd so the gate can run a
# genuinely compiler-emitted Win32 binary rather than only hand-written asm.
MINGW_CC := $(shell command -v x86_64-w64-mingw32-gcc 2>/dev/null)
MINGW_CXX := $(shell command -v x86_64-w64-mingw32-g++ 2>/dev/null)
# The UCRT64 libstdc++ requires Windows CRT/TLS/stack-protector support which
# the freestanding W32A-4 fixture deliberately cannot import.  Do not ship a
# misleading/broken fixture; other MinGW C fixtures are unaffected.
ifeq ($(AURALITE_MSYS),1)
MINGW_CXX :=
endif
MINGW_OBJDUMP := $(shell command -v x86_64-w64-mingw32-objdump 2>/dev/null)
W32_EXAMPLE_EXE := $(BUILD_DIR)/user/w32hello.exe
W32_UNSUP_EXE   := $(BUILD_DIR)/user/w32unsup.exe

# A stamp recording WHETHER the cross-compiler was available on the last
# build, rewritten only when that answer changes.
#
# Without it the examples go stale in a way that hides a gate.  Installing
# mingw-w64 after a build without it leaves the zero-byte placeholders newer
# than their sources, so make reports "nothing to be done", the examples are
# never built, and test_w32_integration goes on skipping -- quietly testing
# nothing.  Removing it after a build with it is the mirror image.  Making
# the examples depend on this stamp means either transition rebuilds them.
W32_MINGW_STAMP := $(BUILD_DIR)/user/.mingw-$(if $(MINGW_CC),present,absent)

$(W32_MINGW_STAMP):
	@mkdir -p $(dir $@)
	@rm -f $(BUILD_DIR)/user/.mingw-present $(BUILD_DIR)/user/.mingw-absent
	@touch $@

ifneq ($(MINGW_CC),)
$(W32_EXAMPLE_EXE): w32/examples/console-app/hello.c $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -m64 $< -o $@ \
	    -nostdlib -Wl,--entry=winstart -lkernel32 -luser32
	@echo "  [pe] $@ (mingw-w64 console example)"
# The deliberately unsupported example: it imports ADVAPI32, which is a
# non-goal (D8), and must be refused BY NAME at load time.
$(W32_UNSUP_EXE): w32/examples/unsupported-app/registry.c $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -m64 $< -o $@ \
	    -nostdlib -Wl,--entry=winstart -lkernel32 -ladvapi32
	@echo "  [pe] $@ (mingw-w64 unsupported example)"
else
# No cross-compiler: leave zero-byte placeholders so the initrd rule has its
# prerequisites, and skip the copy (the `if [ -s ... ]` guards below).
$(W32_EXAMPLE_EXE) $(W32_UNSUP_EXE): $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	@echo "  [pe] skipping the mingw-w64 examples (no x86_64-w64-mingw32-gcc)"
	@: > $@
endif

# W32A-2: the seven guest kernel32 fixtures.  Same contract as the
# mingw examples above: compiler-emitted C, -nostdlib, winstart entry,
# kernel32-only imports; an absent cross-compiler leaves zero-byte
# placeholders and the initrd staging skips them, and CI fails on the
# absence the same way it does for w32hello.exe.
W32A2_NAMES := find time map pipes proc locale heap
W32A2_EXES := $(addprefix $(BUILD_DIR)/user/w32a2_,$(addsuffix .exe,$(W32A2_NAMES)))

ifneq ($(MINGW_CC),)
# -lgcc supplies only ___chkstk_ms (newer mingw emits the stack probe even
# for -nostdlib TUs; libgcc is archived per-object, so nothing else links).
$(BUILD_DIR)/user/w32a2_%.exe: w32/tests/w32a2_%.c w32/tests/w32a2_common.h $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -m64 $< -o $@ \
	    -nostdlib -Wl,--entry=winstart -lkernel32 -lgcc
	@echo "  [pe] $@ (W32A-2 guest fixture)"
else
$(W32A2_EXES): $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	@echo "  [pe] skipping the W32A-2 fixtures (no x86_64-w64-mingw32-gcc)"
	@: > $@
endif

# W32APP_PLAN.md W32A-12: the WS2_32 WinSock guest fixture.  Same contract as
# the W32A-2 probes (compiler-emitted C, -nostdlib, winstart entry) but it
# also links -lws2_32, so its WS2_32 imports are genuine name imports.
W32A12_EXE := $(BUILD_DIR)/user/w32a12_winsock.exe
ifneq ($(MINGW_CC),)
$(W32A12_EXE): w32/tests/w32a12_winsock.c $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -m64 $< -o $@ \
	    -nostdlib -Wl,--entry=winstart -lkernel32 -lws2_32 -lgcc
	@echo "  [pe] $@ (W32A-12 WinSock guest fixture)"
else
$(W32A12_EXE): $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	@echo "  [pe] skipping the W32A-12 fixture (no x86_64-w64-mingw32-gcc)"
	@: > $@
endif

# W32APP_PLAN.md W32A-13: the msvcrt guest fixture.  Same -nostdlib/winstart
# contract, but it links -lmsvcrt so malloc/free/realloc/_beginthreadex/rand/
# _onexit/exit/mem*/str* are GENUINE msvcrt.dll name imports resolved through
# w32_bind.c, and -lkernel32 for the heap/thread/output primitives.
W32A13_EXE := $(BUILD_DIR)/user/w32a13_msvcrt.exe
ifneq ($(MINGW_CC),)
$(W32A13_EXE): w32/tests/w32a13_msvcrt.c $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -m64 -fno-builtin $< -o $@ \
	    -nostdlib -Wl,--entry=winstart -lkernel32 -lmsvcrt -lgcc
	@echo "  [pe] $@ (W32A-13 msvcrt guest fixture)"
else
$(W32A13_EXE): $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	@echo "  [pe] skipping the W32A-13 fixture (no x86_64-w64-mingw32-gcc)"
	@: > $@
endif

# W32APP_PLAN.md W32A-14 (App gate I: PuTTY): the CI-automatable twin of the
# PuTTY app gate.  Same -nostdlib/winstart contract; links -lkernel32 -luser32
# -ladvapi32 so the console/cursor/class-long/registry surface are GENUINE name
# imports resolved through w32_bind.c, and resolves WS2_32 DYNAMICALLY at run
# time (LoadLibrary+GetProcAddress) exactly as PuTTY does.
W32A14_EXE := $(BUILD_DIR)/user/w32a14_putty.exe
ifneq ($(MINGW_CC),)
$(W32A14_EXE): w32/tests/w32a14_putty.c $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -m64 -fno-builtin $< -o $@ \
	    -nostdlib -Wl,--entry=winstart -lkernel32 -luser32 -ladvapi32 -lgcc
	@echo "  [pe] $@ (W32A-14 PuTTY app-gate guest fixture)"
else
$(W32A14_EXE): $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	@echo "  [pe] skipping the W32A-14 fixture (no x86_64-w64-mingw32-gcc)"
	@: > $@
endif

# W32A-15: the 7-Zip File Manager app-gate guest fixture.  One mingw-w64 TU
# (-nostdlib, --entry=winstart, no CRT) importing the exact KERNEL32/USER32/
# GDI32/COMCTL32/SHELL32/ADVAPI32 surface real 7zFM.exe drives BY NAME, plus an
# embedded RT_BITMAP (a 4bpp packed DIB, 7-Zip's toolbar-strip format) so
# LoadBitmapW walks the real PE resource path.  windres compiles the .rc/.bmp.
# Debian cross tools use the prefixed name.  MSYS2 UCRT64 also installs the
# matching native windres as $(MSYSTEM_PREFIX)/bin/windres; it need not have
# an x86_64-w64-mingw32- prefix next to gcc.
MINGW_WINDRES := $(shell command -v $(patsubst %gcc,%windres,$(MINGW_CC)) 2>/dev/null)
ifeq ($(AURALITE_MSYS),1)
ifeq ($(MINGW_WINDRES),)
MINGW_WINDRES := $(shell command -v $(MSYSTEM_PREFIX)/bin/windres 2>/dev/null)
endif
endif
W32A15_RES := $(BUILD_DIR)/user/w32a15_7zip.res
W32A15_EXE := $(BUILD_DIR)/user/w32a15_7zip.exe
ifneq ($(MINGW_CC),)
$(W32A15_RES): w32/tests/w32a15_7zip.rc w32/tests/w32a15_glyph.bmp $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	@test -n "$(MINGW_WINDRES)" || { echo "[deps] missing matching MinGW windres (MSYS2: pacman -S mingw-w64-ucrt-x86_64-binutils)" >&2; exit 1; }
	$(MINGW_WINDRES) $< -O coff -o $@
$(W32A15_EXE): w32/tests/w32a15_7zip.c $(W32A15_RES) $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -m64 -fno-builtin $< $(W32A15_RES) -o $@ \
	    -nostdlib -Wl,--entry=winstart \
	    -lkernel32 -luser32 -lgdi32 -lcomctl32 -lshell32 -ladvapi32 -lgcc
	@echo "  [pe] $@ (W32A-15 7-Zip FM app-gate guest fixture)"
else
$(W32A15_EXE): $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	@echo "  [pe] skipping the W32A-15 fixture (no x86_64-w64-mingw32-gcc)"
	@: > $@
endif

# W32A-16: the Notepad++ app-gate guest fixture.  One mingw-w64 TU (-nostdlib,
# --entry=winstart, no CRT) importing the exact KERNEL32/USER32/GDI32/COMCTL32/
# SHELL32/SHLWAPI/WININET/SENSAPI/WINTRUST surface real notepad++.exe drives BY
# NAME, walking Notepad++'s single-process paths: the SysTabControl32 tab strip,
# the SHLWAPI Path*/Color* families, the SHCreateItemFromParsingName open path
# (the plan's no-GetOpenFileName surprise), VFS save/reopen, the plugin DLL
# chain, the tray icon, and the offline updater (InternetCrackUrlW +
# WinVerifyTrust + SENSAPI probes).  No embedded resource: unlike 7-Zip, NPP's
# tab/path surface needs no RT_BITMAP.
W32A16_EXE := $(BUILD_DIR)/user/w32a16_npp.exe

# RESIDUE3 C8 (box 3): the live FAIL-CLEAN receipts.  One mingw-w64 TU that
# imports all 35 functions docs/win32.md generates and calls each one, so the
# claim stops being about source code and becomes a receipt from the machine.
#
# CI FIX (b80abca run, 2026-11-07): both fixture PATHS are now declared before
# the mingw conditional, and both rules live inside it.  Declaring
# W32C8_SO_EXE inside the `ifneq` left the variable literally absent on a
# mingw-less runner, so the initrd staging guard `if [ -s $(W32C8_SO_EXE) ]`
# degenerated to `[ -s ]` -- which is TRUE -- and `cp` ran with one operand:
# "missing destination file operand", killing `make iso` on 16 of the 20 CI
# shards.  A guard naming an optional binary must be able to see the name.
W32C8_FC_EXE := $(BUILD_DIR)/user/w32c8_failclean.exe
W32C8_SO_EXE := $(BUILD_DIR)/user/w32c8_static_slice.exe
W32C8_SO_H   := $(BUILD_DIR)/w32_static_slice.h

# RESIDUE3 C8 (box 2, RES-57): the static-only receipts.  The name table is
# generated from the five app ledgers and the two export tables, so the guest
# and the host cannot disagree about what the list is.
#
# Run it with an explicit interpreter: the committed mode of the tool is 0644,
# so `tools/w32_static_slice.py > out` is "Permission denied" (CI Error 126 on
# the three w32 shards) rather than a build.  Local builds hid that for as
# long as a previously generated build/w32_static_slice.h stayed newer than
# its prerequisites.
$(W32C8_SO_H): tools/w32_static_slice.py $(wildcard w32/app_ledger/*.imports) \
               w32/src/w32_bind.c w32/src/w32_stubs_gen.c
	@mkdir -p $(BUILD_DIR)
	AURALITE_BUILD_DIR=$(abspath $(BUILD_DIR)) python3 $< > /dev/null

ifneq ($(MINGW_CC),)
$(W32C8_FC_EXE): w32/tests/w32c8_failclean.c $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -m64 -fno-builtin $< -o $@ \
	    -nostdlib -Wl,--entry=winstart \
	    -lkernel32 -luser32 -lcomdlg32 -ladvapi32 -lcrypt32 -limm32 \
	    -lsensapi -lwintrust -ldwmapi -lgcc
	@echo "  [pe] $@ (RESIDUE3 C8 FAIL-CLEAN live fixture)"

$(W32C8_SO_EXE): w32/tests/w32c8_static_slice.c $(W32C8_SO_H) $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -m64 -fno-builtin -I$(BUILD_DIR) $< -o $@ \
	    -nostdlib -Wl,--entry=winstart -lkernel32 -luser32 -lgcc
	@echo "  [pe] $@ (RESIDUE3 C8 static-only receipts)"
else
$(W32C8_FC_EXE): $(W32_MINGW_STAMP)
	@echo "  [pe] skipping $@ (no x86_64-w64-mingw32-gcc)"; : > $@
$(W32C8_SO_EXE): $(W32C8_SO_H) $(W32_MINGW_STAMP)
	@echo "  [pe] skipping $@ (no x86_64-w64-mingw32-gcc)"; : > $@
endif

# RESIDUE3 C8: the loader's scale, generated from the PE grammar rather than
# copied from a binary.  Audacity 3.7.5 (90932 base relocations, USER-SUPPLIED)
# cannot be committed, so the gate runs an image with its measured SHAPE:
# 90932 DIR64 fixups, a 3-symbol gap across 2 modules, and a HIGHLOW entry the
# loader must refuse by type.  tools/w32_scale_fixture.py writes all three.
W32SCALE_STAMP := $(BUILD_DIR)/user/.w32scale-fixtures
W32SCALE_EXES := $(BUILD_DIR)/user/w32scale.exe $(BUILD_DIR)/user/w32gap.exe \
                 $(BUILD_DIR)/user/w32type3.exe
$(W32SCALE_STAMP): tools/w32_scale_fixture.py
	@mkdir -p $(BUILD_DIR)/user
	@python3 tools/w32_scale_fixture.py --out-dir $(BUILD_DIR)/user
	@touch $@
$(W32SCALE_EXES): $(W32SCALE_STAMP)
	@:
ifneq ($(MINGW_CC),)
$(W32A16_EXE): w32/tests/w32a16_npp.c $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -m64 -fno-builtin $< -o $@ \
	    -nostdlib -Wl,--entry=winstart \
	    -lkernel32 -luser32 -lgdi32 -lcomctl32 -lshell32 -lshlwapi \
	    -lole32 -lwininet -lsensapi -lwintrust -ladvapi32 -lgcc
	@echo "  [pe] $@ (W32A-16 Notepad++ app-gate guest fixture)"
else
$(W32A16_EXE): $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	@echo "  [pe] skipping the W32A-16 fixture (no x86_64-w64-mingw32-gcc)"
	@: > $@
endif

# W32RUN_PLAN.md WR-1: the SHELL32 namespace guest fixture.  One mingw-w64 TU
# (-nostdlib, --entry=winstart, no CRT) that drives the IShellFolder /
# IEnumIDList / PIDL surface the pinned 7zFM.exe imports, through the documented
# COM vtable — the same call path a real consumer takes.  -lshell32 supplies
# SHGetDesktopFolder, -lole32 the CoInitialize/CoTaskMemFree the consumer frees
# PIDLs through, and -luuid the IID_IShellFolder/IEnumIDList/IUnknown GUIDs.
W32WR1_EXE := $(BUILD_DIR)/user/wr1_shellns.exe
ifneq ($(MINGW_CC),)
$(W32WR1_EXE): w32/tests/wr1_shellns.c $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -m64 -fno-builtin $< -o $@ \
	    -nostdlib -Wl,--entry=winstart \
	    -lshell32 -lole32 -luuid -lkernel32 -luser32 -lgcc
	@echo "  [pe] $@ (WR-1 SHELL32 namespace guest fixture)"
else
$(W32WR1_EXE): $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	@echo "  [pe] skipping the WR-1 fixture (no x86_64-w64-mingw32-gcc)"
	@: > $@
endif

# W32A-4: the real-C++ unwinding fixture.  -nostdlib + --entry=winstart like
# the A2 probes (kernel32-only imports, no msvcrt.dll); libstdc++/libgcc come
# in statically, and the TU carries every CRT shim the link needs (see the
# header comment in w32a4_cxx.cpp for the enumerated set).
W32A4_CXX_EXE := $(BUILD_DIR)/user/w32a4_cxx.exe
ifneq ($(MINGW_CXX),)
$(W32A4_CXX_EXE): w32/tests/w32a4_cxx.cpp $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	$(MINGW_CXX) -O1 -m64 -static -ffunction-sections -fdata-sections $< -o $@ \
	    -nostdlib -Wl,--entry=winstart -Wl,--disable-auto-import -Wl,--gc-sections \
	    -lstdc++ -lgcc_eh -lgcc -lkernel32
	@echo "  [pe] $@ (W32A-4 C++ guest fixture)"
else
$(W32A4_CXX_EXE): $(W32_MINGW_STAMP) Makefile
	@mkdir -p $(dir $@)
	@echo "  [pe] skipping the W32A-4 C++ fixture (no compatible freestanding MinGW C++ toolchain)"
	@: > $@
endif

# LX_COMPAT L1: the unmodified Linux guest example.  Built with the
# HOST's own gcc against the host's glibc, -static: the whole point is
# that it is an ordinary Linux x86-64 binary no AuraLite toolchain
# touched.  Like the mingw examples above, the OS build must never
# REQUIRE a linux toolchain (the i386/rv64 tenant builds share this
# Makefile) -- absent gcc leaves a zero-byte placeholder and a loud
# skip, and CI asserts the payload's presence the same way it does for
# w32hello.exe rather than discovering a vacuous gate later.
LX_HOST_CC := $(shell command -v gcc 2>/dev/null)
ifeq ($(AURALITE_MSYS),1)
# MSYS/UCRT gcc emits PE, not Linux ELF/glibc binaries.
LX_HOST_CC :=
endif
LX_HELLO_BIN := $(BUILD_DIR)/user/lx_hello
LX_HOST_STAMP := $(BUILD_DIR)/user/.lxhost-$(if $(LX_HOST_CC),present,absent)

$(LX_HOST_STAMP):
	@mkdir -p $(dir $@)
	@rm -f $(BUILD_DIR)/user/.lxhost-present $(BUILD_DIR)/user/.lxhost-absent
	@touch $@

ifneq ($(LX_HOST_CC),)
$(LX_HELLO_BIN): lx/tests/hello.c $(LX_HOST_STAMP)
	@mkdir -p $(dir $@)
	$(LX_HOST_CC) -static -O2 -Wall -Wextra $< -o $@
	@echo "  [lx] $@ (static Linux glibc example)"
else
$(LX_HELLO_BIN): $(LX_HOST_STAMP)
	@mkdir -p $(dir $@)
	@echo "  [lx] skipping the Linux example (no host gcc for -static)"
	@: > $@
endif

# LX_COMPAT L4: the DYNAMIC rung.  Built with the host gcc's DEFAULT
# flags — Debian gcc links PIE against glibc, so the binary carries a
# PT_INTERP (/lib64/ld-linux-x86-64.so.2) and a NEEDED libc.so.6.  The
# same placeholder-or-payload contract as the static hello: no host gcc
# leaves a zero-byte file, the initrd staging skips it, and the CI
# initrd assert turns the absence into a hard failure.
LX_DYN_HELLO_BIN := $(BUILD_DIR)/user/lx_dyn_hello

ifneq ($(LX_HOST_CC),)
$(LX_DYN_HELLO_BIN): lx/tests/dyn_hello.c $(LX_HOST_STAMP)
	@mkdir -p $(dir $@)
	$(LX_HOST_CC) -O2 -Wall -Wextra $< -o $@
	@echo "  [lx] $@ (dynamic PIE glibc example, Debian gcc default)"
else
$(LX_DYN_HELLO_BIN): $(LX_HOST_STAMP)
	@mkdir -p $(dir $@)
	@echo "  [lx] skipping the dynamic example (no host gcc)"
	@: > $@
endif

.PHONY: lx-dyn
lx-dyn: $(LX_DYN_HELLO_BIN)

# LX_COMPAT L5: the FLAGSHIP rung — an unmodified interpreter.  Stock
# lua 5.4 is fetched from lua.org (SHA-256 pinned, the busybox precedent:
# this repo ships patches, not tarballs) and built with its own
# `make linux` target, which links a PIE against glibc + libm — the
# strongest proof the ladder has: the interpreter itself goes through
# PT_INTERP + ld.so, then runs a real script.  The same
# placeholder-or-payload contract as every other lx payload: a failed
# fetch (or a missing host gcc/make) leaves a zero-byte file and a loud
# skip, and the CI initrd assert turns the absence into a hard failure.
LX_LUA_VER  := 5.4.9
LX_LUA_URL  := https://www.lua.org/ftp/lua-$(LX_LUA_VER).tar.gz
LX_LUA_SHA  := 2335b6c582a52654f94612bf10d2f4672805d05329aa6568b1d8cd9e5c6fb8e6
LX_LUA_DIR  := $(BUILD_DIR)/lx-lua
LX_LUA_TGZ  := $(LX_LUA_DIR)/lua-$(LX_LUA_VER).tar.gz
LX_LUA_SRC  := $(LX_LUA_DIR)/lua-$(LX_LUA_VER)
LX_LUA_BIN  := $(BUILD_DIR)/user/lx_lua
LX_LUA_STAMP := $(BUILD_DIR)/user/.lx_lua-ok

ifeq ($(AURALITE_MSYS),1)
# Lua's `make linux` is a Linux-host build.  Do not package a Windows executable
# or fail the whole image build when this optional guest fixture cannot be made.
$(LX_LUA_STAMP): Makefile
	@mkdir -p $(dir $@)
	@echo "  [lx] skipping Lua Linux fixture on MSYS2 (Linux build host required)"
	@: > $(LX_LUA_BIN)
	@touch $@
else
$(LX_LUA_STAMP): Makefile
	@mkdir -p $(dir $@) $(LX_LUA_DIR)
# CI FIX (b80abca run, 2026-11-07): the fetch below is best-effort BY DESIGN --
# the comment above promises that "a failed fetch leaves a zero-byte file and a
# loud skip".  It did not: `curl` exiting 28 (www.lua.org unreachable from the
# runner, four attempts x 20 s) returned out of the recipe line, so make
# reported `[Makefile:3294: build/user/.lx_lua-ok] Error 28` and killed the
# build before the tolerant second block could write the placeholder.  Two
# shards died on a network hiccup for a payload the tree already treats as
# optional.  The download attempts now end in `|| true`, so the decision is
# made by the SHA-256 check and the placeholder, not by curl's exit status.
	@if [ -s "$(LX_LUA_BIN)" ] || { [ -s "$(LX_LUA_TGZ)" ] && \
	    echo "$(LX_LUA_SHA)  $(LX_LUA_TGZ)" | sha256sum -c --status >/dev/null 2>&1; }; then \
	    :; \
	elif command -v curl >/dev/null 2>&1; then \
	    curl -fsSL --connect-timeout 20 --max-time 180 --retry 3 --retry-delay 5 "$(LX_LUA_URL)" -o $(LX_LUA_TGZ) || true; \
	elif command -v wget >/dev/null 2>&1; then \
	    wget -q -T 20 -t 3 -O $(LX_LUA_TGZ) "$(LX_LUA_URL)" || true; \
	fi
	@if [ -s "$(LX_LUA_BIN)" ]; then \
	    :; \
	elif [ -s "$(LX_LUA_TGZ)" ] && \
	    echo "$(LX_LUA_SHA)  $(LX_LUA_TGZ)" | sha256sum -c --status >/dev/null 2>&1; then \
	    tar -xzf $(LX_LUA_TGZ) -C $(LX_LUA_DIR) && \
	    $(MAKE) -C $(LX_LUA_SRC) linux >/dev/null 2>&1 && \
	    cp $(LX_LUA_SRC)/src/lua $(LX_LUA_BIN); \
	else \
	    echo "  [lx] lua fetch failed or SHA-256 mismatch: $(LX_LUA_URL)"; \
	    : > $(LX_LUA_BIN); \
	fi
	@touch $@
endif

$(LX_LUA_BIN): $(LX_LUA_STAMP)
	@if [ -s $@ ]; then \
	    echo "  [lx] $@ (stock lua $(LX_LUA_VER), dynamic PIE glibc)"; \
	else \
	    echo "  [lx] $@ is a placeholder (see the note above)"; \
	fi

# The aggregate payload target: every /linux binary the ladder stages.
# CI asserts the individual files are in the image (the w32hello.exe
# precedent) rather than trusting this target alone.
.PHONY: lx-payload
lx-payload: $(LX_HELLO_BIN) $(LX_BUSYBOX_BIN) $(LX_DYN_HELLO_BIN) $(LX_LUA_BIN)

# LX_COMPAT L2: the second rung needs a REAL Linux userland binary, and
# the honest source is upstream's own static musl build — unmodified,
# exactly what the ladder promises.  Fetched (curl/wget, pinned by
# SHA-256) rather than vendored: this repo ships patches, not 1.1 MB
# binaries.  The same absent-placeholder contract as the host-gcc hello
# above: no fetch tool or a hash mismatch leaves a zero-byte file and a
# loud skip, and the CI initrd assert turns that into a hard failure
# instead of a vacuous gate.  The stamp depends on the Makefile so a
# changed URL/hash re-verifies even when a placeholder file exists.
LX_BUSYBOX_URL := https://busybox.net/downloads/binaries/1.35.0-x86_64-linux-musl/busybox
# busybox.net is not always reachable from GitHub-hosted runners (run #534:
# 11 of 20 jobs died on "curl: (28) Failed to connect to busybox.net port 443
# after 136503 ms").  The download is pinned by SHA-256, so any copy of the
# same bytes is equally good: try the upstream URL, then the Internet
# Archive's raw snapshot of it (measured byte-identical, 2026-12-07).
LX_BUSYBOX_MIRRORS := $(LX_BUSYBOX_URL) \
    https://web.archive.org/web/2024id_/$(LX_BUSYBOX_URL)
LX_BUSYBOX_SHA := 6e123e7f3202a8c1e9b1f94d8941580a25135382b99e8d3e34fb858bba311348
LX_BUSYBOX_BIN := $(BUILD_DIR)/user/lx_busybox
LX_BUSYBOX_STAMP := $(BUILD_DIR)/user/.lx_busybox-ok

$(LX_BUSYBOX_STAMP): Makefile
	@mkdir -p $(dir $@)
	@if [ -s "$(LX_BUSYBOX_BIN)" ] && \
	    echo "$(LX_BUSYBOX_SHA)  $(LX_BUSYBOX_BIN)" | sha256sum -c --status >/dev/null 2>&1; then \
	    :; \
	elif command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1; then \
	    for u in $(LX_BUSYBOX_MIRRORS); do \
	        rm -f $(LX_BUSYBOX_BIN); \
	        if command -v curl >/dev/null 2>&1; then \
	            curl -fsSL --connect-timeout 20 --max-time 120 --retry 2 --retry-delay 5 \
	                 "$$u" -o $(LX_BUSYBOX_BIN) || true; \
	        else \
	            wget -q -T 20 -t 2 -O $(LX_BUSYBOX_BIN) "$$u" || true; \
	        fi; \
	        if echo "$(LX_BUSYBOX_SHA)  $(LX_BUSYBOX_BIN)" | sha256sum -c --status >/dev/null 2>&1; then \
	            echo "  [lx] busybox fetched from $$u"; break; \
	        fi; \
	        echo "  [lx] busybox fetch from $$u failed; trying the next source"; \
	    done; \
	else \
	    echo "  [lx] skipping busybox (no curl/wget to fetch it)"; \
	    : > $(LX_BUSYBOX_BIN); \
	fi
	@if ! echo "$(LX_BUSYBOX_SHA)  $(LX_BUSYBOX_BIN)" | sha256sum -c --status >/dev/null 2>&1; then \
	    echo "  [lx] busybox fetch failed or SHA-256 mismatch (all sources): $(LX_BUSYBOX_URL)"; \
	    : > $(LX_BUSYBOX_BIN); \
	fi
	@touch $@

$(LX_BUSYBOX_BIN): $(LX_BUSYBOX_STAMP)
	@if [ -s $@ ]; then \
	    echo "  [lx] $@ (upstream static musl busybox 1.35.0)"; \
	else \
	    echo "  [lx] $@ is a placeholder (see the note above)"; \
	fi

.PHONY: lx-tests
lx-tests: $(LX_HELLO_BIN) $(LX_BUSYBOX_BIN)

PETEST_RELOC_EXE := $(BUILD_DIR)/user/petest_reloc.exe

$(PETEST_RELOC_EXE): $(BUILD_DIR)/user/petest.obj
	lld-link -subsystem:console -entry:start -nodefaultlib \
	         -base:0x800000000000 $< -out:$@
	@echo "  [pe] $@ (linked above USER_VADDR_TOP; forces relocation)"

$(BUILD_DIR)/user/petest.obj: w32/tests/petest.asm
	@mkdir -p $(dir $@)
	$(AS) -f win64 $< -o $@

.PHONY: petest
petest: $(PETEST_EXE) $(PETEST_RELOC_EXE)

# Host reference assembler used only while staging SH4 parity objects into
# the bootstrap initrd.  It must be an explicit prerequisite: before SH5d
# this command was called from the initrd recipe without a producing target,
# so a clean tree silently staged no reference objects.
$(BUILD_DIR)/mini-asm: tools/mini-asm/mini-asm.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c99 -O2 -o $@ $<

$(BUILD_DIR)/initrd.tar: Makefile tools/mkinitrd.sh kernel/fs/initrd.h $(BUILD_DIR)/mini-asm \
                         tools/mini-asm/mini-asm.c tools/aulink/aulink.c \
                         $(MBR_DUAL_BIN) $(STAGE2_BIN) \
                         $(if $(wildcard $(SELFHOST_SRC)),$(addprefix $(SELFHOST_SRC)/,$(SELFHOST_TCC_SRCS)) $(SELFHOST_SRC)/config.h $(SELFHOST_SRC)/tccdefs_.h $(wildcard $(SELFHOST_SRC)/*.h)) \
                         tools/selfhost/sh6a_probe.sh tools/selfhost/sh6a_nested.sh \
                         tools/selfhost/sh6a_fail.sh tools/selfhost/sh6a_exit.sh \
                         tools/selfhost/sh6b_probe.sh tools/selfhost/sh6b_fail.sh \
                         tools/selfhost/sh6c_probe.sh tools/selfhost/sh6d_probe.sh \
                         tools/selfhost/sh6e_probe.sh tools/selfhost/sh6e.mk \
                         tools/selfhost/sh6e_stamp.c tools/shmake/shmake.c \
                         tools/selfhost/build.sh tools/selfhost/Selfhost.mk \
                         tools/selfhost/sh6f_boot1.sh tools/selfhost/sh6f_boot2.sh \
                         $(SHMAKE_ELF) $(SH6E_STAMP_ELF) \
                         $(USER_BUILD)/sha256sum.elf $(USER_BUILD)/mkinitrd.elf \
                         $(USER_BUILD)/bootoffsets.elf $(USER_BUILD)/mkiso.elf \
                         $(USER_BUILD)/fsbench.elf \
                         $(SELFHOST_KERNEL_STAGE) \
                         $(RSBR_PARITY_RV_ELF) $(RSBR_PARITY_A64_ELF) \
                         kernel/arch/x86_64/isr_stubs.asm kernel/arch/x86_64/syscall_entry.asm \
                         kernel/arch/x86_64/boot.asm kernel/arch/i386/boot32.asm \
                         $(INIT_ELF) $(HELLO_ELF) $(USER_APPS) $(USER_GL_APPS) $(PETEST_EXE) $(PETEST_RELOC_EXE) $(K32TEST_EXE) $(U32TEST_EXE) $(CRTTEST_EXE) $(TESTDLL) $(W32A1_FIXTURES) $(W32_EXAMPLE_EXE) $(W32_UNSUP_EXE) $(W32A2_EXES) $(W32A12_EXE) $(W32A13_EXE) $(W32A14_EXE) $(W32A15_EXE) $(W32A16_EXE) $(W32SCALE_EXES) $(W32C8_FC_EXE) $(W32C8_SO_EXE) $(W32WR1_EXE) $(W32A3T_EXE) $(W32A3L_EXE) $(W32A4_EXES) $(W32A4_CXX_EXE) $(W32A5_EXE) $(W32A6_EXE) $(W32A7_EXE) $(W32A8_EXE) $(W32A9_EXE) $(W32A10_EXE) $(W32A11_EXE) $(W32A11_PROBE_EXE) $(W32A11_DRAG_EXE) $(W32A11_FILE_EXE) $(W32A11_FILE_SOURCE) $(W32A11_TOKEN_SENDER) $(W32A11_TOKEN_RECEIVER) $(W32A11_THEME_V5) $(W32A11_THEME_V6) w32/tests/w32a11_payload.txt w32/tests/w32a11-é.txt $(LX_HELLO_BIN) $(LX_BUSYBOX_BIN) $(LX_DYN_HELLO_BIN) $(LX_LUA_BIN) lx/tests/dyn_hello.c lx/tests/dyn/sh_cmd.sh lx/tests/lua_script.lua lx/etc/motd lx/etc/zz-ls-probe $(OFFICE_FONTS) $(INIT32_ELF) $(SHELL32_ELF) $(PIE32_ELF) $(INITRV_ELF) $(SHELLRV_ELF) $(INITA64_ELF) $(SHELLA64_ELF) $(FSIORV_ELF) $(FSIOA64_ELF) $(FSIO32_ELF) $(RUSTESRV_ELF) $(RUSTESA64_ELF) $(if $(wildcard $(SELFHOST_SRC)),$(SELFHOST_TCC) $(SELFHOST_LIBTCC1) tools/selfhost/hello.c)
	@rm -rf $(INITRD_DIR)
	@rm -f $@
	@mkdir -p $(INITRD_DIR)/bin $(INITRD_DIR)/apps $(INITRD_DIR)/demos \
	          $(INITRD_DIR)/tests $(INITRD_DIR)/pkg $(INITRD_DIR)/etc \
	          $(INITRD_DIR)/lib/fonts
# Binaries are stripped into the image: the BIOS boot path reserves a 32 MiB
# slot for initrd.tar (see mkisoimage_dual.sh) and the full userland with
# symbol tables -- plus the self-host closure when staged -- does not fit it.
# Unstripped ELFs stay in build/user for
# debugging; nothing in the OS reads user-space symtabs at runtime.
	@strip -s $(INIT_ELF) -o $(INITRD_DIR)/bin/init
# RESIDUE2 T1: /bin/sh is init in script mode (see main() in init.c).  The
# kernel's "#!" binfmt_script rewrites script execve into an execve of the
# named interpreter, and every script in the tree names /bin/sh; a hard link
# keeps it one inode (the initrd tar stores it as a type-'1' entry, exactly
# like /linux/bin/sh -> dash).
	@ln -f $(INITRD_DIR)/bin/init $(INITRD_DIR)/bin/sh
	@strip -s $(HELLO_ELF) -o $(INITRD_DIR)/bin/hello
# DETERMINISM (found by the W32A-8 full-suite gate): insttest's chmod-refusal
# probe depends on initrd /bin/hello arriving WITHOUT execute bits ("its
# stored mode has no execute bits" -- see userspace/tests/insttest/insttest.c).
# strip -o preserves the input mode, and the input mode is the host linker's
# choice: ld.lld 19 emits 0755, older lld emitted 0644, so the policy test
# flipped with the toolchain version.  Pin the documented precondition here
# so the tar entry is 0644 (guest vnode 0444) on every host.  Exec in the
# guest never consults the bit (initrd vnodes are 0555 for every other /bin
# program and `run apm` works), so nothing else changes.
	@chmod 0644 $(INITRD_DIR)/bin/hello
	@strip -s $(SHMAKE_ELF) -o $(INITRD_DIR)/bin/shmake
	@strip -s $(SH6E_STAMP_ELF) -o $(INITRD_DIR)/tests/sh6e_stamp
# SELFHOST SH7a: the in-guest hash tool lands on the search PATH as a normal
# /bin program, so `sh build.sh` can verify build products by name.
	@strip -s $(USER_BUILD)/sha256sum.elf -o $(INITRD_DIR)/bin/sha256sum
# FSMODERN M0: the filesystem benchmark runs in-guest, where the disk is real.
	@strip -s $(USER_BUILD)/fsbench.elf -o $(INITRD_DIR)/bin/fsbench
# SELFHOST SH7b: the in-guest USTAR writer lands on the search PATH as
# /bin/mkinitrd so `sh build.sh initrd` can re-pack the image with no host
# tar in the loop.
	@strip -s $(USER_BUILD)/mkinitrd.elf -o $(INITRD_DIR)/bin/mkinitrd
# SELFHOST SH7c: the in-guest boot_info_t offset generator/verifier.
	@strip -s $(USER_BUILD)/bootoffsets.elf -o $(INITRD_DIR)/bin/bootoffsets
# SELFHOST SH7d: the in-guest MBR+GPT+FAT32 ESP writer lands on the search
# PATH as /bin/mkiso so `sh build.sh iso` can build the image with no host
# mformat/mcopy/python in the loop.
	@strip -s $(USER_BUILD)/mkiso.elf -o $(INITRD_DIR)/bin/mkiso
	@strip -s $(USER_BUILD)/lxrun.elf -o $(INITRD_DIR)/bin/lxrun
	@for p in apm play sysinfo; do \
	    strip -s $(USER_BUILD)/$$p.elf -o $(INITRD_DIR)/bin/$$p; done
	@for p in $(INITRD_APPS); do \
	    strip -s $(USER_BUILD)/$$p.elf -o $(INITRD_DIR)/apps/$$p; done
	@for p in $(INITRD_DEMOS); do \
	    strip -s $(USER_BUILD)/$$p.elf -o $(INITRD_DIR)/demos/$$p; done
	@for p in $(INITRD_TESTS); do \
	    strip -s $(USER_BUILD)/$$p.elf -o $(INITRD_DIR)/tests/$$p; done
# SELFHOST SH1: stage the guest toolchain when present (make selfhost-deps
# selfhost-tcc).  Binary -> /bin/tcc; tcc's own headers and the guest
# libtcc1.a live under /apps/tcc (CONFIG_TCCDIR, compiled into tcc.c).
# SELFHOST SH2: stage the userland SOURCES the guest tcc rebuilds, under
# /src (libc sources+headers, the C-only crt0/syscall glue, and the apps
# the SH2 gate rebuilds).  Only .c/.s/.h — the NASM files stay out; tcc_crt0.s
# replaces them (crt0.asm, syscall.asm, sigreturn.asm).
#
# SELFHOST SH5d extends that closure with kernel/, drivers/, boot/, w32/,
# kernel.ld, init.elf and C twins of the three generated-header tools.  They
# live under /src at their repository paths, so the source's existing
# #include "kernel/..." / "build/..." conventions remain valid with -I/src
# and a writable /tmp/sh5d/build overlay.  The complete stage is intentional:
# the guest, not a host compiler, turns every x86_64 kernel source into the
# final /fat/KERNEL.ELF.
# The SDF atlas is baked into the staged GUI link input instead. Do not put
# the link input or loose atlas in the initrd: they exceed its BIOS budget.
	@set -e; if [ -f "$(SELFHOST_TCC)" ]; then \
	    strip -s $(SELFHOST_TCC) -o $(INITRD_DIR)/bin/tcc; \
	    mkdir -p $(INITRD_DIR)/apps/tcc/include; \
	    cp -r $(SELFHOST_SRC)/include/. $(INITRD_DIR)/apps/tcc/include/; \
	    cp "$(SELFHOST_LIBTCC1)" "$(INITRD_DIR)"/apps/tcc/libtcc1.a; \
	    cp tools/selfhost/hello.c $(INITRD_DIR)/tests/selfhost_hello.c; \
	    cp tools/selfhost/stdint.h $(INITRD_DIR)/apps/tcc/include/stdint.h; \
	    mkdir -p $(INITRD_DIR)/src/libc/include $(INITRD_DIR)/src/libc/src \
	             $(INITRD_DIR)/src/apps $(INITRD_DIR)/src/selfhost; \
	    cp -r lib/libc/include/. $(INITRD_DIR)/src/libc/include/; \
	    find $(INITRD_DIR)/src/libc/include -name '*.h' -exec \
	        sed -i 's|#include "\.\./|#include "|' {} +; \
	    cp lib/libc/src/*.c $(INITRD_DIR)/src/libc/src/; \
	    cp tools/selfhost/tcc_crt0.s $(INITRD_DIR)/src/libc/tcc_crt0.s; \
	    cp tools/selfhost/tcc_builtins.c $(INITRD_DIR)/src/libc/tcc_builtins.c; \
	    cp tools/selfhost/tcc_closure_runtime.c $(INITRD_DIR)/src/libc/tcc_closure_runtime.c; \
	    cp lib/libc/src/*.asm $(INITRD_DIR)/src/libc/src/; \
	    mkdir -p $(INITRD_DIR)/src/libc/crt; \
	    cp lib/libc/crt/*.asm $(INITRD_DIR)/src/libc/crt/; \
	    cp userspace/apps/sysinfo/sysinfo.c $(INITRD_DIR)/src/apps/sysinfo.c; \
	    cp userspace/apps/editor/editor.c $(INITRD_DIR)/src/apps/editor.c; \
    cp tools/selfhost/userland_ok.c $(INITRD_DIR)/src/apps/userland_ok.c; \
    cp tools/aulink/aulink.c $(INITRD_DIR)/src/aulink.c; \
    cp tools/shmake/shmake.c $(INITRD_DIR)/src/shmake.c; \
    cp lib/libc/user.ld $(INITRD_DIR)/src/libc/user.ld; \
    cp tools/mini-asm/mini-asm.c $(INITRD_DIR)/src/mini-asm.c; \
    cp -a kernel drivers boot w32 $(INITRD_DIR)/src/; \
    rm -f $(INITRD_DIR)/src/$(GUI_ATLAS); \
    cp kernel.ld $(INITRD_DIR)/src/kernel.ld; \
    cp $(INIT_ELF) $(INITRD_DIR)/src/selfhost/init.elf; \
    cp tools/gen_asm_offsets.c tools/gen_user_binary.c \
       tools/gen_ap_trampoline_inc.c $(INITRD_DIR)/src/selfhost/; \
    mkdir -p $(INITRD_DIR)/src/selfhost/ref; \
    cp kernel/arch/x86_64/isr_stubs.asm kernel/arch/x86_64/syscall_entry.asm \
       kernel/arch/x86_64/boot.asm $(INITRD_DIR)/src/selfhost/; \
    cp $(BUILD_DIR)/asm_offsets.inc $(INITRD_DIR)/src/selfhost/asm_offsets.inc; \
    for f in isr_stubs syscall_entry boot; do \
        $(BUILD_DIR)/mini-asm --file-sym /src/selfhost/$$f.asm \
            -f elf64 -I . -I $(BUILD_DIR)/ \
            kernel/arch/x86_64/$$f.asm -o $(INITRD_DIR)/src/selfhost/ref/$$f.o; \
    done; \
    mkdir -p $(INITRD_DIR)/src/tcc; \
    cp $(addprefix $(SELFHOST_SRC)/,$(SELFHOST_TCC_SRCS)) \
       $(INITRD_DIR)/src/tcc/; \
    cp tools/selfhost/tcc_glue.c $(INITRD_DIR)/src/tcc/tcc_glue.c; \
    cp $(SELFHOST_SRC)/config.h $(SELFHOST_SRC)/tccdefs_.h \
       $(INITRD_DIR)/src/tcc/; \
    cp $(SELFHOST_SRC)/stab.def $(SELFHOST_SRC)/tcctools.c \
       $(INITRD_DIR)/src/tcc/; \
    cp $(SELFHOST_SRC)/*.h $(INITRD_DIR)/src/tcc/; \
    cp -r $(SELFHOST_SRC)/include $(INITRD_DIR)/src/tcc/include; \
    bash tools/selfhost/gen_kernel_build.sh > \
       $(INITRD_DIR)/src/selfhost/kernel_build.sh.tmp; \
    mv $(INITRD_DIR)/src/selfhost/kernel_build.sh.tmp \
       $(INITRD_DIR)/src/selfhost/kernel_build.sh; \
	    echo "[selfhost] staged guest tcc + SH5d kernel source closure into initrd"; \
	else \
	    echo "[selfhost] guest tcc absent -- run 'make selfhost-deps selfhost-tcc' to include it"; \
	fi
# OFFICE_PLAN OF1: the two bitmap faces the suite sets text in.  They are DATA,
# not binaries: the office applications load them at runtime through libaoglyph,
# which is the point -- a user can drop a third BDF into /lib/fonts and see it
# without rebuilding anything.
	@cp userspace/office/fonts/ao_sans_11.bdf userspace/office/fonts/ao_mono_16.bdf \
	      $(INITRD_DIR)/lib/fonts/
# OFFICE_PLAN OF3 closure: the Writer's test chart, decoded in the guest by
# the same wv_image the browser uses and blitted into the page view.
	@cp userspace/office/assets/chart.png $(INITRD_DIR)/lib/chart.png
	@cp userspace/office/assets/demo.aosheet $(INITRD_DIR)/lib/demo.aosheet
# SELFHOST SH6a: the shell's own test scripts, staged under /tests.
# Unconditional, unlike the guest tcc above: they need no fetched dependency,
# so the SH6a gate runs on a plain `make iso` and is not skipped on a tree
# without the toolchain.  They are data, not programs -- the shell reads them,
# nothing execs them.
	@cp tools/selfhost/sh6a_probe.sh tools/selfhost/sh6a_nested.sh \
	      tools/selfhost/sh6a_fail.sh tools/selfhost/sh6a_exit.sh \
	      tools/selfhost/sh6b_probe.sh tools/selfhost/sh6b_fail.sh \
	      tools/selfhost/sh6c_probe.sh tools/selfhost/sh6d_probe.sh \
	      tools/selfhost/sh6e_probe.sh tools/selfhost/sh6e.mk \
	      tools/selfhost/build.sh tools/selfhost/Selfhost.mk \
	      tools/selfhost/sh6f_boot1.sh tools/selfhost/sh6f_boot2.sh \
	      tools/selfhost/sh7a_probe.sh tools/selfhost/sh7b_probe.sh \
	      tools/selfhost/sh7c_probe.sh tools/selfhost/sh7d_probe.sh \
	      tools/selfhost/sh7e_probe.sh tools/selfhost/sh8_closure.sh \
	      $(INITRD_DIR)/tests/
	@cp tools/selfhost/Selfhost.mk $(INITRD_DIR)/tests/sh6f.mk
	@cp tools/selfhost/build.sh $(INITRD_DIR)/tests/build.sh
# SELFHOST SH7d: stage the boot blobs the in-guest mkiso splices (the dual
# MBR and Stage 2 flat binary), so the SH7d probe can assemble a real hybrid
# image entirely in-guest and hand the resulting bytes to be booted.
	@cp "$(MBR_DUAL_BIN)" "$(INITRD_DIR)"/tests/mbr_dual.bin
	@cp $(STAGE2_BIN)   $(INITRD_DIR)/tests/stage2.bin
# Package archives apm installs from (SDK_PLAN phase S4).
#
# These used to be `cp foo.elf foo.pkg` -- a renamed executable with no
# metadata, so apm could not report what it was about to install nor detect a
# truncated file.  They are real .apkg packages now: a short textual header
# with name, version, description, size and CRC-32, followed by the ELF.
	@$(MAKE) --no-print-directory $(MKAPKG) >/dev/null
	@$(MKAPKG) -n matrix -v 1.0 -d "Matrix digital rain screen simulation" \
	           -o $(INITRD_DIR)/pkg/matrix.apkg $(USER_BUILD)/matrix.elf >/dev/null
	@$(MKAPKG) -n life -v 1.2 -d "Conway's Game of Life simulation" \
	           -o $(INITRD_DIR)/pkg/life.apkg $(USER_BUILD)/life.elf >/dev/null
	@$(MKAPKG) -n fetch -v 2.1 -d "System information fetch utility" \
	           -o $(INITRD_DIR)/pkg/fetch.apkg $(USER_BUILD)/fetch.elf >/dev/null
# A deliberately corrupted package, so the integration suite can prove a bad
# checksum is REFUSED and leaves nothing behind.  Testing only the happy path
# would leave the verification untested, which is the half that matters.
	@cp $(INITRD_DIR)/pkg/fetch.apkg $(INITRD_DIR)/pkg/broken.apkg
	@printf 'X' | dd of=$(INITRD_DIR)/pkg/broken.apkg bs=1 seek=200 conv=notrunc \
	              status=none
# The PE32+ loader fixture (W32-3).  Not stripped: `strip` does not handle PE,
# and at 3 KiB it costs nothing in the 32 MiB initrd slot.
	@cp "$(PETEST_EXE)" "$(INITRD_DIR)"/tests/petest.exe
# The same image with its subsystem field forced to EFI_APPLICATION (10), so
# the integration test can prove a firmware binary is REFUSED rather than run.
# Patched here rather than assembled separately: one byte apart from the good
# image is what makes the negative result attributable.
	@python3 tools/mk_pe_efi_variant.py $(PETEST_EXE) \
	         $(INITRD_DIR)/tests/petest_efi.exe
# The same program LINKED at a base the loader cannot honour, so the base
# relocation path is exercised.  0x800000000000 is above USER_VADDR_TOP
# (0x800000000000), so the preferred base is always rejected and the image is
# moved to PE_FALLBACK_BASE.  It must still print the identical marker, which
# is only possible if the .data pointer was fixed up correctly.
	@cp "$(PETEST_RELOC_EXE)" "$(INITRD_DIR)"/tests/petest_reloc.exe
	@cp "$(K32TEST_EXE)" "$(INITRD_DIR)"/tests/k32test.exe
	@cp "$(U32TEST_EXE)" "$(INITRD_DIR)"/tests/u32test.exe
	@cp "$(CRTTEST_EXE)" "$(INITRD_DIR)"/tests/crttest.exe
	@cp "$(W32A3T_EXE)" "$(INITRD_DIR)"/tests/w32a3_threads.exe
	@cp "$(W32A3L_EXE)" "$(INITRD_DIR)"/tests/w32a3_tls.exe
	@cp "$(W32A5_EXE)" "$(INITRD_DIR)"/tests/w32a5_win.exe
	@cp "$(W32A6_EXE)" "$(INITRD_DIR)"/tests/w32a6_dlg.exe
	@cp "$(W32A7_EXE)" "$(INITRD_DIR)"/tests/w32a7_gdi.exe
	@cp "$(W32A8_EXE)" "$(INITRD_DIR)"/tests/w32a8_comctl32.exe
	@cp "$(W32A9_EXE)" "$(INITRD_DIR)"/tests/w32a9_registry.exe
	@cp "$(W32A10_EXE)" "$(INITRD_DIR)"/tests/w32a10_furniture.exe
	@cp "$(W32A11_EXE)" "$(INITRD_DIR)"/tests/w32a11_core.exe
	@cp "$(W32A11_PROBE_EXE)" "$(INITRD_DIR)"/tests/w32a11_probe.exe
	@cp "$(W32A11_DRAG_EXE)" "$(INITRD_DIR)"/tests/w32a11_drag.exe
	@cp "$(W32A11_THEME_V5)" "$(INITRD_DIR)"/tests/w32a11_theme_v5.exe
	@cp "$(W32A11_THEME_V6)" "$(INITRD_DIR)"/tests/w32a11_theme_v6.exe
	@cp "$(W32A11_FILE_EXE)" "$(INITRD_DIR)"/tests/w32a11_file_receiver.exe
	@strip -s $(W32A11_FILE_SOURCE) -o $(INITRD_DIR)/tests/w32a11_native_drop
	@strip -s $(W32A11_TOKEN_SENDER) -o $(INITRD_DIR)/tests/w32a11_token_sender
	@strip -s $(W32A11_TOKEN_RECEIVER) -o $(INITRD_DIR)/tests/w32a11_token_receiver
	@cp w32/tests/w32a11_payload.txt $(INITRD_DIR)/tests/w32a11_payload.txt
	@cp w32/tests/w32a11-é.txt $(INITRD_DIR)/tests/w32a11-é.txt
	@for f in $(W32A4_NAMES); do cp $(BUILD_DIR)/user/w32a4_$$f.exe $(INITRD_DIR)/tests/w32a4_$$f.exe; done
	@if [ -s "$(W32A4_CXX_EXE)" ]; then cp "$(W32A4_CXX_EXE)" "$(INITRD_DIR)"/tests/w32a4_cxx.exe; fi
	@cp "$(TESTDLL)" "$(INITRD_DIR)"/tests/testdll.dll
# W32A-1: 7 DLLs + 15 exes.  Basenames are preserved because the
# loader resolves dependency names against the exe's directory.
	@for f in $(W32A1_FIXTURES); do \
	    cp $$f $(INITRD_DIR)/tests/; \
	done
	@if [ -s "$(W32_EXAMPLE_EXE)" ]; then \
	    cp "$(W32_EXAMPLE_EXE)" "$(INITRD_DIR)"/tests/w32hello.exe; fi
	@if [ -s "$(W32_UNSUP_EXE)" ]; then \
	    cp "$(W32_UNSUP_EXE)" "$(INITRD_DIR)"/tests/w32unsup.exe; fi
# W32A-2: the seven guest fixtures, basename-preserved like W32A-1.
	@for f in $(W32A2_EXES); do \
	    if [ -s $$f ]; then cp $$f $(INITRD_DIR)/tests/; fi; \
	done
# W32A-12: the WinSock guest fixture, basename-preserved.
	@if [ -s "$(W32A12_EXE)" ]; then cp "$(W32A12_EXE)" "$(INITRD_DIR)"/tests/w32a12_winsock.exe; fi
# W32A-13: the msvcrt guest fixture, basename-preserved.
	@if [ -s "$(W32A13_EXE)" ]; then cp "$(W32A13_EXE)" "$(INITRD_DIR)"/tests/w32a13_msvcrt.exe; fi
# W32A-14: the PuTTY app-gate guest fixture, basename-preserved.
	@if [ -s "$(W32A14_EXE)" ]; then cp "$(W32A14_EXE)" "$(INITRD_DIR)"/tests/w32a14_putty.exe; fi
# W32A-15: the 7-Zip FM app-gate guest fixture, basename-preserved.
	@if [ -s "$(W32A15_EXE)" ]; then cp "$(W32A15_EXE)" "$(INITRD_DIR)"/tests/w32a15_7zip.exe; fi
# W32A-16: the Notepad++ app-gate guest fixture, basename-preserved.
	@if [ -s "$(W32A16_EXE)" ]; then cp "$(W32A16_EXE)" "$(INITRD_DIR)"/tests/w32a16_npp.exe; fi
# RESIDUE3 C8: the scale fixtures (generated, always present).
	@for f in $(W32SCALE_EXES); do cp $$f $(INITRD_DIR)/tests/; done
# DOOM_PLAN.md D7: the Win32 DOOM build, when someone has made it.  NOT a
# prerequisite: `make doom-win` fetches GPL sources, and the default image
# must not do that on its own.
	@if [ -s "$(DOOM_W32_EXE)" ]; then cp "$(DOOM_W32_EXE)" "$(INITRD_DIR)"/tests/doom_w32.exe; fi
# RESIDUE3 C8: the live FAIL-CLEAN fixture (35 functions) and the static-only
# receipts (820 pairs).
	@if [ -s "$(W32C8_FC_EXE)" ]; then cp "$(W32C8_FC_EXE)" "$(INITRD_DIR)"/tests/w32c8_failclean.exe; fi
	@if [ -s "$(W32C8_SO_EXE)" ]; then cp "$(W32C8_SO_EXE)" "$(INITRD_DIR)"/tests/w32c8_static_slice.exe; fi
# WR-1: the SHELL32 namespace guest fixture, basename-preserved.
	@if [ -s "$(W32WR1_EXE)" ]; then cp "$(W32WR1_EXE)" "$(INITRD_DIR)"/tests/wr1_shellns.exe; fi
# LX_COMPAT L1: the /linux subtree is the personality's namespace --
# stage the host-built static hello under it so the prefix rule and the
# gate case exercise a real Linux binary.
	@mkdir -p $(INITRD_DIR)/linux/tests
	@if [ -s "$(LX_HELLO_BIN)" ]; then \
	    cp "$(LX_HELLO_BIN)" "$(INITRD_DIR)"/linux/tests/hello; fi
# LX_COMPAT L2: the /linux userland — upstream's static busybox under
# /linux/bin (applet dispatch is argv[1], so one binary is ls, cat and
# echo at once), and a small /linux/etc the gate can cat and list.  The
# text files stage unconditionally; busybox follows its own
# placeholder-or-payload rule above.
	@mkdir -p $(INITRD_DIR)/linux/etc
	@cp lx/etc/motd $(INITRD_DIR)/linux/etc/motd
	@cp lx/etc/zz-ls-probe $(INITRD_DIR)/linux/etc/zz-ls-probe
	@if [ -s "$(LX_BUSYBOX_BIN)" ]; then \
	    mkdir -p $(INITRD_DIR)/linux/bin; \
	    cp "$(LX_BUSYBOX_BIN)" "$(INITRD_DIR)"/linux/bin/busybox; \
	    ln -f $(INITRD_DIR)/linux/bin/busybox $(INITRD_DIR)/linux/bin/cat; \
	    ln -f $(INITRD_DIR)/linux/bin/busybox $(INITRD_DIR)/linux/bin/ls; \
	    ln -f $(INITRD_DIR)/linux/bin/busybox $(INITRD_DIR)/linux/bin/sleep; fi
# LX_COMPAT L3: the ash ladder script and its applet hard links.  This
# busybox build has SH_STANDALONE off (measured: `PATH=/nonexistent ash -c
# 'cat /x'` answers "not found"), so the shell resolves cat/ls/sleep through
# PATH and execve's them — the hard links above let ash find them at
# /linux/bin/NAME, where argv[0]'s basename makes busybox dispatch the
# applet, and the /linux prefix keeps the personality.  The tar step stores
# the links as USTAR type-'1' entries sharing the busybox data offset, so the
# payload does not grow by three busybox copies.  The script is staged
# unconditionally (a text file like motd); the gate only runs it when
# busybox is present.
	@cp lx/tests/ash_script.sh $(INITRD_DIR)/linux/tests/ash_script.sh
# LX_COMPAT L4: the dynamic ladder.  hello (host gcc default: PIE glibc)
# lands in /linux/tests/dyn/; a glibc SHELL (host dash) lands at
# /linux/bin/dash with a hard link at /linux/bin/sh (argv[0] basename
# dispatch, the same tar type-'1' link the busybox applets use).  The
# dynamic loader and libc are copied (symlinks dereferenced) to the paths
# PT_INTERP and ld.so's default search expect: /lib64/ld-linux-x86-64.so.2
# and /lib/x86_64-linux-gnu/libc.so.6.  Everything follows the
# placeholder-or-payload rule: a host without dash/ld-linux/libc stages
# nothing and the gate skips like it does for busybox.
	@mkdir -p $(INITRD_DIR)/linux/tests/dyn
	@cp lx/tests/dyn/sh_cmd.sh $(INITRD_DIR)/linux/tests/dyn/sh_cmd.sh
	@if [ -s "$(LX_DYN_HELLO_BIN)" ]; then \
	    cp "$(LX_DYN_HELLO_BIN)" "$(INITRD_DIR)"/linux/tests/dyn/hello; fi
	@if [ -r /usr/bin/dash ]; then \
	    mkdir -p $(INITRD_DIR)/linux/bin; \
	    cp -L /usr/bin/dash $(INITRD_DIR)/linux/bin/dash; \
	    ln -f $(INITRD_DIR)/linux/bin/dash $(INITRD_DIR)/linux/bin/sh; fi
	@mkdir -p $(INITRD_DIR)/lib64 $(INITRD_DIR)/lib/x86_64-linux-gnu
	@if [ -r /lib64/ld-linux-x86-64.so.2 ]; then \
	    cp -L /lib64/ld-linux-x86-64.so.2 \
	          $(INITRD_DIR)/lib64/ld-linux-x86-64.so.2; fi
	@if [ -r /lib/x86_64-linux-gnu/libc.so.6 ]; then \
	    cp -L /lib/x86_64-linux-gnu/libc.so.6 \
	          $(INITRD_DIR)/lib/x86_64-linux-gnu/libc.so.6; fi
# LX_COMPAT L5: the flagship interpreter.  Stock lua 5.4 (the lx-payload
# target above) lands at /linux/tests/lua, its script alongside; lua's
# NEEDED libm.so.6 joins the loader library set staged for L4.  The
# placeholder-or-payload rule again: a host that could not build lua
# stages nothing and the gate skips.
	@cp lx/tests/lua_script.lua $(INITRD_DIR)/linux/tests/lua_script.lua
	@if [ -s "$(LX_LUA_BIN)" ]; then \
	    cp "$(LX_LUA_BIN)" "$(INITRD_DIR)"/linux/tests/lua; fi
	@if [ -r /lib/x86_64-linux-gnu/libm.so.6 ]; then \
	    cp -L /lib/x86_64-linux-gnu/libm.so.6 \
	          $(INITRD_DIR)/lib/x86_64-linux-gnu/libm.so.6; fi
# W32-7 hostile fixtures: a forwarder export, and a DllMain that fails.
	@python3 tools/mk_dll_variants.py --forwarder $(TESTDLL) \
	         $(INITRD_DIR)/tests/fwddll.dll
	@python3 tools/mk_dll_variants.py --dllmain-fails $(TESTDLL) \
	         $(INITRD_DIR)/tests/baddll.dll
# The same image with its first TLS callback pointed outside the image
# (W32-6 hostile gate): the loader must refuse to call through it.
	@python3 tools/mk_pe_badtls.py $(CRTTEST_EXE) \
	         $(INITRD_DIR)/tests/crtbad.exe
# The same image with its WNDPROC pointed outside the image (W32-5 hostile
# gate): dispatching to it must kill only that process, and the compositor
# must reap the window it had already created.
	@python3 tools/mk_pe_badwndproc.py $(U32TEST_EXE) \
	         $(INITRD_DIR)/tests/u32bad.exe
	@printf 'AuraLite OS\nfilesystem layout: see docs/filesystem.md\n' \
	    > $(INITRD_DIR)/etc/motd
# HOME_PLAN H0: the user database.  A text file, not code -- adding a user
# is editing this file.  The kernel parses it once at boot (kernel/fs/home.c)
# and getpwuid()/getpwnam() answer from the parsed table.  The home
# directories under /home are created at boot by the same file, so this
# recipe only has to ship the records.
# root's home is /home/root, NOT /root, and the difference is load-bearing:
# /root would live on the read-only initrd (EROFS on the first save), and
# the shell runs as uid 0 -- so a user typing `cd ~` would land in a
# directory that cannot hold a note.  The /root path is H1's migration
# (an alias or a symlink once the initrd root is writable).
	@printf 'root:x:0:0:root:/home/root:/bin/sh\n' \
	    > $(INITRD_DIR)/etc/passwd
	@printf 'user:x:1000:1000:AuraLite user:/home/user:/bin/sh\n' \
	    >> $(INITRD_DIR)/etc/passwd
# I386_PLAN I5: the 32-bit userland, in the SAME archive under /bin32.
# One initrd serves both kernels; each kernel's ELF loader refuses the
# other's class, and the path split means neither can even try.
	@mkdir -p $(INITRD_DIR)/bin32
	@strip -s $(INIT32_ELF) -o $(INITRD_DIR)/bin32/init32
	@strip -s $(PIE32_ELF) -o $(INITRD_DIR)/bin32/pie32
	@strip -s $(SHELL32_ELF) -o $(INITRD_DIR)/bin32/shell32
	@strip -s $(FSIO32_ELF) -o $(INITRD_DIR)/bin32/fsio
# RISCV_PLAN V5: the rv64 userland, THIRD tenant under /binrv.  GNU
# strip does not speak EM_RISCV; llvm-strip is part of the clang
# toolchain the build already requires.
	@mkdir -p $(INITRD_DIR)/binrv
	@llvm-strip-19 -s $(INITRV_ELF) -o $(INITRD_DIR)/binrv/init 2>/dev/null || \
	    llvm-strip -s $(INITRV_ELF) -o $(INITRD_DIR)/binrv/init
	@llvm-strip-19 -s $(SHELLRV_ELF) -o $(INITRD_DIR)/binrv/smallsh 2>/dev/null || \
	    llvm-strip -s $(SHELLRV_ELF) -o $(INITRD_DIR)/binrv/smallsh
	@llvm-strip-19 -s $(FSIORV_ELF) -o $(INITRD_DIR)/binrv/fsio 2>/dev/null || \
	    llvm-strip -s $(FSIORV_ELF) -o $(INITRD_DIR)/binrv/fsio
	@llvm-strip-19 -s $(RUSTESRV_ELF) -o $(INITRD_DIR)/binrv/rustes 2>/dev/null || \
	    llvm-strip -s $(RUSTESRV_ELF) -o $(INITRD_DIR)/binrv/rustes
	@llvm-strip-19 -s $(RSBR_PARITY_RV_ELF) -o $(INITRD_DIR)/binrv/rsbr_parity 2>/dev/null || \
	    llvm-strip -s $(RSBR_PARITY_RV_ELF) -o $(INITRD_DIR)/binrv/rsbr_parity
# ARM64_PLAN A5b: the aarch64 userland, FOURTH tenant under /bina64.
# Same llvm-strip note as /binrv (GNU strip does not speak EM_AARCH64
# reliably either; llvm-strip ships with clang).
	@mkdir -p $(INITRD_DIR)/bina64
	@llvm-strip-19 -s $(INITA64_ELF) -o $(INITRD_DIR)/bina64/init 2>/dev/null || \
	    llvm-strip -s $(INITA64_ELF) -o $(INITRD_DIR)/bina64/init
	@llvm-strip-19 -s $(SHELLA64_ELF) -o $(INITRD_DIR)/bina64/smallsh 2>/dev/null || \
	    llvm-strip -s $(SHELLA64_ELF) -o $(INITRD_DIR)/bina64/smallsh
	@llvm-strip-19 -s $(FSIOA64_ELF) -o $(INITRD_DIR)/bina64/fsio 2>/dev/null || \
	    llvm-strip -s $(FSIOA64_ELF) -o $(INITRD_DIR)/bina64/fsio
	@llvm-strip-19 -s $(RUSTESA64_ELF) -o $(INITRD_DIR)/bina64/rustes 2>/dev/null || \
	    llvm-strip -s $(RUSTESA64_ELF) -o $(INITRD_DIR)/bina64/rustes
	@llvm-strip-19 -s $(RSBR_PARITY_A64_ELF) -o $(INITRD_DIR)/bina64/rsbr_parity 2>/dev/null || \
	    llvm-strip -s $(RSBR_PARITY_A64_ELF) -o $(INITRD_DIR)/bina64/rsbr_parity
# Pinned trust store (REALINTERNET_PLAN X2): shipped in the image so the
# HTTPS client can validate server chains against it.
	@mkdir -p $(INITRD_DIR)/etc/ssl
	@cp etc/ssl/roots.pem $(INITRD_DIR)/etc/ssl/roots.pem
# SDK examples (SDK_PLAN S2).  Built from the STAGED SDK, never from the
# source tree, and shipped so that test_sdk_examples.sh can run them.  If the
# SDK stops being sufficient to build an application, the image build fails
# here rather than a user discovering it.
	@$(MAKE) --no-print-directory sdk >/dev/null
	@for ex in hello-app gui-app; do \
	    $(MAKE) --no-print-directory -C examples/$$ex \
	            AURALITE_SDK=$(SDK_DIR_ABS) >/dev/null; \
	    strip -s examples/$$ex/$$ex.elf -o $(INITRD_DIR)/apps/$$ex; \
	done
	@bash tools/mkinitrd.sh $(INITRD_DIR) $@

run: iso
	@bash tools/run_qemu.sh "$(ISO_IMAGE)" "$(RESOLUTION)"

run-usb-msc: iso
	@bash tools/run_qemu_usb_msc.sh $(ISO_IMAGE)

debug: iso
	@echo "Attach with: gdb $(KERNEL_ELF) -ex 'target remote :1234'"
	@bash tools/debug_qemu.sh $(ISO_IMAGE)

# ---- Host-side unit tests (built with the host compiler, no freestanding) ----
UNIT_TESTS   := $(BUILD_DIR)/test_glmath $(BUILD_DIR)/test_glstate \
                $(BUILD_DIR)/test_glimm $(BUILD_DIR)/test_glraster \
                $(BUILD_DIR)/test_glclip $(BUILD_DIR)/test_gllight \
                $(BUILD_DIR)/test_gltex $(BUILD_DIR)/test_gltex2 \
                $(BUILD_DIR)/test_glarray \
                $(BUILD_DIR)/test_glu $(BUILD_DIR)/test_glbackend \
                $(BUILD_DIR)/test_glfbo $(BUILD_DIR)/test_glstencil \
                $(BUILD_DIR)/test_glsl \
                $(BUILD_DIR)/test_glslexec $(BUILD_DIR)/test_glprog \
                $(BUILD_DIR)/test_glcoexist $(BUILD_DIR)/test_glvirgl \
                $(BUILD_DIR)/test_gpu_syscall $(BUILD_DIR)/test_perfstat_gpu \
                $(BUILD_DIR)/test_tex_packets $(BUILD_DIR)/test_tgsi \
                $(BUILD_DIR)/test_gloracle \
                $(BUILD_DIR)/test_initrd_dirs \
                $(BUILD_DIR)/test_initrd_allocfail \
                $(BUILD_DIR)/test_execpolicy \
                $(BUILD_DIR)/test_vfs_path \
                $(BUILD_DIR)/test_epoll \
                $(BUILD_DIR)/test_readline \
                $(BUILD_DIR)/test_mathulp \
                $(BUILD_DIR)/test_progpath \
                $(BUILD_DIR)/test_taskbar_layout_rs \
                $(BUILD_DIR)/test_aodoc_canvas \
                $(BUILD_DIR)/test_ao_utf8 $(BUILD_DIR)/test_ao_glyph \
                $(BUILD_DIR)/test_ao_doc $(BUILD_DIR)/test_ao_undo \
                $(BUILD_DIR)/test_ao_layout $(BUILD_DIR)/test_ao_xml \
                $(BUILD_DIR)/test_ao_zip \
                $(BUILD_DIR)/test_ao_ooxml \
                $(BUILD_DIR)/test_ao_xlsx \
                $(BUILD_DIR)/test_ao_formula $(BUILD_DIR)/test_ao_sheet \
                $(BUILD_DIR)/test_ao_grid $(BUILD_DIR)/test_ao_slide \
                $(BUILD_DIR)/test_apkg \
                $(BUILD_DIR)/test_printf_fmt \
                $(BUILD_DIR)/test_lx_translate \
                $(BUILD_DIR)/test_lx_sig \
                $(BUILD_DIR)/test_pmm $(BUILD_DIR)/test_heap \
                $(BUILD_DIR)/test_string $(BUILD_DIR)/test_string_ops \
                $(BUILD_DIR)/test_uart_ring $(BUILD_DIR)/test_tlb_policy \
                $(BUILD_DIR)/test_pcid_policy \
                $(BUILD_DIR)/test_tcp_cc \
                $(BUILD_DIR)/test_bt_hci \
                $(BUILD_DIR)/test_wifi_proto \
                $(BUILD_DIR)/test_netl3 \
                $(BUILD_DIR)/test_dualstack \
                $(BUILD_DIR)/test_dns_aaaa \
                $(BUILD_DIR)/test_sizeclass \
                $(BUILD_DIR)/test_bitmap \
                $(BUILD_DIR)/test_bsod \
                $(BUILD_DIR)/test_net $(BUILD_DIR)/test_kprintf \
                $(BUILD_DIR)/test_libc $(BUILD_DIR)/test_3d \
                $(BUILD_DIR)/test_usb $(BUILD_DIR)/test_wm \
                $(BUILD_DIR)/test_usb_audio $(BUILD_DIR)/test_usb_cdc \
                $(BUILD_DIR)/test_usb_full $(BUILD_DIR)/test_usb_hub \
                $(BUILD_DIR)/test_usb_isoc \
                $(BUILD_DIR)/test_vfs $(BUILD_DIR)/test_network \
                $(BUILD_DIR)/test_dns \
                $(BUILD_DIR)/test_tcp_x5 \
                $(BUILD_DIR)/test_tcp_m6 \
                $(BUILD_DIR)/test_tcp_m6c \
                $(BUILD_DIR)/test_tcp_m6d \
                $(BUILD_DIR)/test_tcp_m6e \
                $(BUILD_DIR)/test_ip_reasm \
                $(BUILD_DIR)/test_xhci_ring \
                $(BUILD_DIR)/test_ipv6_addr \
                $(BUILD_DIR)/test_elf $(BUILD_DIR)/test_gui \
                $(BUILD_DIR)/test_process $(BUILD_DIR)/test_spinlock \
                $(BUILD_DIR)/test_fat32 $(BUILD_DIR)/test_errno $(BUILD_DIR)/test_home_passwd \
                $(BUILD_DIR)/test_ctype $(BUILD_DIR)/test_open_flags \
                $(BUILD_DIR)/test_lseek \
                $(BUILD_DIR)/test_signals \
                $(BUILD_DIR)/test_termios \
                $(BUILD_DIR)/test_jobcontrol \
                $(BUILD_DIR)/test_permissions \
                $(BUILD_DIR)/test_aspace \
                $(BUILD_DIR)/test_msi_caps \
                $(BUILD_DIR)/test_usb_hid_report \
                $(BUILD_DIR)/test_usb_ehci_qh \
                $(BUILD_DIR)/test_usb_msc_csw \
                $(BUILD_DIR)/test_bt_transport \
                $(BUILD_DIR)/test_tcp_wscale \
                $(BUILD_DIR)/test_nvme_proto \
                $(BUILD_DIR)/test_cow \
                $(BUILD_DIR)/test_slab \
                $(BUILD_DIR)/test_virgl \
                $(BUILD_DIR)/test_virtio_net \
                $(BUILD_DIR)/test_rtl8139_ring \
                $(BUILD_DIR)/test_r8169_desc \
                $(BUILD_DIR)/test_r8169_driver \
                $(BUILD_DIR)/test_stack_guard \
                $(BUILD_DIR)/test_select_stack \
                $(BUILD_DIR)/test_blkdev \
                $(BUILD_DIR)/test_ksha256 \
                $(BUILD_DIR)/test_fscheck \
                $(BUILD_DIR)/test_vma \
                $(BUILD_DIR)/test_page_cache \
                $(BUILD_DIR)/test_mprotect \
                $(BUILD_DIR)/test_gdt_tss \
                $(BUILD_DIR)/test_boot_offsets \
                $(BUILD_DIR)/test_boot_info \
                $(BUILD_DIR)/test_q1_headers \
                $(BUILD_DIR)/test_pthread_ext \
                $(BUILD_DIR)/test_string_ext \
                $(BUILD_DIR)/test_sh_expand \
                $(BUILD_DIR)/test_sh_parse \
                $(BUILD_DIR)/test_stdio_seek \
                $(BUILD_DIR)/test_printf_format \
                $(BUILD_DIR)/test_stdio_ext \
                $(BUILD_DIR)/test_stdlib_ext \
                $(BUILD_DIR)/test_q11_new \
                $(BUILD_DIR)/test_posix_spawn \
                $(BUILD_DIR)/test_q10_stubs \
                $(BUILD_DIR)/test_ipc \
                $(BUILD_DIR)/test_mq_notify \
                $(BUILD_DIR)/test_q16_tail \
                $(BUILD_DIR)/test_sysvipc \
                $(BUILD_DIR)/test_keymap \
                $(BUILD_DIR)/test_deadkey \
                $(BUILD_DIR)/test_rng \
                $(BUILD_DIR)/test_sha256sum \
                $(BUILD_DIR)/test_ota_manifest \
                $(BUILD_DIR)/test_mkinitrd \
                $(BUILD_DIR)/test_bootoffsets_twin \
                $(BUILD_DIR)/test_mkiso \
                $(BUILD_DIR)/test_atls_hash $(BUILD_DIR)/test_atls_aead \
                $(BUILD_DIR)/test_atls_x25519 $(BUILD_DIR)/test_atls_ed25519 \
                $(BUILD_DIR)/test_atls_x509 \
                $(BUILD_DIR)/test_atls_tls \
                $(BUILD_DIR)/test_atls_certval \
                $(BUILD_DIR)/test_atls_ecdsa \
                $(BUILD_DIR)/test_atls_pem \
                $(BUILD_DIR)/test_atls_mlkem \
                $(BUILD_DIR)/test_ahttp_https \
                $(BUILD_DIR)/test_ahttp \
                $(BUILD_DIR)/test_wv_html \
                $(BUILD_DIR)/test_wv_dom \
                $(BUILD_DIR)/test_wv_layout \
                $(BUILD_DIR)/test_wv_paint \
                $(BUILD_DIR)/test_wv_css \
                $(BUILD_DIR)/test_wv_http \
                $(BUILD_DIR)/test_wv_canvas \
                $(BUILD_DIR)/test_wv_image \
                $(BUILD_DIR)/test_uaccess \
                $(BUILD_DIR)/test_ahci_serialisation \
                $(BUILD_DIR)/test_vma_m4 \
                $(BUILD_DIR)/test_w32_utf \
                $(BUILD_DIR)/test_w32_accel \
                $(BUILD_DIR)/test_w32_menu \
                $(BUILD_DIR)/test_w32_pe \
                $(BUILD_DIR)/test_w32_reloc \
                $(BUILD_DIR)/test_w32_abi \
                $(BUILD_DIR)/test_w32_kernel32 \
                $(BUILD_DIR)/test_w32_argv \
                $(BUILD_DIR)/test_w32_exports \
                $(BUILD_DIR)/test_w32_a1 \
                $(BUILD_DIR)/test_w32_a3 \
                $(BUILD_DIR)/test_w32_a4 \
                $(BUILD_DIR)/test_w32_a5 \
                $(BUILD_DIR)/test_w32_a6 \
                $(BUILD_DIR)/test_w32_a7 \
                $(BUILD_DIR)/test_w32_a8 \
                $(BUILD_DIR)/test_w32_a9 \
                $(BUILD_DIR)/test_w32_a10 \
                $(BUILD_DIR)/test_w32_a11_oleaut $(BUILD_DIR)/test_w32_a11_imm \
                $(BUILD_DIR)/test_w32_a11_com $(BUILD_DIR)/test_w32_a11_clipfmt \
                $(BUILD_DIR)/test_w32_a11_theme $(BUILD_DIR)/test_w32_a11_drop \
                $(BUILD_DIR)/test_w32_a11_drag $(BUILD_DIR)/test_w32_a11_probe \
                $(BUILD_DIR)/test_w32_a12_ws2_32 \
                $(BUILD_DIR)/test_w32_a13_msvcrt \
                $(BUILD_DIR)/test_w32_a14_con \
                $(BUILD_DIR)/test_w32_a15_bitmap \
                $(BUILD_DIR)/test_w32_a16_shlwapi \
                $(BUILD_DIR)/test_w32_a16_layout_icon \
                $(BUILD_DIR)/test_shell_ns \
                $(BUILD_DIR)/test_fsformat \
                $(BUILD_DIR)/test_fsbench $(BUILD_DIR)/test_bcache_m2 $(BUILD_DIR)/test_aurafs_m6 $(BUILD_DIR)/test_aurafs_open_gate $(BUILD_DIR)/test_aurafs_snapshot_gate $(BUILD_DIR)/test_aurafs_audit_gate $(BUILD_DIR)/test_aurafs_sync_gate $(BUILD_DIR)/test_aurafs_read_gate $(BUILD_DIR)/test_aurafs_write_gate $(BUILD_DIR)/test_aurafs_open_exclusive $(BUILD_DIR)/test_aurafs_truncate_gate $(BUILD_DIR)/test_aurafs_path_truncate $(BUILD_DIR)/test_aurafs_truncate_tail $(BUILD_DIR)/test_aurafs_write_gap $(BUILD_DIR)/test_aurafs_read_extent $(BUILD_DIR)/test_aurafs_stat_gate $(BUILD_DIR)/test_aurafs_path_stat $(BUILD_DIR)/test_aurafs_fstat $(BUILD_DIR)/test_aurafs_lstat $(BUILD_DIR)/test_aurafs_readlink $(BUILD_DIR)/test_aurafs_readdir_gate $(BUILD_DIR)/test_aurafs_path_readdir $(BUILD_DIR)/test_aurafs_readdir_errors $(BUILD_DIR)/test_aurafs_namespace_errors $(BUILD_DIR)/test_aurafs_lookup_errors $(BUILD_DIR)/test_aurafs_separator_range $(BUILD_DIR)/test_aurafs_power $(BUILD_DIR)/test_write_bounce \
                $(BUILD_DIR)/test_fsync_m3 \
                $(BUILD_DIR)/test_exfat_ntfs

# WIN32_PLAN.md phases W32-1/W32-2: the w32 personality's host-side gates.
# Both test files #include the implementation directly, so there is no w32
# archive to build first and these stay pure host tests.
W32_INC := -I w32/include

$(BUILD_DIR)/test_w32_utf: tests/unit/test_w32_utf.c w32/src/w32_utf.c \
                           w32/include/w32/w32_utf.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 $(W32_INC) -I . $< -o $@

$(BUILD_DIR)/test_w32_pe: tests/unit/test_w32_pe.c w32/src/w32_pe.c \
                          w32/include/w32/w32_pe.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 $(W32_INC) -I . $< -o $@

# RESIDUE3 C8: base relocation, shared by the exe and DLL loaders.  The fixture
# is generated in memory at Audacity's measured scale (90932 relocations) --
# the number that killed the old `static pe_reloc_t relocs[16384]` buffer.
$(BUILD_DIR)/test_w32_reloc: tests/unit/test_w32_reloc.c w32/src/w32_reloc.c \
                             w32/include/w32/w32_reloc.h w32/include/w32/w32_pe.h \
                             w32/include/w32/w32_module.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 $(W32_INC) -I . $< w32/src/w32_reloc.c -o $@

# WR-2: the RT_ACCELERATOR decoder (w32_rsrc.c) and its chord matcher, pinned
# against the 16-byte table the 7-Zip 24.09 7zFM.exe ships.  w32_errno.c comes
# along because w32_rsrc.c reports failures through w32_set_last_error.
$(BUILD_DIR)/test_w32_accel: tests/unit/test_w32_accel.c w32/src/w32_rsrc.c \
                             w32/src/w32_errno.c w32/include/w32/user32.h \
                             w32/include/w32/w32_rsrc.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 $(W32_INC) -I . $< -o $@

# WR-2: the RT_MENU decoder (w32_rsrc.c), pinned against a menu built in-tree
# in the shape the 7-Zip 24.09 7zFM.exe ships.  See the grammar comment in
# w32/include/w32/user32.h for why this is not the documented MENUEX layout.
$(BUILD_DIR)/test_w32_menu: tests/unit/test_w32_menu.c w32/src/w32_rsrc.c \
                            w32/src/w32_errno.c w32/include/w32/user32.h \
                            w32/include/w32/w32_rsrc.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 $(W32_INC) -I . $< -o $@

# The ABI test is NOT built with sanitizers: ASan's prologue assumes a System V
# frame and faults inside an ms_abi callee entered from the hand-written
# Windows-ABI caller.  See the note in the test.  It is verified at -O0..-O3.
$(BUILD_DIR)/test_w32_abi: tests/unit/test_w32_abi.c \
                           w32/include/w32/w32_abi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 $(W32_INC) -I . $< -o $@

$(BUILD_DIR)/test_w32_kernel32: tests/unit/test_w32_kernel32.c \
                                w32/src/kernel32.c w32/src/w32_handle.c \
                                w32/src/w32_errno.c \
                                w32/src/msvcrt.c w32/src/w32_argv.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 $(W32_INC) -I . $< -o $@

# W32-6: command-line splitting.  Pure string handling with no syscalls, so
# it runs under the sanitizers -- which is where an off-by-one in the
# backslash-run logic shows up as a real overflow rather than a wrong string.
$(BUILD_DIR)/test_w32_argv: tests/unit/test_w32_argv.c w32/src/w32_argv.c \
                            w32/include/w32/w32_argv.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . $< -o $@

# W32-7: the export directory -- the structure GetProcAddress walks, and one
# whose name-ordinal array indexes another array with a value out of the file.
# Under ASan, because "refused" and "read out of bounds first" look the same
# otherwise.
$(BUILD_DIR)/test_w32_exports: tests/unit/test_w32_exports.c w32/src/w32_pe.c \
                               w32/include/w32/w32_pe.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          tests/unit/test_w32_exports.c w32/src/w32_pe.c -o $@

# W32A-1: the binder-only ledger harness.  A host tool that parses
# the BUILT fixtures with the real w32_pe.c/w32_manifest.c, resolves
# every import through the real ordinal map + generated tables
# (w32_stubs_gen.c) plus build-derived ground truth (w32_a1_tables.h,
# regenerated every build from w32_bind.c + stub_map.tsv -- never
# hand-copied), and asserts the ledger class per import.  Under
# ASan+UBSan: PE parsing is untrusted-input code.
$(BUILD_DIR)/w32_a1_tables.h: w32/src/w32_bind.c w32/stub_map.tsv \
                              tools/w32_gen_a1_tables.py
	@mkdir -p $(dir $@)
	python3 tools/w32_gen_a1_tables.py w32/src/w32_bind.c > $@

$(BUILD_DIR)/test_w32_a1: tests/unit/test_w32_a1.c \
                          tests/unit/test_w32_a1.h \
                          tests/unit/test_w32_a1_check.c \
                          tests/unit/test_w32_a1_report.c \
                          tests/unit/test_w32_a1_fixtures1.c \
                          tests/unit/test_w32_a1_fixtures2.c \
                          w32/src/w32_pe.c w32/src/w32_manifest.c \
                          w32/src/w32_stubs_gen.c w32/src/w32_errno.c \
                          $(BUILD_DIR)/w32_a1_tables.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . -I $(BUILD_DIR) \
	          tests/unit/test_w32_a1.c \
	          tests/unit/test_w32_a1_check.c \
	          tests/unit/test_w32_a1_report.c \
	          tests/unit/test_w32_a1_fixtures1.c \
	          tests/unit/test_w32_a1_fixtures2.c \
	          w32/src/w32_pe.c w32/src/w32_manifest.c \
	          w32/src/w32_stubs_gen.c w32/src/w32_errno.c -o $@

# W32A-3: threads + TLS host suite.  Amalgamates the w32 sources like the
# W32-1/W32-2 gates (no archive); -lpthread for the suite's own threads.
# Sanitizers match test_w32_a1; the one raw-clone false positive is
# suppressed in-code (__asan_default_options), so no ASAN_OPTIONS needed.
$(BUILD_DIR)/test_w32_a3: tests/unit/test_w32_a3.c \
                          w32/src/w32_utf.c w32/src/w32_errno.c \
                          w32/src/w32_handle.c w32/src/kernel32.c \
                          w32/src/kernel32_fs.c w32/src/kernel32_ps.c \
                          w32/src/kernel32_loc.c w32/src/w32_crt.c \
                          w32/src/kernel32_thr.c w32/src/w32_seh.c \
                          w32/src/msvcrt.c w32/src/w32_argv.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          tests/unit/test_w32_a3.c -lpthread -o $@

# W32A-4: table-driven SEH host suite.  Amalgamates w32_seh.c like the
# W32-2 gate; PROT_EXEC synthetic images let the dispatch call real
# personalities/funclets through in-image stubs.
$(BUILD_DIR)/test_w32_a4: tests/unit/test_w32_a4.c \
                          w32/src/w32_seh.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          tests/unit/test_w32_a4.c -o $@

# W32A-5: the USER32 window/message core.  The suite #includes the two
# implementation files (user32_win.c and the DC half) and supplies its own
# compositor, like the W32A-3 gate does for the kernel32 primitives.  Real
# pthreads: the cross-thread SendMessage path is the phase's claim, so it is
# exercised against a production scheduler.  Sanitizers match W32A-3/W32A-4.
$(BUILD_DIR)/test_w32_a5: tests/unit/test_w32_a5.c \
                          w32/src/user32_win.c w32/src/user32.c \
                          w32/src/w32_utf.c w32/src/w32_errno.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          tests/unit/test_w32_a5.c -lpthread -o $@

# W32A-6: USER32 breadth II — dialogs, menus, resources, timers, clipboard,
# hooks, Draw* helpers.  Same inclusion style as W32A-5 (compile w32_dlg.c
# and w32_rsrc.c alongside user32_win.c; the test itself supplies a
# compositor stub like the a3/a4/a5 gates).
$(BUILD_DIR)/test_w32_a6: tests/unit/test_w32_a6.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I tests/unit/glstub -I . \
	          tests/unit/test_w32_a6.c -lpthread -o $@

# W32A-7: the GDI engine gate.  Amalgamates user32_win.c + user32.c +
# w32_gdi.c (the a6 gate's inclusion style, extended with the DC half);
# the suite supplies the compositor (with real content pixels, so the
# window-DC path and GetPixel round-trip) and an INDEPENDENT reference
# raster -- the scene compare is byte-exact, not call-counting, and the
# font metrics are asserted against the shipped PSF2 file by the test's
# own parser.
$(BUILD_DIR)/test_w32_a7: tests/unit/test_w32_a7.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          tests/unit/test_w32_a7.c -lpthread -o $@

# W32A-8: the COMCTL32 gate.  Same inclusion style as W32A-7 (the suite
# #includes the implementation files and supplies its own compositor),
# extended with comctl32.c; the independent hw_* widget seam mirrors the
# tab/tree/listbox hit semantics and drift-detects the control-to-widget
# row mapping, and the host palette knobs (v5/v6) pin the two renderings
# the W32A-1 manifest record selects between.
$(BUILD_DIR)/test_w32_a8: tests/unit/test_w32_a8.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          tests/unit/test_w32_a8.c -lpthread -o $@

# W32APP_PLAN.md W32A-9: the registry/security host gate.  Amalgamates the
# engine with the real libatls hash sources (the atls_hash precedent), so
# CryptHashData is checked against atls one-shots, not against itself.
# NOTE: the engine sources are amalgamated by #include, so they are
# prerequisites too -- a stale-object run after an engine edit is exactly
# the CI #385 class of false green.
# kernel32_loc.c rides the cc line as its own TU (amalgamating it would
# clash statics): it owns the IsTextUnicode engine the ledger binds
# under ADVAPI32, so the host gate drives the same code the guest will.
$(BUILD_DIR)/test_w32_a9: tests/unit/test_w32_a9.c \
                          w32/src/advapi32.c w32/src/w32_errno.c w32/src/w32_utf.c \
                          w32/src/kernel32_loc.c \
                          w32/include/w32/advapi32.h w32/include/w32/kernel32.h \
                          lib/libatls/src/atls_sha256.c \
                          lib/libatls/src/atls_sha512.c \
                          lib/libatls/src/atls_sha3.c \
                          lib/libatls/src/atls_common.c \
                          lib/libatls/include/atls/atls.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          -D_POSIX_C_SOURCE=200809L \
	          -I lib/libatls/include \
	          tests/unit/test_w32_a9.c \
	          w32/src/kernel32_loc.c \
	          lib/libatls/src/atls_sha256.c lib/libatls/src/atls_sha512.c \
	          lib/libatls/src/atls_sha3.c lib/libatls/src/atls_common.c \
	          -lpthread -o $@

$(BUILD_DIR)/test_w32_a10: tests/unit/test_w32_a10.c \
                          tests/unit/test_w32_a10_pe.h \
                          w32/src/shlwapi.c w32/src/shell32.c \
                          w32/src/shell32_ns.c w32/src/comdlg32.c \
                          w32/src/version.c w32/src/w32aux.c w32/src/w32_pe.c \
                          w32/src/w32_handle.c w32/src/w32_errno.c w32/src/w32_utf.c \
                          w32/src/kernel32_fs.c \
                          w32/include/w32/shlwapi.h w32/include/w32/shell32.h \
                          w32/include/w32/comdlg32.h w32/include/w32/version.h w32/include/w32/w32aux.h \
                          w32/include/w32/w32_pe.h w32/include/w32/kernel32.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Wno-unused-function -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          -D_POSIX_C_SOURCE=200809L -DAURALITE_W32_HOST_TEST \
	          tests/unit/test_w32_a10.c -lpthread -o $@

# W32A-11 (incremental): ownership/VARIANT vectors, COM nesting, named
# clipboard formats, BUTTON theme pixels and fail-clean IMM32.  The complete
# COM activation/drag/theme guest gate is still pending its runtime probe.
$(BUILD_DIR)/test_w32_a11_oleaut: tests/unit/test_w32_a11_oleaut.c \
                                   w32/src/w32_oleaut32.c w32/include/w32/oleaut32.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) $< -o $@
$(BUILD_DIR)/test_w32_a11_imm: tests/unit/test_w32_a11_imm.c \
                                w32/src/imm32.c w32/include/w32/imm32.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) $< -o $@
# W32A-12: the WS2_32 adapter's ABI-boundary logic (version negotiation,
# byte order, errno->WSA map, fd_set + ADDRINFOA translation, the endpoint
# cache, ioctlsocket, options).  Amalgamates ws2_32.c against libc socket
# doubles; needs the guest socket headers, hence -I lib/libc/include.
$(BUILD_DIR)/test_w32_a12_ws2_32: tests/unit/test_w32_a12_ws2_32.c \
                                   w32/src/ws2_32.c w32/include/w32/ws2_32.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I lib/libc/include $< -o $@
# W32A-13: the msvcrt bridge's ABI-boundary logic (heap unity against a
# kernel32 HeapSize double, the string/mem core, the MSVCRT rand LCG,
# __getmainargs over the real w32_argv splitter, _initterm, the onexit LIFO
# and exit-code matrix, __dllonexit, _beginthreadex, the C++ EH residue).
# Amalgamates msvcrt.c + w32_argv.c against heap/thread/exit doubles.
$(BUILD_DIR)/test_w32_a13_msvcrt: tests/unit/test_w32_a13_msvcrt.c \
                                   w32/src/msvcrt.c w32/include/w32/msvcrt.h \
                                   w32/src/w32_argv.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I lib/libc/include $< -o $@
# W32A-14: the console/serial ABI-boundary logic (mode/codepage, WriteConsoleW
# widening + chunk loop, ReadConsoleW, SetStdHandle override, COMM fail-clean).
# Amalgamates kernel32_con.c + the pure UTF converter against WriteFile/ReadFile
# and last-error doubles.
$(BUILD_DIR)/test_w32_a14_con: tests/unit/test_w32_a14_con.c \
                                w32/src/kernel32_con.c w32/src/w32_utf.c \
                                w32/include/w32/kernel32.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I lib/libc/include $< -o $@
# W32A-15: LoadBitmapW / w32_gdi_bitmap_from_dib, the packed-DIB -> device
# HBITMAP palette expansion (4bpp/1bpp/8bpp/24bpp/32bpp, orientation, malformed
# fail-clean).  Amalgamates the GDI engine + the a7 gate's fake compositor.
$(BUILD_DIR)/test_w32_a15_bitmap: tests/unit/test_w32_a15_bitmap.c \
                                w32/src/w32_gdi.c w32/src/user32.c \
                                w32/src/user32_win.c w32/src/w32_utf.c \
                                w32/src/w32_errno.c w32/include/w32/gdi32.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          tests/unit/test_w32_a15_bitmap.c -lpthread -o $@
# W32A-16: the SHLWAPI Path*/Color* surface Notepad++ runs every filename and
# theme colour through.  Amalgamates the pure shlwapi.c + w32_utf.c modules
# (no filesystem, no TEB) and drives the string surgery, the HLS round-trip and
# AssocQueryStringW's empty-table S_FALSE directly under ASan/UBSan.
$(BUILD_DIR)/test_w32_a16_shlwapi: tests/unit/test_w32_a16_shlwapi.c \
                                w32/src/shlwapi.c w32/src/w32_utf.c \
                                w32/include/w32/shlwapi.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          tests/unit/test_w32_a16_shlwapi.c w32/src/shlwapi.c \
	          w32/src/w32_utf.c -o $@
# W32A-16: the two REAL personality slices the Notepad++ gate added -- the
# DeferWindowPos window-layout batch (user32_win.c) and the CreateIconIndirect/
# GetIconInfo icon<->bitmap bridge (w32_gdi.c).  Amalgamates the USER32 window
# core + the GDI engine + a pos/size-tracking fake compositor, and drives both
# families under ASan/UBSan (batch deferral, HDWP lifetime, lossless icon
# round-trip, mask semantics, fail-clean edges).
$(BUILD_DIR)/test_w32_a16_layout_icon: tests/unit/test_w32_a16_layout_icon.c \
                                w32/src/w32_gdi.c w32/src/user32.c \
                                w32/src/user32_win.c w32/src/w32_utf.c \
                                w32/src/w32_errno.c w32/include/w32/gdi32.h \
                                w32/include/w32/user32.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          tests/unit/test_w32_a16_layout_icon.c -lpthread -o $@
$(BUILD_DIR)/test_w32_a11_com: tests/unit/test_w32_a11_com.c \
                                w32/src/ole32.c w32/include/w32/ole32.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) $< -lpthread -o $@
# WR-1 (W32RUN_PLAN.md): the SHELL32 namespace. The test amalgamates
# shell32_ns.c and mocks the ONLY kernel32 surface it uses (FindFirstFileW/
# FindNextFileW/FindClose), so it links shell32_ns.c alone — no kernel32_fs.c.
$(BUILD_DIR)/test_shell_ns: tests/unit/test_shell_ns.c \
                                w32/src/shell32_ns.c \
                                w32/include/w32/shell32_priv.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . $< -o $@
# Activation probes are REAL now: CLSIDFromProgID runs against the actual
# W32A-9 hive on a scratch file (the A9 amalgamation pattern updated for
# ole32), CoCreateInstance answers its typed refusals, the probe lines are
# asserted byte-exact, and the empty activation table is pinned.
$(BUILD_DIR)/test_w32_a11_probe: tests/unit/test_w32_a11_probe.c \
                                     w32/src/ole32.c w32/include/w32/ole32.h \
                                     w32/src/advapi32.c w32/src/w32_errno.c w32/src/w32_utf.c \
                                     w32/src/kernel32_loc.c \
                                     w32/include/w32/advapi32.h w32/include/w32/kernel32.h \
                                     lib/libatls/src/atls_sha256.c \
                                     lib/libatls/src/atls_sha512.c \
                                     lib/libatls/src/atls_sha3.c \
                                     lib/libatls/src/atls_common.c \
                                     lib/libatls/include/atls/atls.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) -I . \
	          -D_POSIX_C_SOURCE=200809L \
	          -I lib/libatls/include \
	          tests/unit/test_w32_a11_probe.c \
	          w32/src/kernel32_loc.c \
	          lib/libatls/src/atls_sha256.c lib/libatls/src/atls_sha512.c \
	          lib/libatls/src/atls_sha3.c lib/libatls/src/atls_common.c \
	          -lpthread -o $@
$(BUILD_DIR)/test_w32_a11_clipfmt: tests/unit/test_w32_a11_clipfmt.c \
                                    w32/src/w32_clipfmt.c w32/src/w32_utf.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) $< w32/src/w32_utf.c -o $@
$(BUILD_DIR)/test_w32_a11_theme: tests/unit/test_w32_a11_theme.c \
                                  w32/src/uxtheme.c w32/include/w32/uxtheme.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined $(W32_INC) $< -o $@
$(BUILD_DIR)/test_w32_a11_drop: tests/unit/test_w32_a11_drop.c \
                                 w32/src/shell32.c w32/src/w32_utf.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Wno-unused-function -O1 -g \
	          -ffunction-sections -fdata-sections -fsanitize=address,undefined \
	          $(W32_INC) -I . $< w32/src/w32_utf.c -Wl,--gc-sections -o $@
$(BUILD_DIR)/test_w32_a11_drag: tests/unit/test_w32_a11_drag.c \
                                 w32/src/w32_ole_drag.c w32/include/w32/ole32.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined -D_POSIX_C_SOURCE=200809L \
	          $(W32_INC) $< -o $@

# Host tool: dump a PE image (WIN32_PLAN.md W32-2).  Also the fixture for the
# llvm-readobj cross-check gate below.
.PHONY: w32-peinfo
w32-peinfo: $(BUILD_DIR)/w32_peinfo
$(BUILD_DIR)/w32_peinfo: w32/tools/peinfo.c w32/src/w32_pe.c \
                         w32/include/w32/w32_pe.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 $(W32_INC) \
	    w32/tools/peinfo.c w32/src/w32_pe.c -o $@

# W32A-4: dump unwind info through OUR parser (w32_seh_lookup +
# w32_seh_validate_chain per function).  Its output is what the
# llvm-readobj equivalence gate below byte-compares.
.PHONY: w32-unwinddump
w32-unwinddump: $(BUILD_DIR)/w32_unwinddump
$(BUILD_DIR)/w32_unwinddump: w32/tools/unwinddump.c w32/src/w32_seh.c \
                         w32/src/w32_pe.c w32/include/w32/w32_seh.h \
                         w32/include/w32/w32_pe.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -D_DEFAULT_SOURCE \
	    -D_POSIX_C_SOURCE=200809L -DAURALITE_W32_HOST_TEST $(W32_INC) -I . \
	    w32/tools/unwinddump.c w32/src/w32_seh.c w32/src/w32_pe.c -o $@

test-unit: $(UNIT_TESTS) $(BUILD_DIR)/w32_peinfo $(BUILD_DIR)/w32_unwinddump $(W32A1_FIXTURES)
# W32A-1: the harness asserts over the built fixtures, so they are
# built first (the $(W32A1_FIXTURES) dependency above).
#
# W32A-5 repair: this loop used to be glued to the end of a comment
# line ("...so they are<TAB>@for t in ..."), so make read the whole
# recipe as a comment and the entire C unit-test corpus was built and
# never run -- every make test-unit in that window was green while
# asserting nothing.  Recipe on its own line, one tab, as make wants.
	@for t in $(UNIT_TESTS); do echo "[unit] running $$t"; ./$$t || exit 1; done
	@python3 -c 'import sys,zipfile; p="$(BUILD_DIR)/test_ao_zip_interop.aod"; z=zipfile.ZipFile(p); assert z.testzip() is None; assert z.namelist()==["mimetype","content.xml","styles.xml"]; assert z.getinfo("mimetype").compress_type==zipfile.ZIP_STORED; print("[unit] Python ZIP interop: PASS ("+", ".join(z.namelist())+")")'
# OF8: the same idea for .docx, but with a reader we did not write -- Python's
# zipfile and xml.etree -- checking the part layout and XML well-formedness of
# the archive our writer produced.
	@python3 tools/office/check_docx.py $(BUILD_DIR)/test_ao_ooxml_docx.docx
# ...and the same for .xlsx: tests/unit/test_ao_xlsx.c writes
# build/test_ao_xlsx.xlsx, and a reader we did not write grades it.
	@echo "[unit] running tools/office/check_xlsx.py"
	@python3 tools/office/check_xlsx.py $(BUILD_DIR)/test_ao_xlsx.xlsx
# W32A-1: the committed bindreport agrees textually with a fresh one.
	@echo "[unit] running $(BUILD_DIR)/test_w32_a1 --emit-report"
	@$(BUILD_DIR)/test_w32_a1 --emit-report $(BUILD_DIR)/user > \
	    $(BUILD_DIR)/W32A1.bindreport.new
	@diff -u w32/tests/W32A1.bindreport $(BUILD_DIR)/W32A1.bindreport.new || \
	    (echo "w32/tests/W32A1.bindreport is stale; refresh it with:"; \
	     echo "  $(BUILD_DIR)/test_w32_a1 --emit-report $(BUILD_DIR)/user > w32/tests/W32A1.bindreport"; \
	     exit 1)
# Shell-based unit tests.  test_userlibs inspects the built archives rather
# than compiled code, so it is a script rather than a C binary and cannot join
# $(UNIT_TESTS), which is a list of executables to build.  It skips cleanly
# when the archives have not been built.
	@echo "[unit] running tests/unit/test_abi_align.sh"
	@bash tests/unit/test_abi_align.sh || exit 1

	@echo "[unit] running tests/unit/test_userlibs.sh"
	@bash tests/unit/test_userlibs.sh || exit 1

# SELFHOST_PLAN SH5d: the C replacements for Python-only generated-header
# emitters preserve stdout compatibility and support explicit output paths,
# which is what the in-guest shell can invoke without redirection.
	@echo "[unit] running tests/unit/test_sh5d_generators.sh"
	@bash tests/unit/test_sh5d_generators.sh || exit 1

# An optional self-host source closure can grow past the kernel's initrd
# tables; the host packer must refuse overflow, including hard-link aliases.
	@echo "[unit] running tests/unit/test_mkinitrd_bounds.sh"
	@bash tests/unit/test_mkinitrd_bounds.sh || exit 1
	@echo "[unit] running tests/unit/test_lx_lua_cached.sh"
	@bash tests/unit/test_lx_lua_cached.sh || exit 1

# SELFHOST_PLAN SH5d: the prompt-aware serial transport that drives the
# in-guest build.  Its per-command zero-exit gate is what turns "the guest
# build broke" into "command 41/167 failed", so it is tested against a stub
# guest instead of only through a multi-minute QEMU boot.
	@echo "[unit] running tests/unit/test_prompt_qemu.sh"
	@bash tests/unit/test_prompt_qemu.sh || exit 1

# SELFHOST_PLAN SH3: aulink vs ld.lld parity.  This is a script, not a C
# binary -- it compiles tools/aulink/aulink.c with the host cc, links the
# tree's real userland objects with BOTH linkers and compares what is
# honestly comparable -- so it belongs with the shell gates below, not in
# $(UNIT_TESTS), which is a list of executables to build.  (It was listed
# there once, as a build/test_aulink target that had no rule: make aborted
# the whole suite with "No rule to make target 'build/test_aulink'".)  It
# skips cleanly when the userland objects have not been built.
	@echo "[unit] running tests/unit/test_aulink.sh"
	@bash tests/unit/test_aulink.sh || exit 1

# SELFHOST_PLAN SH6e: shmake semantics (rules, vars, .PHONY, timestamps).
# Script, not a C binary -- it compiles tools/shmake/shmake.c with the host
# cc and drives a temp worktree.  Belongs with the shell gates, not in
# $(UNIT_TESTS).
	@echo "[unit] running tests/unit/test_shmake.sh"
	@bash tests/unit/test_shmake.sh || exit 1

# SELFHOST_PLAN SH6f: D5 target-set ratchet + shmake resume through Selfhost.mk.
	@echo "[unit] running tests/unit/test_build_sh.sh"
	@bash tests/unit/test_build_sh.sh || exit 1

# SELFHOST_PLAN SH4a: mini-asm vs nasm byte-parity on the flat-binary boot
# objects.  Script, not a C binary (it compiles tools/mini-asm and diffs
# against nasm), so it joins the shell gates.  Skips cleanly without nasm.
	@echo "[unit] running tests/unit/test_asm_parity.sh"
	@bash tests/unit/test_asm_parity.sh || exit 1

# SELFHOST_PLAN SH5a: the spike -- tcc (host build of the same mob source the
# guest uses) + aulink + mini-asm produce a kernel that links at the higher
# half with no 32-bit absolute relocations.  Script (compiles the tools and
# inspects the output with readelf).  Skips cleanly without the host tcc.
	@echo "[unit] running tests/unit/test_sh5_spike.sh"
	@bash tests/unit/test_sh5_spike.sh || exit 1

# SELFHOST_PLAN SH5b: aulink kernel.ld layout parity vs ld.lld on the real
# kernel objects (entry, PT_LOADs, .text 1:1, key symbols, documented
# .rodata merge delta).  Skips cleanly when the kernel objects or ld.lld are
# absent.
	@echo "[unit] running tests/unit/test_sh5b_layout.sh"
	@bash tests/unit/test_sh5b_layout.sh || exit 1

# SELFHOST_PLAN SH5c: the kernel, compiled by tcc (host build of the same
# mob source the guest uses).  tools/selfhost/build_kernel_tcc.sh builds
# kernel-tcc.elf (tcc + mini-asm + aulink); the gate asserts the ELF shape,
# the flag audits (no 32-bit absolutes, no red-zone use, no canaries, xmm
# reads-only in kprintf) and the two layout parities (asm offsets, packed
# struct sizeof clang<->tcc).  Skips cleanly without the host tcc /
# libtcc1.a.
	@echo "[unit] running tests/unit/test_sh5c_kernel_tcc.sh"
	@bash tests/unit/test_sh5c_kernel_tcc.sh || exit 1

# WIN32_PLAN.md W32-0: provenance/licensing enforcement, plus its negative
# control -- a checker that never fails is indistinguishable from a clean tree.
	@echo "[unit] running tools/check_provenance.sh"
	@bash tools/check_provenance.sh || exit 1
	@bash tools/check_provenance.sh --selftest || exit 1

# CI FIX (b80abca run, 2026-11-07): the build-graph traps that were green on a
# developer machine and red on a clean runner -- an unquoted `[ -s $(VAR) ]`
# guard whose variable does not exist without mingw (16/20 shards died on it),
# a recipe whose command word is an undefined variable ($(PYTHON), Error 126 on
# the three w32 shards), and the SELFHOST SH8 source-set pin (149 C / 9 asm).
# The negative control injects each defect and requires a complaint.
	@echo "[unit] running tools/check_build_hygiene.py --check"
	@python3 tools/check_build_hygiene.py --check || exit 1
	@python3 tools/check_build_hygiene.py --selftest || exit 1
# OFFICE_PLAN OF0: the shell around the suite.  Every menu entry must name a
# binary the image ships (a stale /apps path is a row that silently does
# nothing), every entry must have a group, and the taskbar renderer and hit
# test must both use kernel/gui/desktop/taskbar_layout.rs. The self-test injects
# each of those defects -- including the exact shape of the 2026-11-08 bug.
	@echo "[unit] running tools/check_start_menu.py --check"
	@python3 tools/check_start_menu.py --check || exit 1
	@python3 tools/check_start_menu.py --selftest || exit 1
# W32-8: docs/win32.md's function table is generated from the export table,
# so it cannot drift.  Same idea as sdk-check: a hand-maintained API list is
# wrong the moment somebody adds an export, and nobody notices.
	@echo "[unit] running tools/gen_w32_api_table.py --check"
	@python3 tools/gen_w32_api_table.py --check || exit 1
# W32RUN WR-5: docs/win32_run.md's run-state matrix is generated from the
# reviewed run data, so it cannot drift from the gates it cites.
	@echo "[unit] running tools/gen_w32_run_matrix.py --check"
	@python3 tools/gen_w32_run_matrix.py --check || exit 1
# W32-4: prove the ABI test would fail without ms_abi.
	@echo "[unit] running tests/unit/test_w32_abi_negctl.sh"
	@bash tests/unit/test_w32_abi_negctl.sh || exit 1
# WIN32_PLAN.md W32-2: cross-check peinfo against llvm-readobj on the
# project's own BOOTX64.EFI.  Skips cleanly if either is unavailable.
	@echo "[unit] running tests/unit/test_w32_peinfo.sh"
	@bash tests/unit/test_w32_peinfo.sh || exit 1

# W32A-4: our unwind parser agrees byte-for-byte with llvm-readobj on the
# repo's own fixtures (hand-written tables + compiler-generated ones).
# Skips cleanly when the fixtures or the reference reader are unavailable.
	@echo "[unit] running tests/unit/test_w32_a4equiv.py"
	@python3 tests/unit/test_w32_a4equiv.py || exit 1

# I386_PLAN I6: the pointer-width sweep gates — three ratchets
# ((uint64_t) casts in portable code, direct x86_64 includes, cross-arch
# includes), the checker's own self-test, the cross-width boot_info_t
# offset contract at both targets, and the negative control that
# re-detects the I1 -malign-double ABI bug.
	@echo "[unit] running tests/unit/test_opt_claims.sh"
	@bash tests/unit/test_opt_claims.sh || exit 1
	@echo "[unit] running tests/unit/test_width_sweep.sh"
	@bash tests/unit/test_width_sweep.sh || exit 1

# I386_PLAN I8: the crypto stack's RFC vectors at 32-bit width (the
# symmetric subset; the __int128 boundary in atls_fe.c is measured and
# recorded, not hidden).  Skips cleanly without gcc-multilib.
	@echo "[unit] running tests/unit/test_libatls_m32.sh"
	@bash tests/unit/test_libatls_m32.sh || exit 1
	@echo "[unit] running tests/unit/test_libatls_rv64.sh"
	@bash tests/unit/test_libatls_rv64.sh || exit 1
# ARM64_PLAN A8: the same complete suite EXECUTED at aarch64 (the
# second LP64 tenant; umulh where rv64 says mulhu).  Skips to
# compile-only without gcc-aarch64-linux-gnu + libc6-dev-arm64-cross
# + qemu-user -- named deps, [AMEND-6]'s command -v discipline.
	@echo "[unit] running tests/unit/test_libatls_a64.sh"
	@bash tests/unit/test_libatls_a64.sh || exit 1

# I386_PLAN I9: the plan cannot drift from the tree -- each phase's
# claims are tied to artefacts that only exist if the phase happened,
# and the header is checked against the phase table.  With the usual
# negative control (a checker that never fails checks nothing).
	@echo "[unit] running tools/check_i386_claims.py"
	@python3 tools/check_i386_claims.py || exit 1
	@python3 tools/check_i386_claims.py --selftest || exit 1
	@echo "[unit] running tools/check_riscv_claims.py"
	@python3 tools/check_riscv_claims.py || exit 1
	@python3 tools/check_riscv_claims.py --selftest || exit 1
	@echo "[unit] running tools/check_arm64_claims.py"
	@python3 tools/check_arm64_claims.py || exit 1
	@python3 tools/check_arm64_claims.py --selftest || exit 1
	@echo "[unit] running tools/check_hw_claims.py"
	@python3 tools/check_hw_claims.py || exit 1
	@python3 tools/check_hw_claims.py --selftest || exit 1
	@echo "[unit] running tools/check_parity_claims.py"
	@python3 tools/check_parity_claims.py || exit 1
	@python3 tools/check_parity_claims.py --selftest || exit 1
	@echo "[unit] running tools/check_w32_gates.py"
	@python3 tools/check_w32_gates.py || exit 1
	@python3 tools/check_w32_gates.py --selftest || exit 1
	@echo "[unit] running tools/check_residue_claims.py"
	@python3 tools/check_residue_claims.py || exit 1
	@python3 tools/check_residue_claims.py --selftest || exit 1
	@echo "[unit] running tools/check_rinet2_claims.py"
	@python3 tools/check_rinet2_claims.py || exit 1
	@python3 tools/check_rinet2_claims.py --selftest || exit 1
# SH9: the self-host plan cannot drift from the tree (Appendix B).  The
# checker pins the status table, the SH8 closure sources and the ledger rows
# to artifacts that only exist if the phase happened, with the usual negative
# control (a checker that never fails checks nothing).
	@echo "[unit] running tools/check_selfhost_claims.py"
	@python3 tools/check_selfhost_claims.py || exit 1
	@python3 tools/check_selfhost_claims.py --selftest || exit 1

# F6 (FSFULL_PLAN.md): the filesystem plan cannot drift from the tree.  The
# checker pins each done phase's gate receipts (unit tests, harnesses, the
# five honest headers, and the docs) and refuses the retracted on-disk
# claims, with the usual negative control.
	@echo "[unit] running tools/check_fsfull_claims.py"
	@python3 tools/check_fsfull_claims.py || exit 1
	@python3 tools/check_fsfull_claims.py --selftest || exit 1

# OTA_PLAN O5: the update plan cannot drift from the tree either.  Every
# done phase is pinned to its artefacts AND its greppable receipts (the
# harness lines the gates assert on), with the usual negative control.
	@echo "[unit] running tools/check_ota_claims.py"
	@python3 tools/check_ota_claims.py || exit 1
	@python3 tools/check_ota_claims.py --selftest || exit 1

# LX_COMPAT L5: the Linux-application plan cannot drift from the tree
# either.  Every ✅ phase is pinned to its artefacts (translation-table
# arms, marshal functions, case registrations) AND its greppable
# receipts, with the usual negative control.
	@echo "[unit] running tools/check_lx_claims.py"
	@python3 tools/check_lx_claims.py || exit 1
	@python3 tools/check_lx_claims.py --selftest || exit 1

# W32APP_PLAN.md W32A-18: the Win32-application plan cannot drift from the
# tree.  Every ✅ phase W32A-0..W32A-18 is pinned to its artefacts (ledgers,
# module sources + headers, unit + integration cases, the receipts doc, the
# provenance rule) AND its greppable receipts (patch line + case name); the
# W32A-0 census reruns from the committed ledgers + live exports, the REFUSE
# guard blocks any app gate whose ledger still has REFUSE rows, and the
# Outcome-B guard holds Audacity (W32A-17) green only while its .gap ledger
# enumerates unmet modules and its receipt is filled.  Negative control as
# usual (a checker that never fails checks nothing).
	@echo "[unit] running tools/check_w32app_claims.py"
	@python3 tools/check_w32app_claims.py --check || exit 1
	@python3 tools/check_w32app_claims.py --selftest || exit 1

# REALTEK_PLAN RT3: the Realtek NIC plan cannot drift from the tree.
# Every ✅ phase is pinned to its artefacts (the descriptor surface, the
# driver core + chip model + host gates, the net_init wiring + catalog
# rows) AND its greppable receipts, with the usual negative control.
	@echo "[unit] running tools/check_realtek_claims.py"
	@python3 tools/check_realtek_claims.py || exit 1
	@python3 tools/check_realtek_claims.py --selftest || exit 1

# GL2_PLAN.md L0: tools/check_gl2_claims.py cannot drift from the tree.
# Opener facts are pinned as live greps; later phases move the pins in the
# same commit.  Negative control as usual (a checker that never fails
# checks nothing).  The shell wrapper is tests/unit/test_gl2_claims.sh.
	@echo "[unit] running tests/unit/test_gl2_claims.sh"
	@bash tests/unit/test_gl2_claims.sh || exit 1

# GPU_ACCEL_PLAN H2 guard: commit 4628af0 vectorised the MSDF renderer
# (SSE4.1) and asserted bit-identical results, with no test and no number.
# This gate supplies both: it links the REAL kernel/gui/sdf/sdf.rs, compares
# coverage4 against coverage over 29 456 exhaustive cases, and prints the
# speedup the commit's `perf` title never measured.  Skips loudly without
# rustc (D2).
	@echo "[unit] running tools/test_sdf_simd.sh"
	@bash tools/test_sdf_simd.sh || exit 1

# GPU_ACCEL_PLAN.md H0: tools/check_gpu_claims.py cannot drift from the
# tree.  The GPU stack's opener facts are pinned as live greps (no GPU
# counter exists yet, gfx_flip still pays the second full copy, the
# eligible screen still has 13 state refusals, the canned TGSI is still
# 34 hand-written dwords, RES-54 is still OPEN); each phase moves its own
# pin in the same commit.  Negative control as usual.
	@echo "[unit] running tests/unit/test_gpu_claims.sh"
	@bash tests/unit/test_gpu_claims.sh || exit 1

# RESIDUE2_PLAN.md T0: the residue sequel cannot drift from TODO.md and
# the ledger.  Same shape as the GL2 wrapper above: run the checker,
# then prove it can fail.
	@echo "[unit] running tests/unit/test_residue2_claims.sh"
	@bash tests/unit/test_residue2_claims.sh || exit 1

# RESIDUE3_PLAN.md C0: the plan-table / orphan-debt checker.  The seven
# existing claim checkers pin *claims* to artefacts; none of them reads a
# plan's phase table, a TODO box's phase tag, or the Definition-of-done
# paragraph - the three places the RESIDUE3 audit found status drifting
# with no claim changing (RES-38/39/47, five W32APP rows + RESIDUE2 T7,
# all seven open TODO boxes).  Python only: no build, no QEMU.  The live
# violations are pinned in tools/plan_tables_baseline.txt with the same
# ratchet shape as the residue markers - a new violation is red and so is
# a fixed one whose pin did not move in the same commit.
	@echo "[unit] running tests/unit/test_plan_tables.sh"
	@bash tests/unit/test_plan_tables.sh || exit 1

# Q12 (POSIX2024_PLAN.md): the POSIX.1-2024 conformance harness, host layer —
# header self-containment sweep, matrix->archive drift check, negative
# control, and the Q-family unit sub-suites.  Skips cleanly when the libc
# archives have not been built (same convention as test_userlibs.sh above).
	@echo "[unit] running tests/posix2024/run_host.sh"
	@bash tests/posix2024/run_host.sh || exit 1

$(BUILD_DIR)/test_pmm: tests/unit/test_pmm.c kernel/lib/bitmap.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# N0 (INTERNET_PLAN.md): the ChaCha20 CSPRNG core, RFC 8439 vectors + stats.
$(BUILD_DIR)/test_rng: tests/unit/test_rng.c kernel/rng_core.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- libatls host unit tests (INTERNET_PLAN.md N1) ----
# One shared source list so every RFC-vector battery always links the SAME
# library the guest ships — the GL tests learned this the hard way
# (LIBGL_TEST_SRCS comment): a per-rule copy drifts, a single variable
# cannot.  Note: test_atls_hash additionally greps these sources for the
# D7 rule (no memcmp on secrets), so the list must stay explicit.
LIBATLS_SRCS := lib/libatls/src/atls_common.c lib/libatls/src/atls_sha256.c \
                lib/libatls/src/atls_sha512.c lib/libatls/src/atls_hmac.c \
                lib/libatls/src/atls_hkdf.c lib/libatls/src/atls_chacha20.c \
                lib/libatls/src/atls_poly1305.c lib/libatls/src/atls_aead.c \
                lib/libatls/src/atls_fe.c lib/libatls/src/atls_x25519.c \
                lib/libatls/src/atls_ed25519.c \
                lib/libatls/src/atls_der.c lib/libatls/src/atls_x509.c \
                lib/libatls/src/atls_tls_keys.c lib/libatls/src/atls_tls.c \
                lib/libatls/src/atls_rsa.c lib/libatls/src/atls_certval.c \
                lib/libatls/src/atls_ecdsa.c lib/libatls/src/atls_pem.c \
                lib/libatls/src/atls_sha3.c lib/libatls/src/atls_mlkem.c
LIBATLS_TEST_CFLAGS := -std=c11 -Wall -Wextra -Werror -O2 -I lib/libatls/include

$(BUILD_DIR)/test_atls_hash: tests/unit/test_atls_hash.c $(LIBATLS_SRCS) \
                             lib/libatls/include/atls/atls.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBATLS_TEST_CFLAGS) $(LIBATLS_SRCS) $< -o $@

# SH7a (SELFHOST_PLAN.md): the in-guest sha256sum tool, host-tested against
# the real libatls SHA-256 with published vectors.  The tool source is
# #included with SHA256SUM_NO_MAIN so the same bytes the guest ships are the
# bytes under test (no second copy).
$(BUILD_DIR)/test_sha256sum: tests/unit/test_sha256sum.c \
                             tools/selfhost/sha256sum.c $(LIBATLS_SRCS) \
                             lib/libatls/include/atls/atls.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBATLS_TEST_CFLAGS) -I . $(LIBATLS_SRCS) $< -o $@

# OTA_PLAN O4: the manifest parser + digest hex helpers, host-tested against
# the real libatls SHA-256 with NIST vectors (same discipline as
# test_sha256sum above: the guest's parser is the parser under test, no
# second copy).
$(BUILD_DIR)/test_ota_manifest: tests/unit/test_ota_manifest.c \
                                userspace/apps/ota/ota_manifest.c \
                                userspace/apps/ota/ota_manifest.h \
                                $(LIBATLS_SRCS) \
                                lib/libatls/include/atls/atls.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBATLS_TEST_CFLAGS) -I userspace/apps/ota $(LIBATLS_SRCS) \
	           userspace/apps/ota/ota_manifest.c $< -o $@

# SH7b host gate: #includes the real USTAR writer and proves GNU tar accepts
# the output, every member round-trips byte-identically, and the 512-byte
# header layout (ustar magic, typeflag, "./" name prefix) is what the kernel
# reads.
$(BUILD_DIR)/test_mkinitrd: tests/unit/test_mkinitrd.c tools/selfhost/mkinitrd.c kernel/fs/initrd.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -D_DEFAULT_SOURCE \
	           -D_POSIX_C_SOURCE=200809L -I . $< -o $@

# SH7c host gate: #includes the in-guest bootoffsets twin and, compiled with
# the real host-generated boot_offsets.h, asserts every offsetof() value (and
# the header/inc emission) matches the host generator.
$(BUILD_DIR)/test_bootoffsets_twin: tests/unit/test_bootoffsets_twin.c \
                                    tools/selfhost/bootoffsets.c \
                                    boot/shared/boot_info.h $(BOOT_OFFSETS_H)
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -D_DEFAULT_SOURCE \
	           -I . -I $(BUILD_DIR) $< -o $@

# SH7d host gate: #includes the real MBR+GPT+FAT32 writer and parses the
# image it produces (MBR table, GPT header/array CRCs, FAT32 BPB/FSInfo/FAT,
# 8.3 directory layout, file-byte round-trip through the cluster chains).
$(BUILD_DIR)/test_mkiso: tests/unit/test_mkiso.c tools/selfhost/mkiso.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -D_DEFAULT_SOURCE \
	           -D_POSIX_C_SOURCE=200809L -I . $< -o $@

$(BUILD_DIR)/test_atls_aead: tests/unit/test_atls_aead.c $(LIBATLS_SRCS) \
                             lib/libatls/include/atls/atls.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBATLS_TEST_CFLAGS) $(LIBATLS_SRCS) $< -o $@

$(BUILD_DIR)/test_atls_x25519: tests/unit/test_atls_x25519.c $(LIBATLS_SRCS) \
                               lib/libatls/include/atls/atls.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBATLS_TEST_CFLAGS) $(LIBATLS_SRCS) $< -o $@

$(BUILD_DIR)/test_atls_ed25519: tests/unit/test_atls_ed25519.c $(LIBATLS_SRCS) \
                                lib/libatls/include/atls/atls.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBATLS_TEST_CFLAGS) $(LIBATLS_SRCS) $< -o $@

# X.509 (N2): additionally links the crafted-DER builders and needs the
# internal atls_der.h on the include path (testdata drives the skipper).
# -I . lets it reach tests/atls_test_certs.h, shared with the guest test.
# TLS 1.3 handshake (N3): links the REAL libatls sources plus the internal
# atls_tls_int.h header, and exercises the full handshake against a local
# openssl s_server with an Ed25519 cert.
TLS_TEST_CFLAGS := $(LIBATLS_TEST_CFLAGS) -I lib/libatls/src
TLS_TEST_DEPS   := $(LIBATLS_SRCS) lib/libatls/include/atls/tls.h \
                    lib/libatls/src/atls_tls_int.h

$(BUILD_DIR)/test_atls_tls: tests/unit/test_atls_tls.c $(TLS_TEST_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(TLS_TEST_CFLAGS) $(LIBATLS_SRCS) $< -o $@

# Certificate validation (N5): links libatls + atls_rsa + atls_certval.
$(BUILD_DIR)/test_atls_certval: tests/unit/test_atls_certval.c $(LIBATLS_SRCS) \
                                lib/libatls/include/atls/certval.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(TLS_TEST_CFLAGS) $(LIBATLS_SRCS) $< -o $@

# ECDSA P-256 (REALINTERNET_PLAN X1): direct verify against the embedded
# openssl-derived vector plus the negative cases.  Links the REAL libatls
# sources, as every other atls host test does.
$(BUILD_DIR)/test_atls_ecdsa: tests/unit/test_atls_ecdsa.c $(LIBATLS_SRCS) \
                              lib/libatls/include/atls/ecdsa.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(TLS_TEST_CFLAGS) $(LIBATLS_SRCS) $< -o $@

# PEM trust-store decoding (REALINTERNET_PLAN X2).
$(BUILD_DIR)/test_atls_pem: tests/unit/test_atls_pem.c $(LIBATLS_SRCS) \
                            lib/libatls/include/atls/pem.h etc/ssl/roots.pem
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(TLS_TEST_CFLAGS) $(LIBATLS_SRCS) $< -o $@

# REALINTERNET2 Y5: ML-KEM-768 + SHA3/SHAKE, ACVP KATs.
$(BUILD_DIR)/test_atls_mlkem: tests/unit/test_atls_mlkem.c $(LIBATLS_SRCS) \
                              lib/libatls/include/atls/mlkem.h \
                              tests/unit/atls_mlkem_kat.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBATLS_TEST_CFLAGS) -I . $(LIBATLS_SRCS) $< -o $@

# HTTP client (N6): URL parsing tests.
$(BUILD_DIR)/test_ahttp: tests/unit/test_ahttp.c lib/libahttp/src/ahttp.c \
                         lib/libahttp/include/ahttp/http.h \
                         $(LIBATLS_SRCS)
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 \
	           -I . -I lib/libahttp/include -I lib/libatls/include -I lib/libatls/src \
	           lib/libahttp/src/ahttp.c $(LIBATLS_SRCS) $< -o $@

# HTTPS client end-to-end (REALINTERNET_PLAN X2): real libahttp + libatls
# against a local openssl s_server, with chain validation on and off.
$(BUILD_DIR)/test_ahttp_https: tests/unit/test_ahttp_https.c \
                               lib/libahttp/src/ahttp.c \
                               lib/libahttp/include/ahttp/http.h $(LIBATLS_SRCS)
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 \
	           -I . -I lib/libahttp/include -I lib/libatls/include -I lib/libatls/src \
	           lib/libahttp/src/ahttp.c $(LIBATLS_SRCS) $< -o $@

# Web view HTML tokeniser (WEBVIEW_PLAN W1): the REAL userspace source is
# compiled into the host test, never a copy.
$(BUILD_DIR)/test_wv_html: tests/unit/test_wv_html.c \
                           userspace/apps/gbrowser/wv_html.c \
                           userspace/apps/gbrowser/wv_html.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	           tests/unit/test_wv_html.c userspace/apps/gbrowser/wv_html.c -o $@

# Web view DOM builder (WEBVIEW_PLAN W2): the REAL userspace sources are
# compiled into the host test, never copies.
$(BUILD_DIR)/test_wv_dom: tests/unit/test_wv_dom.c \
                          userspace/apps/gbrowser/wv_dom.c \
                          userspace/apps/gbrowser/wv_dom.h \
                          userspace/apps/gbrowser/wv_html.c \
                          userspace/apps/gbrowser/wv_html.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	           tests/unit/test_wv_dom.c userspace/apps/gbrowser/wv_dom.c \
	           userspace/apps/gbrowser/wv_html.c -o $@

# Web view block layout (WEBVIEW_PLAN W3): the REAL userspace sources are
# compiled into the host test, never copies.
$(BUILD_DIR)/test_wv_layout: tests/unit/test_wv_layout.c \
                             userspace/apps/gbrowser/wv_layout.c \
                             userspace/apps/gbrowser/wv_layout.h \
                             userspace/apps/gbrowser/wv_css.c \
                             userspace/apps/gbrowser/wv_css.h \
                             userspace/apps/gbrowser/wv_dom.c \
                             userspace/apps/gbrowser/wv_dom.h \
                             userspace/apps/gbrowser/wv_html.c \
                             userspace/apps/gbrowser/wv_html.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	           tests/unit/test_wv_layout.c userspace/apps/gbrowser/wv_layout.c \
	           userspace/apps/gbrowser/wv_css.c userspace/apps/gbrowser/wv_dom.c \
	           userspace/apps/gbrowser/wv_html.c -o $@

# Web view URL + HTTP (WEBVIEW_PLAN W6): the REAL userspace sources are
# compiled into the host test, never copies.
$(BUILD_DIR)/test_wv_http: tests/unit/test_wv_http.c \
                           userspace/apps/gbrowser/wv_url.c \
                           userspace/apps/gbrowser/wv_url.h \
                           userspace/apps/gbrowser/wv_http.c \
                           userspace/apps/gbrowser/wv_http.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	           tests/unit/test_wv_http.c userspace/apps/gbrowser/wv_url.c \
	           userspace/apps/gbrowser/wv_http.c -o $@

# Web view <canvas> renderer (WEBVIEW_PLAN W7): the REAL wv_canvas.c
# links against the REAL libgl sources (LIBGL_TEST_SRCS + the auragui
# stub), exactly like the GL phase tests.
$(BUILD_DIR)/test_wv_canvas: tests/unit/test_wv_canvas.c \
                             userspace/apps/gbrowser/wv_canvas.c \
                             userspace/apps/gbrowser/wv_canvas.h \
                             $(LIBGL_TEST_SRCS) $(LIBGL_TEST_STUB)
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBGL_TEST_CFLAGS) -I userspace/apps/gbrowser \
	           tests/unit/test_wv_canvas.c userspace/apps/gbrowser/wv_canvas.c \
	           $(LIBGL_TEST_SRCS) $(LIBGL_TEST_STUB) -o $@ -lm

# Web view image decode (PNG/JPEG/GIF/BMP + inflate): REAL sources.
$(BUILD_DIR)/test_wv_image: tests/unit/test_wv_image.c \
                            userspace/apps/gbrowser/wv_inflate.c \
                            userspace/apps/gbrowser/wv_inflate.h \
                            userspace/office/libaodoc/aoinflate.c \
                            userspace/office/libaodoc/aoinflate.h \
                            userspace/apps/gbrowser/wv_image.c \
                            userspace/apps/gbrowser/wv_image.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	           tests/unit/test_wv_image.c userspace/apps/gbrowser/wv_inflate.c \
	           userspace/office/libaodoc/aoinflate.c \
	           userspace/apps/gbrowser/wv_image.c -o $@

# M3 (MATURITY_PLAN.md): fault-recovering uaccess validation layer.
$(BUILD_DIR)/test_uaccess: tests/unit/test_uaccess.c kernel/proc/usercopy.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# A2-R1: the AHCI command slot and DMA bounce buffer are per-port shared
# state and were unlocked.  Models the race; the control must corrupt.
$(BUILD_DIR)/test_ahci_serialisation: tests/unit/test_ahci_serialisation.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -pthread -I . $< -o $@

# M4 (MATURITY_PLAN.md): demand-paged and shared VMA extensions.
$(BUILD_DIR)/test_vma_m4: tests/unit/test_vma_m4.c kernel/mm/vma.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# Web view inline CSS (WEBVIEW_PLAN W5): the REAL userspace sources are
# compiled into the host test, never copies.
$(BUILD_DIR)/test_wv_css: tests/unit/test_wv_css.c \
                          userspace/apps/gbrowser/wv_css.c \
                          userspace/apps/gbrowser/wv_css.h \
                          userspace/apps/gbrowser/wv_layout.c \
                          userspace/apps/gbrowser/wv_layout.h \
                          userspace/apps/gbrowser/wv_paint.c \
                          userspace/apps/gbrowser/wv_paint.h \
                          userspace/apps/gbrowser/wv_dom.c \
                          userspace/apps/gbrowser/wv_dom.h \
                          userspace/apps/gbrowser/wv_html.c \
                          userspace/apps/gbrowser/wv_html.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	           tests/unit/test_wv_css.c userspace/apps/gbrowser/wv_css.c \
	           userspace/apps/gbrowser/wv_layout.c userspace/apps/gbrowser/wv_paint.c \
	           userspace/apps/gbrowser/wv_dom.c \
	           userspace/apps/gbrowser/wv_html.c -o $@

# Web view painter (WEBVIEW_PLAN W4): the REAL userspace sources are
# compiled into the host test, never copies.
$(BUILD_DIR)/test_wv_paint: tests/unit/test_wv_paint.c \
                            userspace/apps/gbrowser/wv_paint.c \
                            userspace/apps/gbrowser/wv_paint.h \
                            userspace/apps/gbrowser/wv_layout.c \
                            userspace/apps/gbrowser/wv_layout.h \
                            userspace/apps/gbrowser/wv_css.c \
                            userspace/apps/gbrowser/wv_css.h \
                            userspace/apps/gbrowser/wv_dom.c \
                            userspace/apps/gbrowser/wv_dom.h \
                            userspace/apps/gbrowser/wv_html.c \
                            userspace/apps/gbrowser/wv_html.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	           tests/unit/test_wv_paint.c userspace/apps/gbrowser/wv_paint.c \
	           userspace/apps/gbrowser/wv_layout.c userspace/apps/gbrowser/wv_css.c \
	           userspace/apps/gbrowser/wv_dom.c \
	           userspace/apps/gbrowser/wv_html.c -o $@

$(BUILD_DIR)/test_atls_x509: tests/unit/test_atls_x509.c \
                             tests/unit/atls_x509_testdata.c $(LIBATLS_SRCS) \
                             lib/libatls/include/atls/x509.h tests/atls_test_certs.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBATLS_TEST_CFLAGS) -I lib/libatls/src -I . \
	           $(LIBATLS_SRCS) tests/unit/atls_x509_testdata.c \
	           tests/unit/test_atls_x509.c -o $@

$(BUILD_DIR)/test_heap: tests/unit/test_heap.c kernel/mm/heap.c kernel/mm/heap.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . tests/unit/test_heap.c kernel/mm/heap.c -o $@

$(BUILD_DIR)/test_string: tests/unit/test_string.c kernel/lib/string.c kernel/lib/string.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# OPT_PLAN O1: the fast rep-string backend + word-wide memcmp/strlen,
# across the alignment × size × overlap matrix.
$(BUILD_DIR)/test_string_ops: tests/unit/test_string_ops.c \
                              kernel/arch/x86_64/string_fast.c \
                              kernel/lib/string.c kernel/lib/string.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# OPT_PLAN O3: the UART TX ring index core — wrap, full, empty, and the
# 2^32 counter crossing.
$(BUILD_DIR)/test_uart_ring: tests/unit/test_uart_ring.c drivers/uart/uart_ring.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# OPT_PLAN O5: the TLB shootdown decision core — seq gaps, npages
# boundaries, and the sender-side skip filter.
$(BUILD_DIR)/test_tlb_policy: tests/unit/test_tlb_policy.c kernel/arch/x86_64/tlb_policy.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# RESIDUE R11: the PCID allocation/switch/filter core — the ONLY
# executable rig for these decisions (TCG has no PCID; measured).
$(BUILD_DIR)/test_pcid_policy: tests/unit/test_pcid_policy.c kernel/arch/x86_64/pcid_policy.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# REALINTERNET2 Y1: the congestion-control arithmetic — loss and
# reordering are manufactured HERE, deterministically (D2); the guest
# lanes assert counters, not timing.
$(BUILD_DIR)/test_tcp_cc: tests/unit/test_tcp_cc.c kernel/net/tcp_cc.h kernel/net/tcp_m6.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# RESIDUE2 T6 (ledger RES-39): the Bluetooth HCI wire protocol, pure
# and host-pinned — QEMU has no BT subsystem left to gate against (D2);
# bt.c consumes these builders/parsers over the usb_core transport.
$(BUILD_DIR)/test_bt_hci: tests/unit/test_bt_hci.c drivers/bluetooth/bt_hci.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# RESIDUE2 T6 (ledger RES-39): the IEEE 802.11 wire protocol, pure and
# host-pinned (QEMU has no 802.11 radio — D2); wifi.c consumes these
# builders/parsers and wifi_virt.c drives them end to end.
$(BUILD_DIR)/test_wifi_proto: tests/unit/test_wifi_proto.c drivers/wifi/wifi_proto.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# REALINTERNET2 Y2: the TCP/IP seam — the pre-seam sender is the A
# side of a pcap A/B; netl3_v4_build must match it byte-for-byte.
$(BUILD_DIR)/test_netl3: tests/unit/test_netl3.c kernel/net/netl3.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# REALINTERNET2 Y3: dual-stack pick + AAAA parse.
$(BUILD_DIR)/test_dualstack: tests/unit/test_dualstack.c kernel/net/dualstack.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_dns_aaaa: tests/unit/test_dns_aaaa.c kernel/net/dns_parse.c kernel/net/dns_parse.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# OPT_PLAN O6: the kmalloc size-class cache core — mapping boundaries,
# LIFO/link-scrub, cap, and a 20k-step model interleave.
$(BUILD_DIR)/test_sizeclass: tests/unit/test_sizeclass.c kernel/mm/sizeclass.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_bitmap: tests/unit/test_bitmap.c kernel/lib/bitmap.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# STOP-code table: the shipping bsod.c (host stubs via AURALITE_BSOD_HOST_TEST).
$(BUILD_DIR)/test_bsod: tests/unit/test_bsod.c kernel/lib/bsod.c kernel/lib/bsod.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_net: tests/unit/test_net.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_kprintf: tests/unit/test_kprintf.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_libc: tests/unit/test_libc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_3d: tests/unit/test_3d.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@ -lm

# ---- libgl host unit tests -----------------------------------------------
#
# Every GL unit test links the REAL libgl sources, never a copy, so a test can
# never drift away from the shipping implementation (GL_PLAN.md principle 1).
#
# The source list is a SINGLE variable shared by all of them.  It used to be
# duplicated per rule, and when phases G5/G6 added gllight.c, gltexture.c and
# glfrag.c the copies drifted: auraglx.c gained calls to the new modules but
# the test_glstate rule still listed only the G1 set, so `make test-unit`
# failed to link on a clean tree.  One variable makes that class of bug
# impossible -- adding a module here fixes every test at once.
LIBGL_TEST_SRCS := lib/libgl/src/auraglx.c lib/libgl/src/glstate.c \
                   lib/libgl/src/glmath.c lib/libgl/src/glmatrix.c \
                   lib/libgl/src/glimm.c lib/libgl/src/glraster.c \
                   lib/libgl/src/glclip.c lib/libgl/src/gllight.c \
                   lib/libgl/src/gltexture.c lib/libgl/src/glfrag.c \
                   lib/libgl/src/glarray.c lib/libgl/src/gllist.c \
                   lib/libgl/src/glu.c lib/libgl/src/glbackend.c \
                   lib/libgl/src/glvirgl.c lib/libgl/src/glfbo.c \
                   drivers/gpu/virgl_cmd.c lib/libgl/src/tgsi.c \
                   lib/libgl/src/glsl_lex.c lib/libgl/src/glsl_type.c \
                   lib/libgl/src/glsl_parse.c lib/libgl/src/glsl_sema.c \
                   lib/libgl/src/glsl_exec.c \
                   lib/libgl/src/glshader.c lib/libgl/src/glshaderpipe.c

LIBGL_TEST_HDRS := lib/libgl/src/glcontext.h lib/libgl/src/glvertex.h \
                   lib/libgl/src/glsl.h \
                   lib/libgl/include/GL/glu.h lib/libgl/include/GL/glbackend.h \
                   lib/libgl/include/GL/gl.h lib/libgl/include/GL/glmath.h \
                   lib/libgl/include/GL/auraglx.h

LIBGL_TEST_STUB := tests/unit/glstub/auragui_stub.c
# `-I .` is for glvirgl.c, which shares kernel/gpu/gpu_syscalls.h with the
# kernel rather than duplicating the ABI structs.  The stub directory supplies
# the unistd.h that declares syscall(), which the host's own header does not
# declare compatibly.
LIBGL_TEST_CFLAGS := -std=c11 -Wall -Wextra -Werror -O2 -I . \
                     -I lib/libgl/include -I lib/libgl/src -I tests/unit/glstub

# What each test covers:
#   test_glmath   vector/matrix math (no context needed, links glmath.c alone)
#   test_glstate  context lifecycle, GL error contract, glClear, presentation
#   test_glimm    matrix stacks, immediate mode, the transform pipeline
#   test_glraster filled rasterizer, depth buffer, culling, top-left fill rule
#   test_glclip   frustum clipping and the glPushAttrib/glPopAttrib stack
#   test_gllight  the GL 1.1 lighting equation and materials
#   test_gltex    texture objects, sampling, perspective correction, blending,
#                 the alpha test and fog
#   test_gltex2   GL 1.2/1.3: mipmaps, multitexturing, 3D textures, cube maps
#   test_glfbo    framebuffer objects, renderbuffers, glReadPixels, copies
#   test_glstencil 8-bit stencil plane, ops, two-pass clip, FBO attach
#   test_glsl     the GLSL ES 1.0 front end: lexer, parser, type checker
#   test_glslexec the GLSL execution engine, checked numerically
#   test_glprog   the shader pipeline: programs, attributes, uniforms, pixels
#   test_glcoexist  fixed function and shaders side by side, and their limits
#   test_glvirgl  the VirGL backend: declining cleanly, and the wire format
#
# libauragui cannot be built for the host (it needs AuraLite's freestanding
# libc), so tests/unit/glstub/ provides a recording stand-in for ag_blit() and
# ag_render_now() -- the code under test is still the real auraglx.c.
LIBGL_TESTS := test_glstate test_glimm test_glraster test_glclip \
               test_gllight test_gltex test_gltex2 test_glarray test_glu \
               test_glbackend test_glfbo test_glstencil test_glsl test_glslexec \
               test_glprog test_glcoexist

$(addprefix $(BUILD_DIR)/,$(LIBGL_TESTS)): $(BUILD_DIR)/%: tests/unit/%.c \
                                           $(LIBGL_TEST_SRCS) \
                                           $(LIBGL_TEST_HDRS) \
                                           $(LIBGL_TEST_STUB)
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBGL_TEST_CFLAGS) $< $(LIBGL_TEST_SRCS) \
	          $(LIBGL_TEST_STUB) -o $@ -lm

# glmath.c is standalone: no context, no stub, so it gets its own rule.
# test_gpu_syscall links the REAL validator from kernel/gpu/gpu_cmdcheck.c.
# That file is deliberately free of kernel dependencies so this test exercises
# the shipping code rather than a copy — it is the function standing between a
# hostile process and the host GPU, so it gets direct malformed-input testing.
# test_glvirgl links the REAL kernel command-stream validator alongside libgl,
# so the backend's encoding is checked against the code that would reject it.
$(BUILD_DIR)/test_glvirgl: tests/unit/test_glvirgl.c $(LIBGL_TEST_SRCS) \
                          $(LIBGL_TEST_HDRS) $(LIBGL_TEST_STUB) \
                          kernel/gpu/gpu_cmdcheck.c drivers/gpu/virgl.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBGL_TEST_CFLAGS) $< $(LIBGL_TEST_SRCS) \
	          kernel/gpu/gpu_cmdcheck.c $(LIBGL_TEST_STUB) -o $@ -lm

$(BUILD_DIR)/test_gpu_syscall: tests/unit/test_gpu_syscall.c \
                               kernel/gpu/gpu_cmdcheck.c \
                               kernel/gpu/gpu_syscalls.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_gpu_syscall.c kernel/gpu/gpu_cmdcheck.c -o $@

# GPU_ACCEL_PLAN H1: test_perfstat_gpu links the REAL kernel/lib/perfstat.c.
# The counter rig is dependency-free by design (flat array, relaxed atomics,
# static names), which is what makes the shipping file host-testable — the
# H1 claim is arithmetic, and arithmetic that only runs in the guest is
# arithmetic nobody checks per commit.
$(BUILD_DIR)/test_perfstat_gpu: tests/unit/test_perfstat_gpu.c \
                                kernel/lib/perfstat.c kernel/lib/perfstat.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_perfstat_gpu.c kernel/lib/perfstat.c -o $@

# GPU_ACCEL_PLAN H3: test_tex_packets links the REAL packet builders from
# drivers/gpu/virgl.c (drivers/gpu/virgl_host_stub.c answers the transport
# symbols; the compiler checks every stub signature against the header) and
# walks every emitted packet through the REAL kernel validator.  It found a
# length lie on its first run: the SAMPLER_VIEW builder declared 9 payload
# dwords and wrote 8.
$(BUILD_DIR)/test_tex_packets: tests/unit/test_tex_packets.c \
                               drivers/gpu/virgl_cmd.c drivers/gpu/virgl.c \
                               drivers/gpu/virgl.h \
                               tests/unit/virgl_host_stub.c \
                               kernel/gpu/gpu_cmdcheck.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_tex_packets.c drivers/gpu/virgl.c \
	          drivers/gpu/virgl_cmd.c \
	          kernel/gpu/gpu_cmdcheck.c tests/unit/virgl_host_stub.c -o $@

# GPU_ACCEL_PLAN H4: the GLSL AST -> TGSI retarget.  The test carries an
# INDEPENDENT disassembler written from the Gallium TGSI spec, so the encoding
# is checked against a second opinion rather than against the emitter's own
# constants.  It refuses every token the canned arrays in glvirgl.c contain --
# see the finding recorded in tgsi.h and in the phase's Results.
$(BUILD_DIR)/test_tgsi: tests/unit/test_tgsi.c lib/libgl/src/tgsi.c \
                        lib/libgl/src/tgsi.h $(LIBGL_TEST_SRCS) \
                        $(LIBGL_TEST_HDRS) $(LIBGL_TEST_STUB) \
                        kernel/gpu/gpu_cmdcheck.c drivers/gpu/virgl.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBGL_TEST_CFLAGS) $< $(LIBGL_TEST_SRCS) \
	          kernel/gpu/gpu_cmdcheck.c $(LIBGL_TEST_STUB) -o $@ -lm

# GPU_ACCEL_PLAN H6: the frame oracle.  The scene renders through libgl's own
# software path (no GPU in CI), the hash is the SAME ksha256 the kernel uses,
# and half the suite is mutation cases -- an oracle that cannot see a shifted
# vertex or a band is not an oracle.
$(BUILD_DIR)/test_gloracle: tests/unit/test_gloracle.c lib/libgl/src/gloracle.c \
                            lib/libgl/src/gloracle.h kernel/lib/sha256.c \
                            kernel/lib/sha256.h $(LIBGL_TEST_SRCS) \
                            $(LIBGL_TEST_HDRS) $(LIBGL_TEST_STUB) \
                            kernel/gpu/gpu_cmdcheck.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) $(LIBGL_TEST_CFLAGS) $< lib/libgl/src/gloracle.c \
	          kernel/lib/sha256.c $(LIBGL_TEST_SRCS) \
	          kernel/gpu/gpu_cmdcheck.c $(LIBGL_TEST_STUB) -o $@ -lm

$(BUILD_DIR)/test_glmath: tests/unit/test_glmath.c lib/libgl/src/glmath.c \
                          lib/libgl/include/GL/glmath.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I lib/libgl/include \
	          tests/unit/test_glmath.c lib/libgl/src/glmath.c -o $@ -lm

$(BUILD_DIR)/test_virgl: tests/unit/test_virgl.c drivers/gpu/virgl.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_virtio_net: tests/unit/test_virtio_net.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# The RTL8139 RX-ring decision core (D2: policy in a header, host test
# drives it).  Compiles the REAL drivers/rtl8139/rtl8139_ring.h -- no
# re-declaration -- so the driver and this gate cannot drift.  The
# wrap, CRC-strip and CAPR-bias cases are ones QEMU cannot be asked to
# produce on demand; the CAPR 16-bit wrap bug was caught HERE.
$(BUILD_DIR)/test_rtl8139_ring: tests/unit/test_rtl8139_ring.c \
                                drivers/rtl8139/rtl8139_ring.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_r8169_desc: tests/unit/test_r8169_desc.c \
                              drivers/r8169/r8169_desc.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# RT2: links the REAL driver core (drivers/r8169/r8169_core.h) against
# the register-level chip model (tests/unit/r8169_model.h) and drives
# the full data path -- probe/MAC/config/TX/RX/IRQ -- on the host,
# because QEMU has no 8169.  The model carries its own self-test.
$(BUILD_DIR)/test_r8169_driver: tests/unit/test_r8169_driver.c \
                                tests/unit/r8169_model.h \
                                drivers/r8169/r8169_core.h \
                                drivers/r8169/r8169_desc.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_stack_guard: tests/unit/test_stack_guard.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_lx_translate: tests/unit/test_lx_translate.c kernel/lx/lx_translate.c
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	  tests/unit/test_lx_translate.c kernel/lx/lx_translate.c -o $@
	@echo "[unit] built test_lx_translate (LX_COMPAT L1)"

# LX_COMPAT L3: pin the Linux signal struct layouts (kernel/lx/lx_sig.h)
# the frame build and parse sides share, so the two halves cannot drift.
$(BUILD_DIR)/test_lx_sig: tests/unit/test_lx_sig.c kernel/lx/lx_sig.h
	@mkdir -p $(dir $@)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	  tests/unit/test_lx_sig.c -o $@
	@echo "[unit] built test_lx_sig (LX_COMPAT L3)"

$(BUILD_DIR)/test_select_stack: tests/unit/test_select_stack.c kernel/fs/select.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# PARITY P1: the blkdev seam, compiled as-is (pure table code) with a
# RAM-backed fake device and fault injection.  ASan+UBSan because the
# seam is exactly where a size mix-up becomes silent corruption.
$(BUILD_DIR)/kernel/fs/btrfs.o $(BUILD_DIR)/kernel/fs/fsformat.o $(BUILD_DIR)/kernel/arch/x86_64/fwcfg.o: kernel/fs/fsformat.h
$(BUILD_DIR)/test_aurafs_m6: kernel/fs/fsformat.h
# blkdev_ops grew an optional field: rebuild producers AND consumers across
# all kernel lanes, even on incremental builds without compiler depfiles.
$(filter $(BUILD_DIR)/%.o,$(KERNEL_OBJS) $(KERNEL32_OBJS) $(KERNELRV_OBJS) $(KERNELA64_OBJS)): kernel/fs/blkdev.h
$(BUILD_DIR)/drivers/ahci/ahci.o: drivers/ahci/flush.h
$(BUILD_DIR)/test_blkdev: drivers/ahci/flush.h
$(BUILD_DIR)/test_blkdev: tests/unit/test_blkdev.c kernel/fs/blkdev.c \
                          kernel/fs/blkdev.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined -I . \
	          tests/unit/test_blkdev.c kernel/fs/blkdev.c -o $@

# RESIDUE2 T3: the kernel-local SHA-256 (kernel/lib/sha256.c) against the
# RFC 6234 vectors — the same object the btrfs checksum path links.
$(BUILD_DIR)/test_ksha256: tests/unit/test_ksha256.c kernel/lib/sha256.c \
                           kernel/lib/sha256.h kernel/lib/string.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined -I . \
	          tests/unit/test_ksha256.c kernel/lib/sha256.c \
	          kernel/lib/string.c -o $@

# RESIDUE2 T3: the fscheck walkers fed crafted + corrupted FAT32/ext2
# images through a RAM blkdev — the same fscheck.c the kernel links.
$(BUILD_DIR)/test_fscheck: tests/unit/test_fscheck.c kernel/fs/fscheck.c \
                           kernel/fs/fscheck.h kernel/fs/blkdev.c \
                           kernel/lib/string.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined -I . \
	          tests/unit/test_fscheck.c kernel/fs/fscheck.c \
	          kernel/fs/blkdev.c kernel/lib/string.c -o $@

# FSFULL_F1: the auto-format gate, compiled as-is.  Trivial state, but
# the default value is the safety property — the test pins it so a
# future `make FS_MOUNT_FORMAT=1` cannot silently become the default.
# FSMODERN M0: the filesystem benchmark.  Links the SHIPPED block layer and
# diskfs driver against a RAM-backed blkdev, so the numbers move when the
# driver moves.  The floors are loose on purpose (a CI host of unknown speed
# must not fail a benchmark); the numeric ratchet lives in-guest.
$(BUILD_DIR)/test_fsbench: tests/unit/test_fsbench.c kernel/fs/buffer_cache.c \
                           kernel/fs/blkdev.c kernel/fs/diskfs.c \
                           kernel/fs/buffer_cache.h kernel/fs/blkdev.h \
                           kernel/fs/diskfs.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter -O2 \
	          -I . tests/unit/test_fsbench.c kernel/fs/buffer_cache.c \
	          kernel/fs/blkdev.c kernel/fs/diskfs.c -o $@

# FSMODERN M2: the 4 KiB block cache.  Pure logic over the blkdev seam --
# block/sector translation, the batch fetch, and write coalescing -- so a
# wrong offset names itself here instead of costing a two-minute QEMU boot.
# It earns its place twice over: the first M2 build passed every boot-time
# check and still lost every write, because the sector-to-block divisor was
# wrong (nothing reached the device at all).  This test catches exactly that
# in 300 ms.
$(BUILD_DIR)/test_bcache_m2: tests/unit/test_bcache_m2.c kernel/fs/buffer_cache.c \
                             kernel/fs/blkdev.c kernel/fs/buffer_cache.h \
                             kernel/fs/blkdev.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter -O1 -g \
	          -I . tests/unit/test_bcache_m2.c kernel/fs/buffer_cache.c \
	          kernel/fs/blkdev.c -o $@

# M6f: compile the exact SYS_WRITE bounce implementation with fault stubs.
$(BUILD_DIR)/kernel/arch/x86_64/syscall.o: kernel/proc/write_bounce.h
$(BUILD_DIR)/test_write_bounce: tests/unit/test_write_bounce.c kernel/proc/write_bounce.h \
                               kernel/proc/usercopy.h kernel/fs/vfs.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g -I . \
	          tests/unit/test_write_bounce.c -o $@

# FSMODERN M6a: real tree + cache + blkdev, fault-injected append checkpoints.
$(BUILD_DIR)/test_aurafs_m6: tests/unit/test_aurafs_m6.c kernel/fs/btrfs.c \
                           kernel/fs/buffer_cache.c kernel/fs/blkdev.c \
                           kernel/lib/sha256.c kernel/fs/btrfs.h tools/fsbench/clock_math.h \
                           kernel/fs/buffer_cache.h kernel/fs/blkdev.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_m6.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

# M6p: volatile backend cache + sector persistence + abrupt power-loss matrix.
$(BUILD_DIR)/test_aurafs_power: tests/unit/test_aurafs_power.c tests/unit/test_aurafs_m6.c \
                              kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/fsformat.h \
                              kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h \
                              kernel/fs/blkdev.c kernel/fs/blkdev.h kernel/lib/sha256.c \
                              tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_power.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

# FSMODERN M3: the durability contract's ROUTING half.  This links the
# shipped vfsmount.c (mount table, owner-by-ops-identity, the WEAK receipt)
# against a transcription of vfs_fsync's five lines, so the branch that
# decides "per-inode / mount-wide / EOPNOTSUPP / nothing" is named when it
# breaks instead of costing a two-minute boot and a misleading PASS.
$(BUILD_DIR)/test_fsync_m3: tests/unit/test_fsync_m3.c kernel/fs/vfsmount.c \
                            kernel/fs/vfsmount.h kernel/fs/vfs.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter -O1 -g \
	          -I . tests/unit/test_fsync_m3.c kernel/fs/vfsmount.c -o $@

$(BUILD_DIR)/test_fsformat: tests/unit/test_fsformat.c kernel/fs/fsformat.c \
                            kernel/fs/fsformat.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined -I . \
	          tests/unit/test_fsformat.c kernel/fs/fsformat.c -o $@

# FSFULL_F1: the exFAT/NTFS mount-refusal paths, compiled as-is against
# stubs.  The NTFS slot (blkdev 6) is unreachable from a single 6-port
# AHCI controller in QEMU, so this host lane is the NTFS refusal test.
# The kernel builds the drivers with -Wno-unused-parameter (vfs_ops ABI
# slots are often deliberately unused); the host lane keeps the same
# tolerance rather than forcing driver edits for the test's sake.
$(BUILD_DIR)/test_exfat_ntfs: tests/unit/test_exfat_ntfs.c kernel/fs/exfat.c \
                              kernel/fs/ntfs.c kernel/fs/exfat.h \
                              kernel/fs/ntfs.h kernel/fs/buffer_cache.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter -O1 -g \
	          -fsanitize=address,undefined -I . \
	          tests/unit/test_exfat_ntfs.c kernel/fs/exfat.c kernel/fs/ntfs.c \
	          -o $@

$(BUILD_DIR)/test_vma: tests/unit/test_vma.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Wno-unused-function -O2 -I . $< -o $@

$(BUILD_DIR)/test_page_cache: tests/unit/test_page_cache.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@ -lpthread

$(BUILD_DIR)/test_mprotect: tests/unit/test_mprotect.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_boot_info: tests/unit/test_boot_info.c kernel/boot_info.c kernel/boot_info.h boot/shared/boot_info.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	    tests/unit/test_boot_info.c kernel/boot_info.c -o $@

$(BUILD_DIR)/test_boot_offsets: tests/unit/test_boot_offsets.c boot/shared/boot_info.h $(BOOT_OFFSETS_H)
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . -I $(BUILD_DIR) $< -o $@

# POSIX.1-2024 Q1: verify every new C standard header (stdarg.h, stddef.h,
# stdint.h, float.h, inttypes.h, iso646.h, stdalign.h, stdnoreturn.h,
# tgmath.h, complex.h, fenv.h, stdatomic.h, wctype.h, strings.h, uchar.h,
# setjmp.h, threads.h) #includes cleanly and that their non-builtin logic
# behaves correctly.
# ---- Phase Q3: string extension unit test ----
$(BUILD_DIR)/test_string_ext: tests/unit/test_string_ext.c \
                              lib/libc/src/string_extra.c \
                              tools/extract_libc_impls.py
	@mkdir -p $(BUILD_DIR)
	@python3 tools/extract_libc_impls.py $(BUILD_DIR)/libc_impls_gen.c
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< \
	          $(BUILD_DIR)/libc_impls_gen.c -o $@

# SELFHOST SH6a: the shell's positional-parameter expander.  The test includes
# userspace/system/init/sh_expand.h and calls the shipped body, so no
# extraction step is needed -- and no re-implementation, which would test the
# test instead of the code the guest shell actually runs.
$(BUILD_DIR)/test_sh_expand: tests/unit/test_sh_expand.c \
                             userspace/system/init/sh_expand.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# SELFHOST SH6b: the quote-aware tokenizer and redirect extractor.  Same rule
# as test_sh_expand -- the test includes the shipped header and calls it.
$(BUILD_DIR)/test_sh_parse: tests/unit/test_sh_parse.c \
                            userspace/system/init/sh_parse.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- Phase Q2: stdio extension unit test ----
$(BUILD_DIR)/test_stdio_ext: tests/unit/test_stdio_ext.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# DOOM_PLAN D1: fseek/ftell/rewind, memmove and abs.  Unlike test_stdio_ext,
# this one tests AURALITE'S implementations, extracted and renamed by the
# script so GCC's builtins cannot stand in for them.  Under ASan because a
# direction bug in memmove is an overlapping-buffer bug.
$(BUILD_DIR)/test_stdio_seek: tests/unit/test_stdio_seek.c \
                              lib/libc/src/string_extra.c \
                              lib/libc/src/stdlib_extra.c \
                              tools/extract_libc_impls.py
	@mkdir -p $(BUILD_DIR)
	@python3 tools/extract_libc_impls.py $(BUILD_DIR)/libc_impls_gen.c
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined -I . \
	          tests/unit/test_stdio_seek.c $(BUILD_DIR)/libc_impls_gen.c -o $@

# The printf conversions, checked against the host's glibc.  Not -Werror on
# the generated file: it is a verbatim extract of libc.c compiled in a host
# context, and warnings there are about that context, not about the code.
$(BUILD_DIR)/test_printf_format: tests/unit/test_printf_format.c \
                              lib/libc/src/libc.c \
                              tools/extract_libc_impls.py
	@mkdir -p $(BUILD_DIR)
	@python3 tools/extract_libc_impls.py $(BUILD_DIR)/libc_impls_gen.c
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O1 -g \
	          -fsanitize=address,undefined -I . \
	          tests/unit/test_printf_format.c \
	          -Wno-error=format-truncation \
	          $(BUILD_DIR)/libc_impls_gen.c -o $@



# ---- Phase Q4: stdlib extension unit test ----
$(BUILD_DIR)/test_stdlib_ext: tests/unit/test_stdlib_ext.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- Phase Q11: new POSIX.1-2024 functions unit test ----
$(BUILD_DIR)/test_q11_new: tests/unit/test_q11_new.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- Phase Q6: pthread extension unit test ----
$(BUILD_DIR)/test_pthread_ext: tests/unit/test_pthread_ext.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- Phase Q9: posix_spawn unit test ----
$(BUILD_DIR)/test_posix_spawn: tests/unit/test_posix_spawn.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- Phase Q10: stub headers unit test ----
$(BUILD_DIR)/test_q10_stubs: tests/unit/test_q10_stubs.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- Phase Q7: IPC unit test ----
$(BUILD_DIR)/test_ipc: tests/unit/test_ipc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- Phase Q15: mq_notify state machine / queue format unit test ----
$(BUILD_DIR)/test_mq_notify: tests/unit/test_mq_notify.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- Phase Q16: Issue-8 tail unit test (sig2str/str2sig table) ----
$(BUILD_DIR)/test_q16_tail: tests/unit/test_q16_tail.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- Phase Q14: System V IPC unit test (find-or-create, mtype, ABI) ----
$(BUILD_DIR)/test_sysvipc: tests/unit/test_sysvipc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_keymap: tests/unit/test_keymap.c drivers/keyboard/keymap.c \
                          drivers/keyboard/keymap.h drivers/keyboard/keyboard.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	    tests/unit/test_keymap.c drivers/keyboard/keymap.c -o $@

# RESIDUE2 T4: the dead-key (accent) side tables and the CP437 compose
# rules (the arm/consume state machine itself is keyboard.c state, proven
# end-to-end by tests/integration/cases/test_deadkeys.sh).
$(BUILD_DIR)/test_deadkey: tests/unit/test_deadkey.c drivers/keyboard/keymap.c \
                           drivers/keyboard/keymap.h drivers/keyboard/keyboard.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	    tests/unit/test_deadkey.c drivers/keyboard/keymap.c -o $@

$(BUILD_DIR)/test_q1_headers: tests/unit/test_q1_headers.c \
                               lib/libc/include/stdarg.h lib/libc/include/stddef.h lib/libc/include/stdint.h \
                               lib/libc/include/float.h lib/libc/include/inttypes.h lib/libc/include/iso646.h \
                               lib/libc/include/stdalign.h lib/libc/include/stdnoreturn.h lib/libc/include/tgmath.h \
                               lib/libc/include/complex.h lib/libc/include/fenv.h lib/libc/include/stdatomic.h \
                               lib/libc/include/wctype.h lib/libc/include/strings.h lib/libc/include/uchar.h \
                               lib/libc/include/setjmp.h lib/libc/include/threads.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_gdt_tss: tests/unit/test_gdt_tss.c kernel/arch/x86_64/gdt.c kernel/arch/x86_64/gdt.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . tests/unit/test_gdt_tss.c kernel/arch/x86_64/gdt.c -o $@

$(BUILD_DIR)/test_usb: tests/unit/test_usb.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- USB class/protocol point tests (previously present but not wired up) ----
$(BUILD_DIR)/test_usb_audio: tests/unit/test_usb_audio.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_usb_cdc: tests/unit/test_usb_cdc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_usb_full: tests/unit/test_usb_full.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_usb_hub: tests/unit/test_usb_hub.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_usb_isoc: tests/unit/test_usb_isoc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_wm: tests/unit/test_wm.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# ---- New unit tests (Phase 15+) ----

# printf's conversion specifiers, compared byte for byte against expected
# output.  The '-' flag was unparsed and printed literally for a long time
# because nothing checked formatting -- only a person reading a log would
# notice.  libc.c is LINKED here rather than #included: it declares main()
# for __libc_start_main, which would collide with the test's own.
#
# ONLY snprintf/vsnprintf ARE LEFT GLOBAL, and that is not tidiness.
#
# AuraLite's libc.c also defines printf, puts, stdout, stderr, fflush, exit
# and friends.  Linking the whole object into a host program makes THOSE the
# definitions the harness itself uses -- so the test printed its own results
# through the code under test, and at exit glibc tried to flush a `stdout`
# that was AuraLite's unrelated object.  On this machine it happened to work;
# in CI it aborted with "glibc detected an invalid stdio handle".
#
# objcopy -G localises everything else, so the harness gets glibc's stdio and
# the unit under test is reached only through the one symbol being tested.
$(BUILD_DIR)/libc_fmt_full.o: lib/libc/src/libc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I lib/libc/include -c $< -o $@

$(BUILD_DIR)/libc_fmt.o: $(BUILD_DIR)/libc_fmt_full.o
	objcopy -G snprintf -G vsnprintf $< $@

$(BUILD_DIR)/test_printf_fmt: tests/unit/test_printf_fmt.c $(BUILD_DIR)/libc_fmt.o
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . -c $< -o $(BUILD_DIR)/test_printf_fmt.o
	$(HOST_CC) $(BUILD_DIR)/test_printf_fmt.o $(BUILD_DIR)/libc_fmt.o -o $@ -lm

# The package parser reads attacker-controlled input, so the shipping source
# is compiled in and exercised directly with malformed files.
$(BUILD_DIR)/test_apkg: tests/unit/test_apkg.c lib/libc/src/apkg.c lib/libc/include/apkg.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . -I lib/libc/include \
	          tests/unit/test_apkg.c lib/libc/src/apkg.c -o $@

# The search path is tested with a stub filesystem, so the search ORDER is
# observable — the real filesystem only shows which lookup happened to win.
# -I tests/unit/pathstub comes FIRST and is not optional: progpath.c includes
# "unistd.h" and "fcntl.h" meaning AuraLite's headers, and with only -I . those
# resolved to glibc's.  That worked until a CI machine with _FORTIFY_SOURCE on
# by default made glibc's open() an inline definition, which collided with the
# test's stub.  The stub directory keeps the include path under the test's
# control instead of the distribution's default flags.
#
# Only unistd.h and fcntl.h are stubbed.  There is deliberately no string.h
# stub: -I directories are searched for <angle> includes too, so one would
# also shadow the real <string.h> that the TEST needs for strcmp/snprintf.
# progpath.c's include of "string.h" therefore reaches glibc's, which is
# harmless -- it uses nothing from it.
$(BUILD_DIR)/test_progpath: tests/unit/test_progpath.c lib/libc/src/progpath.c \
                            tests/unit/pathstub/unistd.h \
                            tests/unit/pathstub/fcntl.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 \
	          -I tests/unit/pathstub -I . $< -o $@

# The installation allowlist is a security predicate, so the test compiles the
# shipping source rather than a copy.
$(BUILD_DIR)/test_execpolicy: tests/unit/test_execpolicy.c \
                              kernel/fs/execpolicy.c kernel/fs/execpolicy.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_execpolicy.c kernel/fs/execpolicy.c -o $@

# OFFICE_PLAN OF0: exercise the shipping taskbar geometry. The Rust port
# shares these functions between rendering and hit testing; the host test
# compiles the same module rather than a copy of the arithmetic.
$(BUILD_DIR)/test_taskbar_layout_rs: tests/unit/test_taskbar_layout_rs.rs \
                                     kernel/gui/desktop/taskbar_layout.rs
	@mkdir -p $(BUILD_DIR)
	$(RUSTC) --test --edition=2021 -O -o $@ $<

# OF0: libaodoc's arena and dirty-rect canvas -- decision D5 in code.  The
# shipping source is compiled into the test, so the rules that keep a keystroke
# from repainting a window are graded, not assumed.
$(BUILD_DIR)/test_aodoc_canvas: tests/unit/test_aodoc_canvas.c \
                                userspace/office/libaodoc/aodoc.c \
                                userspace/office/libaodoc/aodoc.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_aodoc_canvas.c userspace/office/libaodoc/aodoc.c -o $@

# OF2: the document model and its undo history.  Both compile the shipping
# source, and the model's gate is a 10 000-operation fuzz that re-checks every
# structural invariant after every operation -- the only way to catch a model
# bug that only shows up three edits later.
$(BUILD_DIR)/test_ao_doc: tests/unit/test_ao_doc.c \
                          userspace/office/libaodoc/aomodel.c \
                          userspace/office/libaodoc/aomodel.h \
                          userspace/office/libaodoc/aoio.c \
                          userspace/office/libaodoc/aoio.h \
                          userspace/office/libaodoc/aoxml.c \
                          userspace/office/libaodoc/aoxml.h \
                          userspace/office/libaodoc/aodoc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_ao_doc.c userspace/office/libaodoc/aomodel.c \
	          userspace/office/libaodoc/aoio.c \
	          userspace/office/libaodoc/aoxml.c \
	          userspace/office/libaodoc/aodoc.c -o $@

# OF7: strict pull XML plus the bounded ZIP/container implementation. The
# independent Python check runs after the C archive fixture is emitted.
$(BUILD_DIR)/test_ao_xml: tests/unit/test_ao_xml.c \
                          userspace/office/libaodoc/aoxml.c \
                          userspace/office/libaodoc/aoxml.h \
                          userspace/office/libaodoc/aodoc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_ao_xml.c userspace/office/libaodoc/aoxml.c \
	          userspace/office/libaodoc/aodoc.c -o $@

# OF8: the .docx bridge.  Host-tested like the rest of libaodoc -- the library
# makes no syscalls, so the whole import/export/refusal surface runs here.
$(BUILD_DIR)/test_ao_ooxml: tests/unit/test_ao_ooxml.c \
                          userspace/office/libaodoc/aodox.c \
                          userspace/office/libaodoc/aodox.h \
                          userspace/office/libaodoc/aozip.c \
                          userspace/office/libaodoc/aozip.h \
                          userspace/office/libaodoc/aoxml.c \
                          userspace/office/libaodoc/aoxml.h \
                          userspace/office/libaodoc/aomodel.c \
                          userspace/office/libaodoc/aomodel.h \
                          userspace/office/libaodoc/aoinflate.c \
                          userspace/office/libaodoc/aodoc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_ao_ooxml.c \
	          userspace/office/libaodoc/aodox.c \
	          userspace/office/libaodoc/aozip.c \
	          userspace/office/libaodoc/aoxml.c \
	          userspace/office/libaodoc/aomodel.c \
	          userspace/office/libaodoc/aoinflate.c \
	          userspace/office/libaodoc/aodoc.c -o $@

# OF8: the .xlsx bridge.  Links the engine too, because the round trip has to
# prove a formula came back as typed input and still computes.
$(BUILD_DIR)/test_ao_xlsx: tests/unit/test_ao_xlsx.c \
                          userspace/office/libaodoc/aoxlsx.c \
                          userspace/office/libaodoc/aoxlsx.h \
                          userspace/office/libaodoc/aocalc.c \
                          userspace/office/libaodoc/aocalc.h \
                          userspace/office/libaodoc/aozip.c \
                          userspace/office/libaodoc/aozip.h \
                          userspace/office/libaodoc/aoxml.c \
                          userspace/office/libaodoc/aoxml.h \
                          userspace/office/libaodoc/aodoc.c \
                          userspace/office/libaodoc/aoinflate.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_ao_xlsx.c \
	          userspace/office/libaodoc/aoxlsx.c \
	          userspace/office/libaodoc/aocalc.c \
	          userspace/office/libaodoc/aozip.c \
	          userspace/office/libaodoc/aoxml.c \
	          userspace/office/libaodoc/aodoc.c \
	          userspace/office/libaodoc/aoinflate.c -o $@ -lm

$(BUILD_DIR)/test_ao_zip: tests/unit/test_ao_zip.c \
                          userspace/office/libaodoc/aozip.c \
                          userspace/office/libaodoc/aozip.h \
                          userspace/office/libaodoc/aopackage.c \
                          userspace/office/libaodoc/aopackage.h \
                          userspace/office/libaodoc/aoinflate.c \
                          userspace/office/libaodoc/aoxml.c \
                          userspace/office/libaodoc/aoio.c \
                          userspace/office/libaodoc/aomodel.c \
                          userspace/office/libaodoc/aodoc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_ao_zip.c userspace/office/libaodoc/aozip.c \
	          userspace/office/libaodoc/aopackage.c \
	          userspace/office/libaodoc/aoinflate.c \
	          userspace/office/libaodoc/aoxml.c \
	          userspace/office/libaodoc/aoio.c \
	          userspace/office/libaodoc/aomodel.c \
	          userspace/office/libaodoc/aodoc.c -o $@

# OF3: the page layout -- wrap, pagination, styles, lists, tables, images.
# The shipping source graded with a fixed-width measuring fixture.
# OF4: the calc engine -- formulas (every operator and function) and the
# sheet (edit/recalc, cap, copy/rename, CSV against hostile input).
$(BUILD_DIR)/test_ao_formula: tests/unit/test_ao_formula.c \
                          userspace/office/libaodoc/aocalc.c \
                          userspace/office/libaodoc/aocalc.h \
                          userspace/office/libaodoc/aodoc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I userspace/office/libaodoc \
	          tests/unit/test_ao_formula.c userspace/office/libaodoc/aocalc.c \
	          userspace/office/libaodoc/aodoc.c -o $@ -lm

$(BUILD_DIR)/test_ao_sheet: tests/unit/test_ao_sheet.c \
                          userspace/office/libaodoc/aocalc.c \
                          userspace/office/libaodoc/aocalc.h \
                          userspace/office/libaodoc/aodoc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I userspace/office/libaodoc \
	          tests/unit/test_ao_sheet.c userspace/office/libaodoc/aocalc.c \
	          userspace/office/libaodoc/aodoc.c -o $@ -lm

# OF6: slide model invariants, z-order, snapping and undo across reorders.
$(BUILD_DIR)/test_ao_slide: tests/unit/test_ao_slide.c \
                           userspace/office/libaodoc/aodeck.c \
                           userspace/office/libaodoc/aodeck.h \
                           userspace/office/libaodoc/aomodel.c \
                           userspace/office/libaodoc/aomodel.h \
                           userspace/office/libaodoc/aodoc.c \
                           userspace/office/libaodoc/aodoc.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I userspace/office/libaodoc \
	          tests/unit/test_ao_slide.c userspace/office/libaodoc/aodeck.c \
	          userspace/office/libaodoc/aomodel.c userspace/office/libaodoc/aodoc.c \
	          -o $@ -lm

# OF5: the grid -- viewport maths, selection, fill/paste, sort, filter.
$(BUILD_DIR)/test_ao_grid: tests/unit/test_ao_grid.c \
                          userspace/office/libaodoc/aogrid.c \
                          userspace/office/libaodoc/aogrid.h \
                          userspace/office/libaodoc/aocalc.c \
                          userspace/office/libaodoc/aocalc.h \
                          userspace/office/libaodoc/aodoc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I userspace/office/libaodoc \
	          tests/unit/test_ao_grid.c userspace/office/libaodoc/aogrid.c \
	          userspace/office/libaodoc/aocalc.c userspace/office/libaodoc/aodoc.c \
	          -o $@ -lm

$(BUILD_DIR)/test_ao_layout: tests/unit/test_ao_layout.c \
                          userspace/office/libaodoc/aolayout.c \
                          userspace/office/libaodoc/aolayout.h \
                          userspace/office/libaodoc/aomodel.c \
                          userspace/office/libaodoc/aodoc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_ao_layout.c userspace/office/libaodoc/aolayout.c \
	          userspace/office/libaodoc/aomodel.c \
	          userspace/office/libaodoc/aodoc.c -o $@

$(BUILD_DIR)/test_ao_undo: tests/unit/test_ao_undo.c \
                           userspace/office/libaodoc/aomodel.c \
                           userspace/office/libaodoc/aoundo.c \
                           userspace/office/libaodoc/aoundo.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_ao_undo.c userspace/office/libaodoc/aomodel.c \
	          userspace/office/libaodoc/aoundo.c \
	          userspace/office/libaodoc/aodoc.c -o $@

# OF1: the UTF-8 layer and the text layer.  Both compile the shipping source,
# so the decoder's rejection classes and the font loader's error paths are
# graded on the host before a guest ever boots them.
$(BUILD_DIR)/test_ao_utf8: tests/unit/test_ao_utf8.c \
                          userspace/office/libaodoc/aodoc.c \
                          userspace/office/libaodoc/aodoc.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 \
	          -I userspace/office/libaodoc \
	          $< userspace/office/libaodoc/aodoc.c -o $@

$(BUILD_DIR)/test_ao_glyph: tests/unit/test_ao_glyph.c \
                           userspace/office/libaoglyph/aoglyph.c \
                           userspace/office/libaoglyph/aoglyph.h \
                           userspace/office/libaodoc/aodoc.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 \
	          -I userspace/office/libaoglyph -I userspace/office/libaodoc \
	          $< userspace/office/libaoglyph/aoglyph.c \
	          userspace/office/libaodoc/aodoc.c -o $@

# RESIDUE2 T4: the lexical canonicaliser under the VFS resolver rework and
# the installation policy — same rule, the shipping source is the test.
$(BUILD_DIR)/test_vfs_path: tests/unit/test_vfs_path.c \
                            kernel/fs/path.c kernel/fs/path.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_vfs_path.c kernel/fs/path.c -o $@

# RESIDUE2 T4: the select()-backed epoll triple — compiled against the guest
# headers, linked against the host libc's select (see the test header).
$(BUILD_DIR)/test_epoll: tests/unit/test_epoll.c \
                         lib/libc/src/epoll.c lib/libc/include/sys/epoll.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 \
	          -I lib/libc/include -I . \
	          tests/unit/test_epoll.c lib/libc/src/epoll.c -o $@

# RESIDUE2 T4: the line editor core (pure state machine + history ring).
$(BUILD_DIR)/test_readline: tests/unit/test_readline.c \
                            lib/libc/src/readline.c lib/libc/include/readline.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 \
	          -I lib/libc/include -I . \
	          tests/unit/test_readline.c lib/libc/src/readline.c -o $@

# RESIDUE2 T4: last-ULP review of the shipping libm kernels.  The kernels
# are lifted verbatim out of libc.c/math_extra.c by the extractor (a_*
# names, in-body calls rewritten in-tree), so the test grades the SAME
# code that ships in the image against the host's long-double reference.
$(BUILD_DIR)/libc_math_gen.c: tools/extract_libc_impls.py \
                              lib/libc/src/libc.c lib/libc/src/math_extra.c
	@mkdir -p $(BUILD_DIR)
	python3 tools/extract_libc_impls.py --math-review $@

$(BUILD_DIR)/test_mathulp: tests/unit/test_mathulp.c $(BUILD_DIR)/libc_math_gen.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I $(BUILD_DIR) -I . \
	          tests/unit/test_mathulp.c -o $@ -lm

# The initrd directory view is derived from a flat file table, so it is tested
# against the real parser rather than a reimplementation.
$(BUILD_DIR)/test_initrd_dirs: tests/unit/test_initrd_dirs.c kernel/fs/initrd.c \
                               kernel/fs/initrd.h kernel/fs/vfs.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_initrd_dirs.c kernel/fs/initrd.c -o $@

# Same shape as test_initrd_dirs, but the kmalloc stub can be told to fail:
# FIX_R4's gate is that initrd_init() reports the pool allocation failure
# instead of dereferencing the NULL pool.
$(BUILD_DIR)/test_initrd_allocfail: tests/unit/test_initrd_allocfail.c kernel/fs/initrd.c \
                                    kernel/fs/initrd.h kernel/fs/vfs.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
	          tests/unit/test_initrd_allocfail.c kernel/fs/initrd.c -o $@

$(BUILD_DIR)/test_vfs: tests/unit/test_vfs.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I . $< -o $@

$(BUILD_DIR)/test_network: tests/unit/test_network.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I . $< -o $@

# X3: DNS reliability — compiles the real resolver/parser modules with the
# kernel environment stubbed (fake clock, scripted transport).
$(BUILD_DIR)/test_dns: tests/unit/test_dns.c kernel/net/dns_parse.c kernel/net/dns.c \
		kernel/net/dns_parse.h kernel/net/dns.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -DAURALITE_DNS_HOST_TEST -I . \
		tests/unit/test_dns.c kernel/net/dns_parse.c kernel/net/dns.c -o $@

# X5: TCP hardening policy — pure header (RTO/PMTUD ladder/scheduler/sequencer).
$(BUILD_DIR)/test_tcp_x5: tests/unit/test_tcp_x5.c kernel/net/tcp_x5.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I . \
		tests/unit/test_tcp_x5.c -o $@

# M6 (MATURITY_PLAN.md): fast retransmit/recovery, Nagle, delayed ACK and
# TIME_WAIT — pure policy header, testable without a NIC.
$(BUILD_DIR)/test_tcp_m6: tests/unit/test_tcp_m6.c kernel/net/tcp_m6.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
		tests/unit/test_tcp_m6.c -o $@

# M6c (MATURITY_PLAN.md): SACK prerequisites — TCP option codec and a
# multi-segment retransmit queue.  Pure policy, testable without a NIC.
$(BUILD_DIR)/test_tcp_m6c: tests/unit/test_tcp_m6c.c kernel/net/tcp_m6c.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
		tests/unit/test_tcp_m6c.c -o $@

# M6d (MATURITY_PLAN.md): SACK (RFC 2018) — block codec, queue marking,
# hole selection.  Pure policy on top of the M6c prerequisites.
$(BUILD_DIR)/test_tcp_m6d: tests/unit/test_tcp_m6d.c kernel/net/tcp_m6d.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
		tests/unit/test_tcp_m6d.c -o $@

# M6e (MATURITY_PLAN.md): listen backlog, SO_REUSEADDR, keepalive.
$(BUILD_DIR)/test_tcp_m6e: tests/unit/test_tcp_m6e.c kernel/net/tcp_m6e.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . \
		tests/unit/test_tcp_m6e.c -o $@

# X4: IPv4 fragment reassembly — pure engine, injected clock.
$(BUILD_DIR)/test_ip_reasm: tests/unit/test_ip_reasm.c kernel/net/ip_reasm.c \
		kernel/net/ip_reasm.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I . tests/unit/test_ip_reasm.c -o $@

# USB_PLAN U1: xHCI event-ring cycle/wrap arithmetic.  Pure logic, tested
# off-hardware -- this is where the classic "works once, then hangs" xHCI
# bug lives, and a guest test alone would not isolate it.
$(BUILD_DIR)/test_xhci_ring: tests/unit/test_xhci_ring.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I . tests/unit/test_xhci_ring.c -o $@

# X7: IPv6 address helpers — pure engine, compiled straight in.
$(BUILD_DIR)/test_ipv6_addr: tests/unit/test_ipv6_addr.c kernel/net/ipv6_addr.c \
		kernel/net/ipv6_addr.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I . tests/unit/test_ipv6_addr.c -o $@

$(BUILD_DIR)/test_elf: tests/unit/test_elf.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I . $< -o $@

$(BUILD_DIR)/test_gui: tests/unit/test_gui.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I . $< -o $@

$(BUILD_DIR)/test_process: tests/unit/test_process.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I . $< -o $@

$(BUILD_DIR)/test_spinlock: tests/unit/test_spinlock.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I . $< -o $@ -lpthread

$(BUILD_DIR)/test_fat32: tests/unit/test_fat32.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -O2 -I . $< -o $@

$(BUILD_DIR)/test_errno: tests/unit/test_errno.c lib/libc/include/errno.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_ctype: tests/unit/test_ctype.c lib/libc/include/ctype.h \
                         lib/libc/include/limits.h lib/libc/include/stdbool.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# HOME_PLAN H0: the /etc/passwd parser gate.  Compiles the SHIPPED parser
# body (kernel/fs/home.c) a second time on the host, so the grammar is
# tested at unit speed instead of one boot per case.  The second lane builds
# a mutation (the 6-field default-shell rule removed) and REQUIRES exit 1 --
# a gate that cannot fail is indistinguishable from a clean tree.
TEST_HOME_PASSWD_DEPS := tests/unit/test_home_passwd.c kernel/fs/home.c \
                         kernel/fs/home.h kernel/fs/vfs.h kernel/fs/tmpfs.h
$(BUILD_DIR)/test_home_passwd: $(TEST_HOME_PASSWD_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . -I kernel \
	           tests/unit/test_home_passwd.c -o $@
	@$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . -I kernel \
	           -DTEST_MUTATE_PARSE=1 tests/unit/test_home_passwd.c \
	           -o $@.mut
	@if ./$@.mut >/dev/null 2>&1; then \
	    echo "test_home_passwd: mutation lane PASSED -- the gate cannot fail"; \
	    exit 1; \
	fi
	@echo "[home] mutation lane red as required (planted defect detected)"

$(BUILD_DIR)/test_open_flags: tests/unit/test_open_flags.c lib/libc/include/fcntl.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_lseek: tests/unit/test_lseek.c lib/libc/include/sys/uio.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_signals: tests/unit/test_signals.c lib/libc/include/signal.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_termios: tests/unit/test_termios.c lib/libc/include/termios.h lib/libc/include/sys/ioctl.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_jobcontrol: tests/unit/test_jobcontrol.c lib/libc/include/sys/wait.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_permissions: tests/unit/test_permissions.c lib/libc/include/unistd.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# RESIDUE3 C2: the refcount table, compiled from the SAME translation unit the
# kernel links (kernel/mm/aspace.c) -- no mock of the logic under test.
$(BUILD_DIR)/test_aspace: tests/unit/test_aspace.c kernel/mm/aspace.c \
                          kernel/mm/aspace.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< kernel/mm/aspace.c -o $@

# RESIDUE3 C4: the MSI/MSI-X capability walker, compiled from the SAME
# translation unit the kernel links (drivers/pci/msi_caps.c) -- the transport
# is injected as an accessor table, so no device is mocked, only config space.
$(BUILD_DIR)/test_msi_caps: tests/unit/test_msi_caps.c drivers/pci/msi_caps.c \
                            drivers/pci/msi_caps.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< drivers/pci/msi_caps.c -o $@

# RESIDUE3 C5b: the HID report-descriptor parser, compiled from the SAME
# translation unit the kernel links (drivers/usb/hid_report.c).  Descriptors
# are byte arrays in the test, so the parser is exercised, not a mock of it.
$(BUILD_DIR)/test_usb_hid_report: tests/unit/test_usb_hid_report.c \
                                  drivers/usb/hid_report.c drivers/usb/hid_report.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< drivers/usb/hid_report.c -o $@

# RESIDUE3 C5b: EHCI queue-head capability words (split-transaction fields).
$(BUILD_DIR)/test_usb_ehci_qh: tests/unit/test_usb_ehci_qh.c \
                              drivers/usb/ehci_qh.c drivers/usb/ehci_qh.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< drivers/usb/ehci_qh.c -o $@

# RESIDUE3 C5b: USB BOT command-status wrapper (short / over-long / stale tag).
$(BUILD_DIR)/test_usb_msc_csw: tests/unit/test_usb_msc_csw.c \
                               drivers/usb/msc_csw.c drivers/usb/msc_csw.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< drivers/usb/msc_csw.c -o $@

# RESIDUE3 C6: the Bluetooth HCI command/event round trip, driven by a
# scripted controller (QEMU has no Bluetooth device at all).
$(BUILD_DIR)/test_bt_transport: tests/unit/test_bt_transport.c \
                                drivers/bluetooth/bt_transport.c \
                                drivers/bluetooth/bt_transport.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< drivers/bluetooth/bt_transport.c -o $@

# RESIDUE3 C7: window-scaling arithmetic (hostile option blocks included).
$(BUILD_DIR)/test_tcp_wscale: tests/unit/test_tcp_wscale.c \
                              kernel/net/tcp_wscale.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

# RESIDUE3 C7b: NVMe queue/command encoding (the silent-death half).
$(BUILD_DIR)/test_nvme_proto: tests/unit/test_nvme_proto.c \
                              drivers/nvme/nvme_proto.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_cow: tests/unit/test_cow.c
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . $< -o $@

$(BUILD_DIR)/test_slab: tests/unit/test_slab.c kernel/mm/slab.c kernel/mm/slab.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . tests/unit/test_slab.c kernel/mm/slab.c -o $@

# ---- Package tool (SDK_PLAN phase S4) ----
#
# mkapkg links the SAME parser the OS uses (lib/libc/src/apkg.c), so the writer
# and the reader cannot disagree about the format.  The two translation units
# are compiled SEPARATELY and with different include paths on purpose:
# apkg.c is AuraLite code and needs lib/libc/include, while mkapkg.c is a host
# program that needs the HOST's stdio.h -- putting lib/libc/include ahead of it
# would hide fseek/ftell behind AuraLite's freestanding subset.
MKAPKG := $(BUILD_DIR)/mkapkg

$(BUILD_DIR)/apkg_host.o: lib/libc/src/apkg.c lib/libc/include/apkg.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I lib/libc/include -c $< -o $@

$(BUILD_DIR)/mkapkg.o: tools/mkapkg.c lib/libc/include/apkg.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -O2 -I . -c $< -o $@

$(MKAPKG): $(BUILD_DIR)/mkapkg.o $(BUILD_DIR)/apkg_host.o
	$(HOST_CC) $^ -o $@
	@echo "[host] $@"


# ---- DOOM (DOOM_PLAN.md) ----
#
# The engine is NOT vendored into this repository.  DOOM's source is
# GPL-2.0 and AuraLite is Apache-2.0; the FSF considers those incompatible
# (Apache's patent-termination and indemnity clauses are "further
# restrictions" GPLv2 forbids).  So `make doom` FETCHES doomgeneric into
# build/, compiles it there, and the repository ships only
# doom/doomgeneric_auralite.c -- AuraLite's own platform layer under
# AuraLite's own licence.  A user who runs this target builds a GPL-2.0
# binary on their own machine, which is fine; what AuraLite never does is
# distribute one.
#
# Everything below is therefore opt-in and off the default build path.
DOOM_DIR     := $(BUILD_DIR)/doom
DOOM_SRC     := $(DOOM_DIR)/doomgeneric/doomgeneric
DOOM_REPO    := https://github.com/ozkl/doomgeneric.git
# Pinned engine commit (upstream HEAD at pin time, subject "boolean fix").
DOOM_REPO_COMMIT := dcb7a8dbc7a16ce3dda29382ac9aae9d77d21284
DOOM_ELF     := $(USER_BUILD)/doom.elf
DOOM_WAD_URL := https://github.com/freedoom/freedoom/releases/download/v0.13.0/freedoom-0.13.0.zip
DOOM_WAD     := $(DOOM_DIR)/freedoom1.wad
# SHA-256 of the release archive and of the extracted WAD.  Both are
# checked: the archive before it is unpacked, the WAD before it is used.
DOOM_WAD_ZIP_SHA256 := 3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59
DOOM_WAD_SHA256     := 7323bcc168c5a45ff10749b339960e98314740a734c30d4b9f3337001f9e703d

$(DOOM_SRC):
	@mkdir -p $(DOOM_DIR)
	@echo "[doom] fetching doomgeneric (GPL-2.0, not vendored -- see the"
	@echo "[doom] licensing note in doom/doomgeneric_auralite.c)"
	@if ! { mkdir -p $(DOOM_DIR)/doomgeneric && git -C $(DOOM_DIR)/doomgeneric init -q \
	       && git -C $(DOOM_DIR)/doomgeneric fetch -q --depth 1 $(DOOM_REPO) $(DOOM_REPO_COMMIT) \
	       && git -C $(DOOM_DIR)/doomgeneric checkout -q FETCH_HEAD; }; then \
	    rm -rf $(DOOM_DIR)/doomgeneric; \
	    echo "[doom] FAILED to fetch doomgeneric $(DOOM_REPO_COMMIT)" >&2; exit 1; \
	fi
	@echo "[doom] $$(ls $(DOOM_SRC)/*.c | wc -l) engine sources"

# Freedoom's data is BSD-licensed and freely redistributable, unlike the
# original DOOM WADs.  Fetched rather than committed: it is ~20 MB of
# generated data that would bloat every clone of this repository.
$(DOOM_WAD):
	@mkdir -p $(DOOM_DIR)
	@echo "[doom] fetching Freedoom (BSD-licensed game data)"
	@curl -fsSL $(DOOM_WAD_URL) -o $(DOOM_DIR)/freedoom.zip
	@if ! echo "$(DOOM_WAD_ZIP_SHA256)  $(DOOM_DIR)/freedoom.zip" | sha256sum -c --status >/dev/null 2>&1; then \
	    rm -f $(DOOM_DIR)/freedoom.zip; \
	    echo "[doom] freedoom.zip checksum mismatch -- refusing to unpack" >&2; exit 1; \
	fi
	@cd $(DOOM_DIR) && unzip -qo freedoom.zip && cp freedoom-*/freedoom1.wad . && rm -rf freedoom-* freedoom.zip
	@if ! echo "$(DOOM_WAD_SHA256)  $(DOOM_WAD)" | sha256sum -c --status >/dev/null 2>&1; then \
	    rm -f $(DOOM_WAD); \
	    echo "[doom] freedoom1.wad checksum mismatch" >&2; exit 1; \
	fi
	@echo "[doom] $$(du -h $(DOOM_WAD) | cut -f1) $(DOOM_WAD)"

# No platform #defines and no patches: the engine builds against
# AuraLite's libc as it stands.  Getting there meant filling real gaps
# rather than working around them -- fseek/ftell/rewind, memmove, abs and
# system() were missing, and SEEK_* lived only in <unistd.h> instead of
# <stdio.h>.  Every one is a plain C-library conformance gap that any
# ported program would hit, so they were fixed in libc where they belong.
# The tempting shortcut, -D__DJGPP__, silences the system() call but then
# demands a DOS <go32.h> -- which is how one workaround becomes two.
#
# -w because these are third-party sources: their warnings are not ours to
# fix, and -Werror on code we do not own turns every upstream change into a
# build break.
# through system().  That is the only part of the engine AuraLite's libc
# cannot satisfy, and the upstream source already guards it behind a
# platform check -- so no patching of GPL sources is needed, which keeps
# this a clean "compile, don't modify" boundary.
DOOM_CFLAGS := $(USER_CFLAGS) -w -I lib/libauragui/include -I $(DOOM_SRC)

# The engine's own sources, minus the backends for other platforms.
# The engine's source list, taken from upstream's own Makefile rather than
# guessed at with a wildcard-and-filter.
#
# That is the difference between a list that is right and one that happens
# to work: the tree also ships backends for SDL, X11, Allegro, Windows,
# emscripten and the Linux VT, plus their sound and music drivers, and a
# filter has to enumerate every one of them correctly or the build dies on
# a missing <allegro/base.h>.  Upstream already maintains the correct list
# in SRC_DOOM; this reads it and swaps their xlib backend for ours.
#
# Recursively expanded (=, not :=) on purpose: the sources do not exist
# until the fetch rule has run, so this must be evaluated when the recipe
# runs rather than when the Makefile is parsed.
DOOM_UPSTREAM_OBJS = $(shell sed -n 's/^SRC_DOOM = //p' \
                       $(DOOM_SRC)/Makefile 2>/dev/null)
# `dummy.o` is NOT filtered out, and that is deliberate.  Upstream's
# dummy.c is not a placeholder: it holds the definitions of `drone` and
# `net_client_connected` for builds without net_client.c (which
# doomgeneric does not ship).  Dropping it linked cleanly until upstream
# commit dcb7a8d ("boolean fix"), after which the link fails with
# `undefined symbol: drone` / `net_client_connected` from d_loop.c and
# d_main.c.  Its only other content, I_InitTimidityConfig(), is guarded by
# `#ifndef FEATURE_SOUND` and the sole competing definition lives in
# i_sdlmusic.c, which SRC_DOOM does not list -- so there is no duplicate
# symbol to avoid.  Only the xlib backend is genuinely ours to replace.
DOOM_ENGINE_SRCS = $(patsubst %.o,$(DOOM_SRC)/%.c, \
                     $(filter-out doomgeneric_xlib.o, \
                       $(DOOM_UPSTREAM_OBJS)))

# ---------------------------------------------------------------------------
# DOOM_PLAN.md D7: the WIN32 build of the same engine, through `w32run`.
#
# Same licence boundary as `doom` above: the GPL sources are fetched into
# build/ and compiled there, never committed.  What differs is the platform
# layer -- upstream's doomgeneric_win.c instead of doomgeneric_auralite.c --
# because the point of D7 is to be a stranger's Win32 program knocking on the
# W32 personality's door, not AuraLite's own code doing it.
#
# Upstream spells the header `<Windows.h>`; a case-sensitive filesystem has no
# such file, and patching GPL sources to fix a case is not on the table.  So
# the rule builds a one-file shim include directory instead.
#
#   make doom-win    -> build/doom/doom_w32.exe   (not on any default path)
#
DOOM_W32_EXE  := $(DOOM_DIR)/doom_w32.exe
DOOM_W32_SHIM := $(DOOM_DIR)/winhdr/Windows.h

$(DOOM_W32_SHIM):
	@mkdir -p $(dir $@)
	@printf '#include <windows.h>\n' > $@

$(DOOM_W32_EXE): $(DOOM_SRC) $(DOOM_W32_SHIM) $(W32_MINGW_STAMP)
	@mkdir -p $(dir $@)
	@echo "[doom-win] compiling the Win32 build of the engine"
	@$(MINGW_CC) -w -O2 -I $(DOOM_SRC) -I $(DOOM_DIR)/winhdr \
	    $(DOOM_ENGINE_SRCS) $(DOOM_SRC)/doomgeneric_win.c -o $@ \
	    -lkernel32 -luser32 -lgdi32 -lwinmm
	@echo "[doom-win] $$(du -h $@ | cut -f1) $@ -- $$($(MINGW_OBJDUMP) -p $@ \
	    | grep -c 'DLL Name') imported DLLs"

doom-win: $(DOOM_W32_EXE)
	@$(MINGW_OBJDUMP) -p $(DOOM_W32_EXE) | sed -n '/DLL Name/p'

.PHONY: doom-win

doom: $(DOOM_ELF)

$(DOOM_ELF): $(DOOM_SRC) doom/doomgeneric_auralite.c $(USER_COMMON)              $(USER_GUI_OBJ) lib/libc/user.ld
	@mkdir -p $(DOOM_DIR)/obj $(USER_BUILD)
	@echo "[doom] compiling the engine ($$(echo $(DOOM_ENGINE_SRCS) | wc -w) files)"
	@for f in $(DOOM_ENGINE_SRCS); do 	    o=$(DOOM_DIR)/obj/$$(basename $$f .c).o; 	    $(HOST_CC) $(DOOM_CFLAGS) -c $$f -o $$o || exit 1; 	done
	@$(HOST_CC) $(DOOM_CFLAGS) -c doom/doomgeneric_auralite.c 	    -o $(DOOM_DIR)/obj/doomgeneric_auralite.o
	$(LD) $(USER_LDFLAGS) $(DOOM_DIR)/obj/*.o 	    $(USER_COMMON_LNK) $(USER_GUI_OBJ) -o $@
	@echo "[link] $@ ($$(du -h $@ | cut -f1))"

# The WAD travels on its own FAT32 disk, not in the initrd.
#
# Not a preference -- a constraint.  The BIOS loader reserves a 32 MiB slot
# for initrd.tar (tools/mkisoimage_dual.sh enforces it), the initrd is
# already ~8 MiB (~20 MiB with the self-host closure staged), and the
# smallest Freedoom IWAD is 22 MiB.  The kernel
# already mounts a FAT32 volume found at LBA 64 of the first AHCI disk as
# /fat, so the image below is built to exactly that layout: 64 empty sectors
# and then the filesystem.  Getting that offset wrong is not a mount
# failure, it is worse -- the kernel sees no signature and FORMATS the disk,
# silently destroying the WAD.
DOOM_DISK := $(DOOM_DIR)/doomdisk.img

$(DOOM_DISK): $(DOOM_WAD) $(DOOM_ELF)
	@echo "[doom] building the WAD disk (FAT32 at LBA 64)"
	@rm -f $@ $(DOOM_DIR)/fatpart.img
	@dd if=/dev/zero of=$(DOOM_DIR)/fatpart.img bs=1M count=64 status=none
	@mformat -i $(DOOM_DIR)/fatpart.img -F -h 32 -s 32 -t 128 ::
	@mmd -i $(DOOM_DIR)/fatpart.img ::/doom
	@mcopy -i $(DOOM_DIR)/fatpart.img $(DOOM_WAD) ::/doom/freedoom1.wad
# The binary rides on the same disk as its data, rather than in the initrd.
# Two reasons, and the first is decisive: doom.elf is ~490 KiB and the
# initrd is already ~8 MiB (~20 MiB with the self-host closure) of a
# 32 MiB BIOS-loader budget that
# mkisoimage_dual.sh enforces, so it simply does not fit.  The second is
# that it keeps GPL-2.0-derived build output out of the default image
# entirely -- `make iso` produces exactly what it did before.
	@strip -s $(DOOM_ELF) -o $(DOOM_DIR)/doom.stripped
	@mcopy -i $(DOOM_DIR)/fatpart.img $(DOOM_DIR)/doom.stripped ::/doom/doom
	@dd if=/dev/zero of=$@ bs=512 count=64 status=none
	@cat $(DOOM_DIR)/fatpart.img >> $@
	@rm -f $(DOOM_DIR)/fatpart.img
	@echo "[doom] $$(du -h $@ | cut -f1) $@"

# Build an ISO with doom.elf installed, then boot it with the WAD disk
# attached.  Separate from `make run` so the default path stays free of a
# 28 MB download and of any GPL-licensed build output.
run-doom: $(DOOM_DISK) iso
	@echo "[doom] booting; at the shell type: run /fat/doom/doom"
	qemu-system-x86_64 \
	    -drive file=$(BUILD_DIR)/auralite.iso,format=raw,if=ide,snapshot=on \
	    -drive id=wad,file=$(DOOM_DISK),format=raw,if=none,snapshot=on \
	    -device ahci,id=ahci -device ide-hd,drive=wad,bus=ahci.0 \
	    -boot order=c -m 512M -smp 2 -cpu qemu64 -no-reboot \
	    -vga std

.PHONY: doom run-doom

# ---- SDK (SDK_PLAN phase S1) ----
#
# `make sdk` assembles everything an out-of-tree application needs into
# build/sdk.  It is ASSEMBLED FROM THE REAL SOURCES, never a copy kept in the
# repository: a duplicated header is wrong the moment either side changes, and
# nobody notices until a user's program misbehaves.
#
# `make sdk-check` then builds examples/ AGAINST THE STAGED SDK -- not against
# the source tree.  That distinction is the whole point.  If the examples could
# reach into lib/libc/include directly they would keep building after the SDK
# stopped being sufficient, and the check would prove nothing.
SDK_DIR := $(BUILD_DIR)/sdk
# The initrd staging step hands each example `AURALITE_SDK=$(CURDIR)/$(SDK_DIR)`.
# That prefix is only correct for a RELATIVE BUILD_DIR; an absolute one
# (`make iso BUILD_DIR=/tmp/x`, the OTA O2 cold-build lane) produced
# "/repo//tmp/x/sdk" and the example sub-makes died on the missing
# auralite.mk.  $(abspath) normalises both shapes to one absolute path.
SDK_DIR_ABS := $(abspath $(SDK_DIR))

sdk: libs $(USER_BUILD)/crt0.o
	@rm -rf $(SDK_DIR)
	@mkdir -p $(SDK_DIR)/include $(SDK_DIR)/lib
	@cp -r lib/libc/include/. $(SDK_DIR)/include/
	@cp lib/libauragui/include/auragui.h $(SDK_DIR)/include/
	@mkdir -p $(SDK_DIR)/include/GL
	@cp lib/libgl/include/GL/*.h $(SDK_DIR)/include/GL/
	@mkdir -p $(SDK_DIR)/include/atls
	@cp lib/libatls/include/atls/*.h $(SDK_DIR)/include/atls/
	@cp "$(LIBAURAC)" "$(LIBAURAGUI)" $(LIBAGL) $(LIBATLS) $(SDK_DIR)/lib/
	@cp $(USER_BUILD)/crt0.o $(SDK_DIR)/lib/
	@cp lib/libc/user.ld $(SDK_DIR)/
	@bash tools/mksdk.sh $(SDK_DIR)
	@echo "[sdk] $(SDK_DIR) ($$(find $(SDK_DIR) -type f | wc -l) files)"

sdk-check: sdk
	@bash tools/sdk_check.sh $(SDK_DIR)

# ---- Win32 SDK (WIN32_PLAN.md W32-8) ----
#
# Mirrors `make sdk`, but for building Win32 programs against this
# personality.  What it stages is deliberately small: the import libraries
# and the examples.  There are no headers to ship -- a Win32 program uses
# mingw-w64's <windows.h> on the host, which is the whole point of a
# personality, and vendoring a copy would duplicate something that already
# exists and would go stale.
W32_SDK_DIR := $(BUILD_DIR)/w32-sdk

w32-sdk: $(K32_IMPLIB) $(U32_IMPLIB) $(G32_IMPLIB) $(C32_IMPLIB) $(A32_IMPLIB)
	@rm -rf $(W32_SDK_DIR)
	@mkdir -p $(W32_SDK_DIR)/lib $(W32_SDK_DIR)/examples
	@cp "$(K32_IMPLIB)" "$(U32_IMPLIB)" $(G32_IMPLIB) $(C32_IMPLIB) $(A32_IMPLIB) $(W32_SDK_DIR)/lib/
	@cp -r w32/examples/. $(W32_SDK_DIR)/examples/
	@cp docs/win32.md $(W32_SDK_DIR)/
	@cp w32/PROVENANCE.md w32/LICENSING.md $(W32_SDK_DIR)/ 2>/dev/null || true
	@bash tools/mkw32sdk.sh $(W32_SDK_DIR)
	@echo "[w32-sdk] $(W32_SDK_DIR) ($$(find $(W32_SDK_DIR) -type f | wc -l) files)"

# Build every example against the staged SDK, exactly as sdk-check does:
# if they could reach into the source tree they would keep building after
# the SDK stopped being sufficient, and the check would prove nothing.
w32-sdk-check: w32-sdk
	@bash tools/w32_sdk_check.sh $(W32_SDK_DIR)

clean:
	rm -rf $(BUILD_DIR)

# ---- QEMU integration tests ----
# Each case in tests/integration/cases/ boots the ISO in QEMU and asserts on
# the serial console.  Logs are written to build/integration-logs/.
test-integration: iso
	@bash tests/integration/run_all.sh

test-integration-fast: iso
	@bash tests/integration/run_all.sh --fast

# Convenience: run host unit tests AND QEMU integration tests.
test: test-unit test-integration

# M6v: optional open-handoff hooks change struct vfs_ops; rebuild ALL C/asm
# producers/consumers, filtering out Rust archives. No compiler depfiles yet.
$(filter $(BUILD_DIR)/%.o,$(KERNEL_OBJS) $(KERNEL32_OBJS) $(KERNELRV_OBJS) $(KERNELA64_OBJS)): kernel/fs/vfs.h kernel/fs/vfs_open_guard.h kernel/fs/aurafs_admission.h kernel/fs/vfs_truncate_path.h kernel/fs/vfs_stat_internal.h kernel/fs/vfs_stat_path.h kernel/fs/vfs_fstat_guard.h kernel/fs/vfs_lstat_guard.h kernel/fs/vfs_readlink_guard.h kernel/fs/vfs_readdir_path.h
$(filter $(BUILD_DIR)/%,$(UNIT_TESTS)): kernel/fs/vfs.h
$(BUILD_DIR)/kernel/fs/vfs.o: kernel/fs/vfs_open_guard.h
$(BUILD_DIR)/kernel/fs/btrfs.o: kernel/fs/aurafs_admission.h
$(BUILD_DIR)/test_aurafs_m6 $(BUILD_DIR)/test_aurafs_power: kernel/fs/aurafs_admission.h
$(BUILD_DIR)/test_aurafs_open_gate: tests/unit/test_aurafs_open_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h \
    kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_open_gate.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_snapshot_gate: tests/unit/test_aurafs_snapshot_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h \
    kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_snapshot_gate.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_audit_gate: tests/unit/test_aurafs_audit_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h \
    kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_audit_gate.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_sync_gate: tests/unit/test_aurafs_sync_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h \
    kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_sync_gate.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_read_gate: tests/unit/test_aurafs_read_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h \
    kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_read_gate.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_write_gate: tests/unit/test_aurafs_write_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h \
    kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_write_gate.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_open_exclusive: tests/unit/test_aurafs_open_exclusive.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h \
    kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_open_exclusive.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_truncate_gate: tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h \
    kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_truncate_gate.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_path_truncate: tests/unit/test_aurafs_path_truncate.c tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_path_truncate.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_truncate_tail: tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_truncate_tail.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_write_gap: tests/unit/test_aurafs_write_gap.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_write_gap.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_read_extent: tests/unit/test_aurafs_read_extent.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_read_extent.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_stat_gate: tests/unit/test_aurafs_stat_gate.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_stat_gate.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_path_stat: tests/unit/test_aurafs_path_stat.c tests/unit/test_aurafs_stat_gate.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_stat_internal.h kernel/fs/vfs_stat_path.h kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_path_stat.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_fstat: tests/unit/test_aurafs_fstat.c tests/unit/test_aurafs_stat_gate.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_fstat_guard.h kernel/fs/vfs_stat_internal.h kernel/fs/vfs_stat_path.h kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_fstat.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_lstat: tests/unit/test_aurafs_lstat.c tests/unit/test_aurafs_stat_gate.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_lstat_guard.h kernel/fs/vfs_stat_internal.h kernel/fs/vfs_stat_path.h kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_lstat.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_readlink: tests/unit/test_aurafs_readlink.c tests/unit/test_aurafs_stat_gate.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_readlink_guard.h kernel/fs/vfs_stat_internal.h kernel/fs/vfs_stat_path.h kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_readlink.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_readdir_gate: tests/unit/test_aurafs_readdir_gate.c tests/unit/test_aurafs_stat_gate.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_readlink_guard.h kernel/fs/vfs_stat_internal.h kernel/fs/vfs_stat_path.h kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_readdir_gate.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_path_readdir: tests/unit/test_aurafs_path_readdir.c tests/unit/test_aurafs_readdir_gate.c tests/unit/test_aurafs_stat_gate.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_truncate_gate.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_readdir_path.h kernel/fs/vfs_stat_internal.h kernel/fs/vfs_stat_path.h kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_path_readdir.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_readdir_errors: tests/unit/test_aurafs_readdir_errors.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_readdir_path.h kernel/fs/vfs_stat_internal.h kernel/fs/vfs_stat_path.h kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_readdir_errors.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

$(BUILD_DIR)/test_aurafs_namespace_errors: tests/unit/test_aurafs_namespace_errors.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_readdir_path.h kernel/fs/vfs_stat_internal.h kernel/fs/vfs_stat_path.h kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_namespace_errors.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

# FSMODERN M6aq: checked point descent, lookup error != absent, insert-only names, rename destination rules
$(BUILD_DIR)/test_aurafs_lookup_errors: tests/unit/test_aurafs_lookup_errors.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_readdir_path.h kernel/fs/vfs_stat_internal.h kernel/fs/vfs_stat_path.h kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_lookup_errors.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@

# FSMODERN M6ar: mount guard + reachability audit prove separator ranges.
$(BUILD_DIR)/test_aurafs_separator_range: tests/unit/test_aurafs_separator_range.c tests/unit/test_aurafs_truncate_tail.c tests/unit/test_aurafs_m6.c \
    kernel/fs/btrfs.c kernel/fs/btrfs.h kernel/fs/aurafs_admission.h kernel/fs/vfs.h \
    kernel/fs/vfs_readdir_path.h kernel/fs/vfs_stat_internal.h kernel/fs/vfs_stat_path.h kernel/fs/vfs_truncate_path.h kernel/fs/vfs_open_guard.h kernel/fs/vfsmount.h kernel/fs/fsformat.h \
    kernel/fs/buffer_cache.c kernel/fs/buffer_cache.h kernel/fs/blkdev.c kernel/fs/blkdev.h \
    kernel/lib/sha256.c tools/fsbench/clock_math.h
	@mkdir -p $(BUILD_DIR)
	$(HOST_CC) -std=c11 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -O1 -g \
	          -pthread -ffunction-sections -fdata-sections -I . tests/unit/test_aurafs_separator_range.c \
	          kernel/fs/buffer_cache.c kernel/fs/blkdev.c kernel/lib/sha256.c \
	          -Wl,--gc-sections -o $@
