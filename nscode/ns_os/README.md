# ns_os

A bare-metal **AArch64 (ARMv8-A)** operating system written in **Nano Script**
and compiled with `ns`'s native AArch64 backend (`ns --macho-o --strtab`),
executed directly on Apple Silicon hardware virtualization via a minimal macOS
**Hypervisor.framework (HVF)** VMM with a **QEMU `virt`-compatible** memory map.

## Layout

```
nscode/ns_os/
  ns.mod                  v2 cli manifest (build/run/test driver)
  ns_os                   interactive shell launcher (attaches raw TTY to HVF)
  vmm/
    ns_hvf.c              macOS Hypervisor.framework VMM (GICv2, PL011, NSBLK, PSCI)
    hvf.entitlements      com.apple.security.hypervisor entitlement
  kernel/
    arch/
      boot.S              _start (0x40000000), CPACR_EL1, VBAR_EL1, EL1/EL0 vectors
      hal.S               MMIO, sysregs, MMU/TLBI/I-cache, PSCI, EL0 trampoline
      kernel.order        pins _start at offset 0 of __TEXT,__text
    rt/
      ns_krt.c            freestanding zero-libc Nano Script runtime (8 MiB heap)
      macho_to_bin.c      flattens -preload Mach-O kernel to flat kernel.bin
    hal.ns                board memory map constants and HAL ref fn declarations
    fmt.ns                hex/string parsing and formatting helpers
    uart.ns               PL011 UART0 driver with IRQ-driven RX ring buffer
    gic.ns                GICv2 Distributor and CPU Interface driver
    timer.ns              ARM Generic Virtual Timer driver (100 Hz tick)
    mm.ns                 physical 4 KiB page frame allocator (bitmap)
    mmu.ns                4 KiB Stage-1 MMU (T0SZ=25, L1->L2->L3, AT S1E1R)
    blk.ns                NSBLK MMIO block device driver (256 x 512B sectors)
    fs.ns                 in-memory RamFS seeded with /etc/* and /README.txt
    user_progs.ns         in-kernel AArch64 EL0 encoder (hello, fib, workers, fault)
    task.ns               EL0 task table, trap-frame switch, round-robin scheduler
    syscall.ns            SVC #0 syscalls, EL0 fault isolation, GIC IRQ dispatch
    shell.ns              interactive serial shell
    main.ns               kernel entry point
  src/
    build.ns              builds kernel.bin + macho_to_bin + signed ns_hvf
    main.ns               CLI driver (--build, --demo, --cmd, --timeout)
  test/
    os_test.ns            6 end-to-end bare-metal HVF tests
```

## Guest Memory Map (QEMU `virt` compatible)

| Address range               | Size    | Description                                |
|-----------------------------|---------|--------------------------------------------|
| `0x0000_0000 - 0x001F_FFFF` | 2 MiB   | Unmapped (catches EL0 null/`0x1000` faults)|
| `0x0040_0000 - 0x005F_FFFF` | 2 MiB   | User EL0 virtual window (L3 4 KiB pages)   |
| `0x0800_0000 - 0x0800_FFFF` | 64 KiB  | GICv2 Distributor (`GICD`)                 |
| `0x0801_0000 - 0x0801_FFFF` | 64 KiB  | GICv2 CPU Interface (`GICC`)               |
| `0x0900_0000 - 0x0900_0FFF` | 4 KiB   | PL011 UART0 (INTID 33)                     |
| `0x0A00_0000 - 0x0A00_0FFF` | 4 KiB   | NSBLK MMIO block device (256 × 512B)       |
| `0x4000_0000 - 0x401F_FFFF` | 2 MiB   | Kernel image (`_start` at `0x4000_0000`)   |
| `0x4020_0000 - 0x409F_FFFF` | 8 MiB   | Freestanding Nano Script heap (`ns_krt.c`) |
| `0x40A0_0000 - 0x40BF_FFFF` | 2 MiB   | Stage-1 page table pool (L1/L2/L3)         |
| `0x40C0_0000 - 0x43FF_FFFF` | 52 MiB  | Physical 4 KiB page frame allocator (PMM)  |
| `0x4400_0000`               | —       | Unmapped guard VA (tested via `AT S1E1R`)  |

Interrupts: INTID `27` (ARM Generic Virtual Timer, 100 Hz) and INTID `33` (PL011 UART0 RX).

## Building, Running & Testing

Requires macOS on Apple Silicon with Xcode Command Line Tools (`clang`, `ld`, `codesign`) and `Hypervisor.framework`.

```sh
# Build and run the default boot/feature demo
bin/ns run nscode/ns_os

# Interactive serial console (press Ctrl-A then x to quit)
./nscode/ns_os/ns_os

# Build only
./nscode/ns_os/ns_os --build

# Run a scripted session
./nscode/ns_os/ns_os --cmd "uname\nrun hello\nhalt\n" --timeout 5000

# Run all 6 end-to-end bare-metal HVF tests
bin/ns test nscode/ns_os

# Lint kernel and host driver sources
bin/ns lint nscode/ns_os
bin/ns lint nscode/ns_os/kernel
```

## Shell Commands

`help`, `uname`, `arch`, `uptime`, `mem`, `mmu [va_hex]`, `ps`, `ls`,
`cat <path>`, `write <path> <text>`, `rm <path>`, `blk`,
`run <hello|fib|fault>`, `sched`, `echo <text>`, `reboot`, `halt`.

## Requirements / Notes

- `ns_hvf` is ad-hoc signed with `vmm/hvf.entitlements` (`com.apple.security.hypervisor`).
- The guest physical map matches QEMU `virt` for RAM (`0x4000_0000`), GICv2 (`0x0800_0000`/`0x0801_0000`), PL011 UART0 (`0x0900_0000`), and ARMv8 PSCI (`HVC #0`).
