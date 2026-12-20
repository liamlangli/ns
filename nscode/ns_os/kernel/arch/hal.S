// hal.S - AArch64 hardware abstraction primitives for ns_os.
// Every MMIO helper uses single-register ldr/str without writeback so HVF
// always receives a valid syndrome (ISV = 1).

.section __TEXT,__text,regular,pure_instructions

// ---- MMIO accessors ----
.globl _hal_mmio_read32
.p2align 2
_hal_mmio_read32:
    ldr  w0, [x0]
    dsb  ld
    ret

.globl _hal_mmio_write32
.p2align 2
_hal_mmio_write32:
    dsb  st
    str  w1, [x0]
    ret

.globl _hal_mmio_read8
.p2align 2
_hal_mmio_read8:
    ldrb w0, [x0]
    dsb  ld
    ret

.globl _hal_mmio_write8
.p2align 2
_hal_mmio_write8:
    dsb  st
    strb w1, [x0]
    ret

// ---- Plain memory accessors ----
.globl _hal_mem_read64
.p2align 2
_hal_mem_read64:
    ldr  x0, [x0]
    ret

.globl _hal_mem_write64
.p2align 2
_hal_mem_write64:
    str  x1, [x0]
    ret

.globl _hal_mem_read32
.p2align 2
_hal_mem_read32:
    ldr  w0, [x0]
    ret

.globl _hal_mem_write32
.p2align 2
_hal_mem_write32:
    str  w1, [x0]
    ret

.globl _hal_mem_read8
.p2align 2
_hal_mem_read8:
    ldrb w0, [x0]
    ret

.globl _hal_mem_write8
.p2align 2
_hal_mem_write8:
    strb w1, [x0]
    ret

// ---- System registers ----
.globl _hal_current_el
.p2align 2
_hal_current_el:
    mrs  x0, CurrentEL
    lsr  x0, x0, #2
    ret

.globl _hal_read_midr
.p2align 2
_hal_read_midr:
    mrs  x0, midr_el1
    ret

.globl _hal_read_mpidr
.p2align 2
_hal_read_mpidr:
    mrs  x0, mpidr_el1
    ret

.globl _hal_read_mmfr0
.p2align 2
_hal_read_mmfr0:
    mrs  x0, id_aa64mmfr0_el1
    ret

.globl _hal_read_sctlr
.p2align 2
_hal_read_sctlr:
    mrs  x0, sctlr_el1
    ret

.globl _hal_read_tcr
.p2align 2
_hal_read_tcr:
    mrs  x0, tcr_el1
    ret

.globl _hal_read_ttbr0
.p2align 2
_hal_read_ttbr0:
    mrs  x0, ttbr0_el1
    ret

.globl _hal_read_vbar
.p2align 2
_hal_read_vbar:
    mrs  x0, vbar_el1
    ret

.globl _hal_read_daif
.p2align 2
_hal_read_daif:
    mrs  x0, daif
    ret

.globl _hal_read_cntfrq
.p2align 2
_hal_read_cntfrq:
    mrs  x0, cntfrq_el0
    ret

.globl _hal_read_cntvct
.p2align 2
_hal_read_cntvct:
    isb
    mrs  x0, cntvct_el0
    ret

.globl _hal_write_cntv_tval
.p2align 2
_hal_write_cntv_tval:
    msr  cntv_tval_el0, x0
    isb
    ret

.globl _hal_write_cntv_ctl
.p2align 2
_hal_write_cntv_ctl:
    msr  cntv_ctl_el0, x0
    isb
    ret

.globl _hal_read_cntv_ctl
.p2align 2
_hal_read_cntv_ctl:
    mrs  x0, cntv_ctl_el0
    ret

// ---- Interrupts & power ----
.globl _hal_irq_enable
.p2align 2
_hal_irq_enable:
    msr  daifclr, #2
    isb
    ret

.globl _hal_irq_disable
.p2align 2
_hal_irq_disable:
    msr  daifset, #2
    isb
    ret

.globl _hal_irq_save
.p2align 2
_hal_irq_save:
    mrs  x0, daif
    msr  daifset, #2
    ret

.globl _hal_irq_restore
.p2align 2
_hal_irq_restore:
    msr  daif, x0
    ret

.globl _hal_wfi
.p2align 2
_hal_wfi:
    wfi
    ret

.globl _hal_psci_version
.p2align 2
_hal_psci_version:
    movz x0, #0x0000
    movk x0, #0x8400, lsl #16
    hvc  #0
    ret

.globl _hal_poweroff
.p2align 2
_hal_poweroff:
    movz x0, #0x0008
    movk x0, #0x8400, lsl #16
    hvc  #0
    b    .

.globl _hal_reboot
.p2align 2
_hal_reboot:
    movz x0, #0x0009
    movk x0, #0x8400, lsl #16
    hvc  #0
    b    .

.globl _hal_exit_status
.p2align 2
_hal_exit_status:
    mov  x1, x0
    movz x0, #0x0001
    movk x0, #0x8600, lsl #16
    hvc  #0
    b    .

// ---- MMU & cache maintenance ----
.globl _hal_mmu_enable
.p2align 2
_hal_mmu_enable:
    // x0 = ttbr0, x1 = tcr, x2 = mair
    msr  mair_el1, x2
    msr  tcr_el1, x1
    msr  ttbr0_el1, x0
    isb
    tlbi vmalle1
    dsb  sy
    isb
    mrs  x9, sctlr_el1
    // Enable M (bit 0), C (bit 2), I (bit 12); clear A (bit 1)
    bic  x9, x9, #(1 << 1)
    orr  x9, x9, #(1 << 0)
    orr  x9, x9, #(1 << 2)
    orr  x9, x9, #(1 << 12)
    msr  sctlr_el1, x9
    isb
    ret

.globl _hal_tlbi_all
.p2align 2
_hal_tlbi_all:
    dsb  ishst
    tlbi vmalle1is
    dsb  ish
    isb
    ret

.globl _hal_flush_icache_range
.p2align 2
_hal_flush_icache_range:
    // x0 = addr, x1 = size
    add  x2, x0, x1
    and  x3, x0, #~63
1:
    cmp  x3, x2
    b.hs 2f
    dc   cvau, x3
    add  x3, x3, #64
    b    1b
2:
    dsb  ish
    and  x3, x0, #~63
3:
    cmp  x3, x2
    b.hs 4f
    ic   ivau, x3
    add  x3, x3, #64
    b    3b
4:
    dsb  ish
    isb
    ret

.globl _hal_at_s1e1r
.p2align 2
_hal_at_s1e1r:
    mrs  x9, daif
    msr  daifset, #2
    at   s1e1r, x0
    isb
    mrs  x0, par_el1
    msr  daif, x9
    ret

// ---- EL0 user mode trampoline ----
.globl _hal_enter_user
.p2align 2
_hal_enter_user:
    // x0 = kernel return ctx buffer (104 bytes), x1 = user trap frame (272 bytes)
    stp  x19, x20, [x0, #0]
    stp  x21, x22, [x0, #16]
    stp  x23, x24, [x0, #32]
    stp  x25, x26, [x0, #48]
    stp  x27, x28, [x0, #64]
    stp  x29, x30, [x0, #80]
    mov  x9, sp
    str  x9, [x0, #96]

    adrp x9, _g_user_ret_ctx@PAGE
    add  x9, x9, _g_user_ret_ctx@PAGEOFF
    str  x0, [x9]

    // Reset SP_EL1 to top of trap stack (_ktrap_stack + 32 KiB) for the user session.
    adrp x9, _ktrap_stack@PAGE
    add  x9, x9, _ktrap_stack@PAGEOFF
    add  x9, x9, #8, lsl #12
    mov  sp, x9

    mov  x17, x1
    ldr  x9,       [x17, #248]
    ldp  x10, x11, [x17, #256]
    msr  sp_el0,   x9
    msr  elr_el1,  x10
    msr  spsr_el1, x11

    ldp  x0,  x1,  [x17, #0]
    ldp  x2,  x3,  [x17, #16]
    ldp  x4,  x5,  [x17, #32]
    ldp  x6,  x7,  [x17, #48]
    ldp  x8,  x9,  [x17, #64]
    ldp  x10, x11, [x17, #80]
    ldp  x12, x13, [x17, #96]
    ldp  x14, x15, [x17, #112]
    ldr  x16,      [x17, #128]
    ldp  x18, x19, [x17, #144]
    ldp  x20, x21, [x17, #160]
    ldp  x22, x23, [x17, #176]
    ldp  x24, x25, [x17, #192]
    ldp  x26, x27, [x17, #208]
    ldp  x28, x29, [x17, #224]
    ldr  x30,      [x17, #240]
    ldr  x17,      [x17, #136]
    eret

.globl _hal_return_to_kernel
.p2align 2
_hal_return_to_kernel:
    adrp x9, _g_user_ret_ctx@PAGE
    add  x9, x9, _g_user_ret_ctx@PAGEOFF
    ldr  x0, [x9]

    ldp  x19, x20, [x0, #0]
    ldp  x21, x22, [x0, #16]
    ldp  x23, x24, [x0, #32]
    ldp  x25, x26, [x0, #48]
    ldp  x27, x28, [x0, #64]
    ldp  x29, x30, [x0, #80]
    ldr  x9, [x0, #96]
    mov  sp, x9
    mov  x0, #0
    ret

// ---- Boot metadata ----
.globl _hal_boot_magic
.p2align 2
_hal_boot_magic:
    adrp x9, _g_boot_magic@PAGE
    add  x9, x9, _g_boot_magic@PAGEOFF
    ldr  x0, [x9]
    ret

.globl _hal_ram_size
.p2align 2
_hal_ram_size:
    adrp x9, _g_ram_size@PAGE
    add  x9, x9, _g_ram_size@PAGEOFF
    ldr  x0, [x9]
    ret
