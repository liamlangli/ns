// boot.S - Bare-metal AArch64 entry point and EL1 exception vector table.
// Linked with -order_file kernel.order so _start sits at 0x40000000.

.section __TEXT,__text,regular,pure_instructions

.globl _start
.p2align 2
_start:
    msr daifset, #0xf

    // Save boot arguments passed by VMM (x0 = magic, x1 = ram_size).
    adrp x9, _g_boot_magic@PAGE
    add  x9, x9, _g_boot_magic@PAGEOFF
    str  x0, [x9]

    adrp x9, _g_ram_size@PAGE
    add  x9, x9, _g_ram_size@PAGEOFF
    str  x1, [x9]

    // Enable FP/SIMD access at EL1 and EL0 (CPACR_EL1.FPEN = 0b11).
    mov  x9, #(3 << 20)
    msr  cpacr_el1, x9
    isb

    // Establish 16-byte-aligned kernel stack (_kstack + 64 KiB).
    adrp x9, _kstack@PAGE
    add  x9, x9, _kstack@PAGEOFF
    add  x9, x9, #16, lsl #12
    mov  sp, x9

    // Install EL1 exception vector table.
    adrp x9, _exception_vectors@PAGE
    add  x9, x9, _exception_vectors@PAGEOFF
    msr  vbar_el1, x9
    isb

    // Initialize freestanding Nano Script runtime and intern string table.
    bl   _krt_early_init

    // Enter Nano Script kernel main().
    bl   _main

    // Clean shutdown if main() returns.
    mov  x0, #0
    bl   _hal_poweroff
1:
    wfi
    b    1b

// Trap frame layout (272 bytes = 34 * 8, 16-byte aligned):
//   [sp +   0 .. 240] : x0 .. x30
//   [sp + 248]        : sp_el0
//   [sp + 256]        : elr_el1
//   [sp + 264]        : spsr_el1
.macro SAVE_TRAP_FRAME
    sub  sp, sp, #272
    stp  x0,  x1,  [sp, #0]
    stp  x2,  x3,  [sp, #16]
    stp  x4,  x5,  [sp, #32]
    stp  x6,  x7,  [sp, #48]
    stp  x8,  x9,  [sp, #64]
    stp  x10, x11, [sp, #80]
    stp  x12, x13, [sp, #96]
    stp  x14, x15, [sp, #112]
    stp  x16, x17, [sp, #128]
    stp  x18, x19, [sp, #144]
    stp  x20, x21, [sp, #160]
    stp  x22, x23, [sp, #176]
    stp  x24, x25, [sp, #192]
    stp  x26, x27, [sp, #208]
    stp  x28, x29, [sp, #224]
    str  x30,      [sp, #240]
    mrs  x9,  sp_el0
    mrs  x10, elr_el1
    mrs  x11, spsr_el1
    str  x9,       [sp, #248]
    stp  x10, x11, [sp, #256]
.endm

.macro RESTORE_TRAP_FRAME
    ldr  x9,       [sp, #248]
    ldp  x10, x11, [sp, #256]
    msr  sp_el0,   x9
    msr  elr_el1,  x10
    msr  spsr_el1, x11
    ldr  x30,      [sp, #240]
    ldp  x28, x29, [sp, #224]
    ldp  x26, x27, [sp, #208]
    ldp  x24, x25, [sp, #192]
    ldp  x22, x23, [sp, #176]
    ldp  x20, x21, [sp, #160]
    ldp  x18, x19, [sp, #144]
    ldp  x16, x17, [sp, #128]
    ldp  x14, x15, [sp, #112]
    ldp  x12, x13, [sp, #96]
    ldp  x10, x11, [sp, #80]
    ldp  x8,  x9,  [sp, #64]
    ldp  x6,  x7,  [sp, #48]
    ldp  x4,  x5,  [sp, #32]
    ldp  x2,  x3,  [sp, #16]
    ldp  x0,  x1,  [sp, #0]
    add  sp, sp, #272
.endm

.macro UNHANDLED_SLOT kind
    SAVE_TRAP_FRAME
    mov  x0, #\kind
    mrs  x1, esr_el1
    mrs  x2, far_el1
    mrs  x3, elr_el1
    bl   _kernel_unhandled_exception
    b    .
.endm

.globl _exception_vectors
.p2align 11
_exception_vectors:
    // Current EL with SP0
    .p2align 7
    UNHANDLED_SLOT 0
    .p2align 7
    UNHANDLED_SLOT 1
    .p2align 7
    UNHANDLED_SLOT 2
    .p2align 7
    UNHANDLED_SLOT 3

    // Current EL with SPx (EL1h)
    .p2align 7
    b _vec_sync
    .p2align 7
    b _vec_irq
    .p2align 7
    UNHANDLED_SLOT 6
    .p2align 7
    UNHANDLED_SLOT 7

    // Lower EL using AArch64 (EL0)
    .p2align 7
    b _vec_sync
    .p2align 7
    b _vec_irq
    .p2align 7
    UNHANDLED_SLOT 10
    .p2align 7
    UNHANDLED_SLOT 11

    // Lower EL using AArch32
    .p2align 7
    UNHANDLED_SLOT 12
    .p2align 7
    UNHANDLED_SLOT 13
    .p2align 7
    UNHANDLED_SLOT 14
    .p2align 7
    UNHANDLED_SLOT 15

_vec_sync:
    SAVE_TRAP_FRAME
    mrs  x0, esr_el1
    mrs  x1, far_el1
    mrs  x2, elr_el1
    mrs  x3, spsr_el1
    mov  x4, sp
    bl   _kernel_sync_handler
    RESTORE_TRAP_FRAME
    eret

_vec_irq:
    SAVE_TRAP_FRAME
    mov  x0, sp
    bl   _kernel_irq_handler
    RESTORE_TRAP_FRAME
    eret

.section __DATA,__data
.p2align 3
.globl _g_boot_magic
_g_boot_magic:
    .quad 0

.globl _g_ram_size
_g_ram_size:
    .quad 0

.globl _g_user_ret_ctx
_g_user_ret_ctx:
    .quad 0

.globl _kstack
.zerofill __DATA,__bss,_kstack,65536,4
.globl _ktrap_stack
.zerofill __DATA,__bss,_ktrap_stack,32768,4
