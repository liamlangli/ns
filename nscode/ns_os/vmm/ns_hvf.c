/*
 * ns_hvf.c - Minimal Apple Silicon Hypervisor.framework VMM for ns_os.
 *
 * Guest memory map (QEMU virt compatible):
 *   0x0800_0000 - 0x0800_FFFF : GICv2 Distributor (GICD)
 *   0x0801_0000 - 0x0801_FFFF : GICv2 CPU Interface (GICC)
 *   0x0900_0000 - 0x0900_0FFF : PL011 UART0
 *   0x0A00_0000 - 0x0A00_0FFF : NSBLK MMIO block device (256 x 512B sectors)
 *   0x4000_0000 - ...         : Guest RAM (default 64 MiB)
 */

#include <Hypervisor/Hypervisor.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define GUEST_RAM_BASE     0x40000000ULL
#define DEFAULT_RAM_MB     64ULL
#define NS_BOOT_MAGIC      0x4E534F53ULL /* "NSOS" */

#define GICD_BASE          0x08000000ULL
#define GICD_SIZE          0x00010000ULL
#define GICC_BASE          0x08010000ULL
#define GICC_SIZE          0x00010000ULL
#define UART0_BASE         0x09000000ULL
#define UART0_SIZE         0x00001000ULL
#define NSBLK_BASE         0x0A000000ULL
#define NSBLK_SIZE         0x00001000ULL

#define IRQ_VTIMER         27u
#define IRQ_UART0          33u

#define UART_RX_CAP        4096u

#define NSBLK_MAGIC        0x4E53424Bu /* "NSBK" */
#define NSBLK_SECTORS      256u
#define NSBLK_SECTOR_SIZE  512u
#define NSBLK_DATA_OFF     0x100u

#define PSCI_VERSION       0x84000000ULL
#define PSCI_SYSTEM_OFF    0x84000008ULL
#define PSCI_SYSTEM_RESET  0x84000009ULL
#define NS_EXIT_STATUS     0x86000001ULL

#define HVF_CHECK(call)                                                        \
    do {                                                                       \
        hv_return_t _r = (call);                                               \
        if (_r != HV_SUCCESS) {                                                \
            fprintf(stderr, "ns_hvf: %s failed: 0x%x\n", #call, (unsigned)_r); \
            exit(1);                                                           \
        }                                                                      \
    } while (0)

typedef struct {
    uint32_t ctlr;
    uint32_t gicc_ctlr;
    uint32_t gicc_pmr;
    uint64_t enabled;
    uint64_t pending;
    uint64_t active;
    uint8_t priority[64];
    uint8_t targets[64];
} gic_state_t;

typedef struct {
    uint32_t ibrd;
    uint32_t fbrd;
    uint32_t lcr_h;
    uint32_t cr;
    uint32_t imsc;
    uint8_t rx[UART_RX_CAP];
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t rx_count;
    uint8_t script[UART_RX_CAP];
    uint32_t script_pos;
    uint32_t script_len;
} uart_state_t;

typedef struct {
    uint32_t sector_idx;
    uint32_t status;
    uint8_t window[NSBLK_SECTOR_SIZE];
    uint8_t disk[NSBLK_SECTORS * NSBLK_SECTOR_SIZE];
} nsblk_state_t;

typedef struct {
    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *exit_info;
    uint8_t *ram;
    size_t ram_size;
    uint8_t *kernel_buf;
    size_t kernel_size;
    gic_state_t gic;
    uart_state_t uart;
    nsblk_state_t blk;
    bool interactive;
    bool esc_pending;
    bool last_tx_cr;
    bool vtimer_masked;
} vm_state_t;

static struct termios g_orig_termios;
static bool g_termios_saved = false;
static volatile sig_atomic_t g_sig_stop = 0;

static void restore_tty(void) {
    if (g_termios_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
        g_termios_saved = false;
    }
}

static void on_signal(int sig) {
    (void)sig;
    g_sig_stop = 1;
}

static void setup_raw_tty(void) {
    if (!isatty(STDIN_FILENO)) return;
    if (tcgetattr(STDIN_FILENO, &g_orig_termios) != 0) return;
    g_termios_saved = true;
    atexit(restore_tty);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    struct termios raw = g_orig_termios;
    raw.c_iflag &= (tcflag_t)~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    raw.c_oflag &= (tcflag_t)~(OPOST);
    raw.c_lflag &= (tcflag_t)~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    raw.c_cflag &= (tcflag_t)~(CSIZE | PARENB);
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);
}

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void uart_rx_push(uart_state_t *u, uint8_t ch) {
    if (u->rx_count >= UART_RX_CAP) return;
    u->rx[u->rx_tail] = ch;
    u->rx_tail = (u->rx_tail + 1u) % UART_RX_CAP;
    u->rx_count++;
}

static uint8_t uart_rx_pop(uart_state_t *u) {
    if (u->rx_count == 0u) return 0u;
    uint8_t ch = u->rx[u->rx_head];
    u->rx_head = (u->rx_head + 1u) % UART_RX_CAP;
    u->rx_count--;
    return ch;
}

static void uart_enqueue_script(uart_state_t *u, const char *s) {
    u->script_pos = 0u;
    u->script_len = 0u;
    for (size_t i = 0; s[i] != '\0' && u->script_len < UART_RX_CAP; i++) {
        uint8_t ch;
        if (s[i] == '\\' && s[i + 1] == 'n') {
            ch = '\n';
            i++;
        } else if (s[i] == '\\' && s[i + 1] == 'r') {
            ch = '\r';
            i++;
        } else if (s[i] == '\\' && s[i + 1] == '\\') {
            ch = '\\';
            i++;
        } else {
            ch = (uint8_t)s[i];
        }
        u->script[u->script_len++] = ch;
    }
}

/* Feed one line at a time so reboot does not lose queued post-reboot commands. */
static void uart_pump_script_line(uart_state_t *u) {
    if (u->rx_count > 0u || u->script_pos >= u->script_len) return;
    while (u->script_pos < u->script_len && u->rx_count < UART_RX_CAP) {
        uint8_t ch = u->script[u->script_pos++];
        uart_rx_push(u, ch);
        if (ch == '\n' || ch == '\r') break;
    }
}

static bool poll_stdin_interactive(vm_state_t *vm) {
    if (!vm->interactive) return false;
    uint8_t buf[64];
    struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0};
    if (poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) return false;
    ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
    if (n <= 0) return false;
    for (ssize_t i = 0; i < n; i++) {
        uint8_t c = buf[i];
        if (vm->esc_pending) {
            vm->esc_pending = false;
            if (c == 'x' || c == 'X') return true;
            if (c == 'a' || c == 'A') {
                uart_rx_push(&vm->uart, 0x01u);
                continue;
            }
            uart_rx_push(&vm->uart, 0x01u);
        } else if (c == 0x01u) {
            vm->esc_pending = true;
            continue;
        }
        uart_rx_push(&vm->uart, c);
    }
    return false;
}

static void gic_set_pending(gic_state_t *g, uint32_t irq, bool state) {
    if (irq >= 64u) return;
    uint64_t bit = 1ULL << irq;
    if (state) g->pending |= bit;
    else g->pending &= ~bit;
}

static bool gic_has_irq(const gic_state_t *g) {
    if (!(g->ctlr & 1u) || !(g->gicc_ctlr & 1u) || g->gicc_pmr == 0u) return false;
    uint64_t ready = g->enabled & g->pending & ~g->active;
    return ready != 0ULL;
}

static uint32_t gic_ack(gic_state_t *g) {
    if (!(g->ctlr & 1u) || !(g->gicc_ctlr & 1u) || g->gicc_pmr == 0u) return 1023u;
    uint64_t ready = g->enabled & g->pending & ~g->active;
    if (ready == 0ULL) return 1023u;
    uint32_t irq = (uint32_t)__builtin_ctzll(ready);
    g->active |= (1ULL << irq);
    return irq;
}

static void gic_eoi(vm_state_t *vm, uint32_t irq) {
    if (irq >= 64u) return;
    uint64_t bit = 1ULL << irq;
    vm->gic.active &= ~bit;
    vm->gic.pending &= ~bit;
    if (irq == IRQ_VTIMER) {
        vm->vtimer_masked = false;
        hv_vcpu_set_vtimer_mask(vm->vcpu, false);
    }
}

static void uart_update_irq(vm_state_t *vm) {
    bool rx_irq = (vm->uart.rx_count > 0u) && ((vm->uart.imsc & (1u << 4)) != 0u);
    gic_set_pending(&vm->gic, IRQ_UART0, rx_irq);
}

static uint64_t gicd_read(vm_state_t *vm, uint64_t off, uint32_t size) {
    gic_state_t *g = &vm->gic;
    if (off == 0x000u) return g->ctlr;
    if (off == 0x004u) return 0x00000001u; /* ITLinesNumber = 1 => 64 IRQs */
    if (off == 0x100u) return (uint32_t)(g->enabled & 0xFFFFFFFFULL);
    if (off == 0x104u) return (uint32_t)(g->enabled >> 32);
    if (off == 0x180u) return (uint32_t)(g->enabled & 0xFFFFFFFFULL);
    if (off == 0x184u) return (uint32_t)(g->enabled >> 32);
    if (off == 0x200u) return (uint32_t)(g->pending & 0xFFFFFFFFULL);
    if (off == 0x204u) return (uint32_t)(g->pending >> 32);
    if (off == 0x280u) return (uint32_t)(g->pending & 0xFFFFFFFFULL);
    if (off == 0x284u) return (uint32_t)(g->pending >> 32);
    if (off >= 0x400u && off < 0x440u) {
        uint64_t val = 0;
        for (uint32_t i = 0; i < size && (off - 0x400u + i) < 64u; i++) {
            val |= (uint64_t)g->priority[off - 0x400u + i] << (i * 8u);
        }
        return val;
    }
    if (off >= 0x800u && off < 0x840u) {
        uint64_t val = 0;
        for (uint32_t i = 0; i < size && (off - 0x800u + i) < 64u; i++) {
            val |= (uint64_t)g->targets[off - 0x800u + i] << (i * 8u);
        }
        return val;
    }
    return 0;
}

static void gicd_write(vm_state_t *vm, uint64_t off, uint64_t val, uint32_t size) {
    gic_state_t *g = &vm->gic;
    if (off == 0x000u) { g->ctlr = (uint32_t)val & 1u; return; }
    if (off == 0x100u) { g->enabled |= (uint64_t)(uint32_t)val; return; }
    if (off == 0x104u) { g->enabled |= (uint64_t)(uint32_t)val << 32; return; }
    if (off == 0x180u) { g->enabled &= ~(uint64_t)(uint32_t)val; return; }
    if (off == 0x184u) { g->enabled &= ~((uint64_t)(uint32_t)val << 32); return; }
    if (off == 0x200u) { g->pending |= (uint64_t)(uint32_t)val; return; }
    if (off == 0x204u) { g->pending |= (uint64_t)(uint32_t)val << 32; return; }
    if (off == 0x280u) { g->pending &= ~(uint64_t)(uint32_t)val; return; }
    if (off == 0x284u) { g->pending &= ~((uint64_t)(uint32_t)val << 32); return; }
    if (off >= 0x400u && off < 0x440u) {
        for (uint32_t i = 0; i < size && (off - 0x400u + i) < 64u; i++) {
            g->priority[off - 0x400u + i] = (uint8_t)(val >> (i * 8u));
        }
        return;
    }
    if (off >= 0x800u && off < 0x840u) {
        for (uint32_t i = 0; i < size && (off - 0x800u + i) < 64u; i++) {
            g->targets[off - 0x800u + i] = (uint8_t)(val >> (i * 8u));
        }
        return;
    }
}

static uint64_t gicc_read(vm_state_t *vm, uint64_t off) {
    if (off == 0x000u) return vm->gic.gicc_ctlr;
    if (off == 0x004u) return vm->gic.gicc_pmr;
    if (off == 0x00Cu) return gic_ack(&vm->gic);
    return 0;
}

static void gicc_write(vm_state_t *vm, uint64_t off, uint64_t val) {
    if (off == 0x000u) { vm->gic.gicc_ctlr = (uint32_t)val & 1u; return; }
    if (off == 0x004u) { vm->gic.gicc_pmr = (uint32_t)val & 0xFFu; return; }
    if (off == 0x010u) { gic_eoi(vm, (uint32_t)val & 0x3FFu); return; }
}

static uint64_t uart_read(vm_state_t *vm, uint64_t off) {
    uart_state_t *u = &vm->uart;
    switch (off) {
    case 0x00u: {
        uint8_t ch = uart_rx_pop(u);
        uart_update_irq(vm);
        return ch;
    }
    case 0x18u: /* FR: TXFE (bit 7), RXFE (bit 4) */
        return (1u << 7) | (u->rx_count == 0u ? (1u << 4) : 0u);
    case 0x24u: return u->ibrd;
    case 0x28u: return u->fbrd;
    case 0x2Cu: return u->lcr_h;
    case 0x30u: return u->cr;
    case 0x38u: return u->imsc;
    case 0x3Cu: return u->rx_count > 0u ? (1u << 4) : 0u;
    case 0x40u: return (u->rx_count > 0u ? (1u << 4) : 0u) & u->imsc;
    default: return 0;
    }
}

static void uart_write(vm_state_t *vm, uint64_t off, uint64_t val) {
    uart_state_t *u = &vm->uart;
    switch (off) {
    case 0x00u: {
        uint8_t ch = (uint8_t)(val & 0xFFu);
        if (vm->interactive && ch == '\n' && !vm->last_tx_cr) {
            putchar('\r');
        }
        putchar((int)ch);
        fflush(stdout);
        vm->last_tx_cr = (ch == '\r');
        break;
    }
    case 0x24u: u->ibrd = (uint32_t)val; break;
    case 0x28u: u->fbrd = (uint32_t)val; break;
    case 0x2Cu: u->lcr_h = (uint32_t)val; break;
    case 0x30u: u->cr = (uint32_t)val; break;
    case 0x38u:
        u->imsc = (uint32_t)val;
        uart_update_irq(vm);
        break;
    case 0x44u:
        uart_update_irq(vm);
        break;
    default:
        break;
    }
}

static uint64_t nsblk_read(vm_state_t *vm, uint64_t off, uint32_t size) {
    nsblk_state_t *b = &vm->blk;
    if (off == 0x00u) return NSBLK_MAGIC;
    if (off == 0x04u) return NSBLK_SECTORS;
    if (off == 0x08u) return b->sector_idx;
    if (off == 0x0Cu) return b->status;
    if (off >= NSBLK_DATA_OFF && off + size <= NSBLK_DATA_OFF + NSBLK_SECTOR_SIZE) {
        uint64_t val = 0;
        memcpy(&val, b->window + (off - NSBLK_DATA_OFF), size);
        return val;
    }
    return 0;
}

static void nsblk_write(vm_state_t *vm, uint64_t off, uint64_t val, uint32_t size) {
    nsblk_state_t *b = &vm->blk;
    if (off == 0x08u) {
        b->sector_idx = (uint32_t)val;
        b->status = (b->sector_idx < NSBLK_SECTORS) ? 0u : 1u;
        return;
    }
    if (off == 0x10u) {
        if (b->sector_idx >= NSBLK_SECTORS) {
            b->status = 1u;
            return;
        }
        size_t base = (size_t)b->sector_idx * NSBLK_SECTOR_SIZE;
        if (val == 1u) {
            memcpy(b->window, b->disk + base, NSBLK_SECTOR_SIZE);
            b->status = 0u;
        } else if (val == 2u) {
            memcpy(b->disk + base, b->window, NSBLK_SECTOR_SIZE);
            b->status = 0u;
        } else {
            b->status = 1u;
        }
        return;
    }
    if (off >= NSBLK_DATA_OFF && off + size <= NSBLK_DATA_OFF + NSBLK_SECTOR_SIZE) {
        memcpy(b->window + (off - NSBLK_DATA_OFF), &val, size);
    }
}

static uint64_t get_reg_or_zero(hv_vcpu_t vcpu, uint32_t reg) {
    if (reg == 31u) return 0ULL;
    uint64_t val = 0;
    HVF_CHECK(hv_vcpu_get_reg(vcpu, (hv_reg_t)(HV_REG_X0 + reg), &val));
    return val;
}

static void set_reg_or_drop(hv_vcpu_t vcpu, uint32_t reg, uint64_t val) {
    if (reg == 31u) return;
    HVF_CHECK(hv_vcpu_set_reg(vcpu, (hv_reg_t)(HV_REG_X0 + reg), val));
}

static void reset_guest(vm_state_t *vm, bool clear_uart_rx) {
    memset(vm->ram, 0, vm->ram_size);
    memcpy(vm->ram, vm->kernel_buf, vm->kernel_size);
    memset(&vm->gic, 0, sizeof(vm->gic));
    memset(vm->gic.targets, 1, sizeof(vm->gic.targets));
    vm->uart.ibrd = 0;
    vm->uart.fbrd = 0;
    vm->uart.lcr_h = 0;
    vm->uart.cr = 0;
    vm->uart.imsc = 0;
    if (clear_uart_rx) {
        vm->uart.rx_head = 0;
        vm->uart.rx_tail = 0;
        vm->uart.rx_count = 0;
    }
    vm->last_tx_cr = false;
    vm->vtimer_masked = false;

    for (uint32_t i = 0; i <= 30u; i++) {
        HVF_CHECK(hv_vcpu_set_reg(vm->vcpu, (hv_reg_t)(HV_REG_X0 + i), 0));
    }
    HVF_CHECK(hv_vcpu_set_reg(vm->vcpu, HV_REG_X0, NS_BOOT_MAGIC));
    HVF_CHECK(hv_vcpu_set_reg(vm->vcpu, HV_REG_X1, (uint64_t)vm->ram_size));
    HVF_CHECK(hv_vcpu_set_reg(vm->vcpu, HV_REG_PC, GUEST_RAM_BASE));
    HVF_CHECK(hv_vcpu_set_reg(vm->vcpu, HV_REG_CPSR, 0x3C5ULL)); /* EL1h, DAIF masked */

    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_SCTLR_EL1, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_TTBR0_EL1, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_TTBR1_EL1, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_TCR_EL1, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_MAIR_EL1, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_VBAR_EL1, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_SP_EL0, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_SP_EL1, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_ELR_EL1, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_SPSR_EL1, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_ESR_EL1, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_FAR_EL1, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_CNTV_CTL_EL0, 0));
    HVF_CHECK(hv_vcpu_set_sys_reg(vm->vcpu, HV_SYS_REG_CNTV_CVAL_EL0, 0));
    HVF_CHECK(hv_vcpu_set_vtimer_mask(vm->vcpu, false));
}

static void dump_vcpu_state(const vm_state_t *vm, const char *why) {
    uint64_t pc = 0, cpsr = 0;
    hv_vcpu_get_reg(vm->vcpu, HV_REG_PC, &pc);
    hv_vcpu_get_reg(vm->vcpu, HV_REG_CPSR, &cpsr);
    fprintf(stderr, "\nns_hvf: %s\n", why);
    fprintf(stderr, "  PC=0x%016llx CPSR=0x%08llx\n",
            (unsigned long long)pc, (unsigned long long)cpsr);
    fprintf(stderr, "  ESR=0x%016llx FAR=0x%016llx IPA=0x%016llx\n",
            (unsigned long long)vm->exit_info->exception.syndrome,
            (unsigned long long)vm->exit_info->exception.virtual_address,
            (unsigned long long)vm->exit_info->exception.physical_address);
    for (uint32_t i = 0; i < 8u; i++) {
        uint64_t v = 0;
        hv_vcpu_get_reg(vm->vcpu, (hv_reg_t)(HV_REG_X0 + i), &v);
        fprintf(stderr, "  X%u=0x%016llx%s", i, (unsigned long long)v, (i % 2u == 1u) ? "\n" : "  ");
    }
}

static bool handle_mmio(vm_state_t *vm, uint64_t esr, uint64_t ipa) {
    uint32_t isv = (uint32_t)((esr >> 24) & 1u);
    if (!isv) {
        dump_vcpu_state(vm, "MMIO abort without valid syndrome (ISV=0)");
        return false;
    }
    uint32_t sas = (uint32_t)((esr >> 22) & 3u);
    uint32_t size = 1u << sas;
    uint32_t sse = (uint32_t)((esr >> 21) & 1u);
    uint32_t srt = (uint32_t)((esr >> 16) & 0x1Fu);
    uint32_t wnr = (uint32_t)((esr >> 6) & 1u);

    if (wnr) {
        uint64_t val = get_reg_or_zero(vm->vcpu, srt);
        if (ipa >= GICD_BASE && ipa < GICD_BASE + GICD_SIZE) {
            gicd_write(vm, ipa - GICD_BASE, val, size);
        } else if (ipa >= GICC_BASE && ipa < GICC_BASE + GICC_SIZE) {
            gicc_write(vm, ipa - GICC_BASE, val);
        } else if (ipa >= UART0_BASE && ipa < UART0_BASE + UART0_SIZE) {
            uart_write(vm, ipa - UART0_BASE, val);
        } else if (ipa >= NSBLK_BASE && ipa < NSBLK_BASE + NSBLK_SIZE) {
            nsblk_write(vm, ipa - NSBLK_BASE, val, size);
        } else {
            dump_vcpu_state(vm, "unhandled MMIO write");
            return false;
        }
    } else {
        uint64_t val = 0;
        if (ipa >= GICD_BASE && ipa < GICD_BASE + GICD_SIZE) {
            val = gicd_read(vm, ipa - GICD_BASE, size);
        } else if (ipa >= GICC_BASE && ipa < GICC_BASE + GICC_SIZE) {
            val = gicc_read(vm, ipa - GICC_BASE);
        } else if (ipa >= UART0_BASE && ipa < UART0_BASE + UART0_SIZE) {
            val = uart_read(vm, ipa - UART0_BASE);
        } else if (ipa >= NSBLK_BASE && ipa < NSBLK_BASE + NSBLK_SIZE) {
            val = nsblk_read(vm, ipa - NSBLK_BASE, size);
        } else {
            dump_vcpu_state(vm, "unhandled MMIO read");
            return false;
        }
        if (size < 8u) {
            uint64_t mask = (1ULL << (size * 8u)) - 1ULL;
            val &= mask;
            if (sse) {
                uint64_t sign = 1ULL << (size * 8u - 1u);
                if (val & sign) val |= ~mask;
            }
        }
        set_reg_or_drop(vm->vcpu, srt, val);
    }

    uint64_t pc = 0;
    HVF_CHECK(hv_vcpu_get_reg(vm->vcpu, HV_REG_PC, &pc));
    HVF_CHECK(hv_vcpu_set_reg(vm->vcpu, HV_REG_PC, pc + 4ULL));
    return true;
}

static uint8_t *load_kernel(const char *path, size_t *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "ns_hvf: cannot open kernel '%s': %s\n", path, strerror(errno));
        exit(1);
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fprintf(stderr, "ns_hvf: seek failed on '%s'\n", path);
        fclose(f);
        exit(1);
    }
    long len = ftell(f);
    if (len <= 0) {
        fprintf(stderr, "ns_hvf: empty or invalid kernel '%s'\n", path);
        fclose(f);
        exit(1);
    }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)len);
    if (!buf) {
        fprintf(stderr, "ns_hvf: out of memory reading kernel\n");
        fclose(f);
        exit(1);
    }
    if (fread(buf, 1, (size_t)len, f) != (size_t)len) {
        fprintf(stderr, "ns_hvf: short read on '%s'\n", path);
        free(buf);
        fclose(f);
        exit(1);
    }
    fclose(f);
    *out_size = (size_t)len;
    return buf;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: ns_hvf <kernel.bin> [--cmd <script>] [--timeout <ms>] [--mem <mb>]\n");
        return 2;
    }

    const char *kernel_path = argv[1];
    const char *cmd_script = NULL;
    uint64_t timeout_ms = 0;
    uint64_t ram_mb = DEFAULT_RAM_MB;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--cmd") == 0 && i + 1 < argc) {
            cmd_script = argv[++i];
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            long long t = atoll(argv[++i]);
            if (t > 0) timeout_ms = (uint64_t)t;
        } else if (strcmp(argv[i], "--mem") == 0 && i + 1 < argc) {
            long long m = atoll(argv[++i]);
            if (m >= 16) ram_mb = (uint64_t)m;
        } else {
            fprintf(stderr, "ns_hvf: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    vm_state_t vm;
    memset(&vm, 0, sizeof(vm));
    vm.ram_size = (size_t)(ram_mb * 1024ULL * 1024ULL);
    vm.kernel_buf = load_kernel(kernel_path, &vm.kernel_size);
    if (vm.kernel_size > vm.ram_size) {
        fprintf(stderr, "ns_hvf: kernel (%zu bytes) exceeds RAM (%zu bytes)\n",
                vm.kernel_size, vm.ram_size);
        return 1;
    }

    if (posix_memalign((void **)&vm.ram, 0x4000u, vm.ram_size) != 0) {
        fprintf(stderr, "ns_hvf: posix_memalign failed\n");
        return 1;
    }

    if (cmd_script) {
        uart_enqueue_script(&vm.uart, cmd_script);
    } else if (isatty(STDIN_FILENO)) {
        vm.interactive = true;
        setup_raw_tty();
    }

    hv_return_t rc = hv_vm_create(NULL);
    if (rc != HV_SUCCESS) {
        fprintf(stderr, "ns_hvf: hv_vm_create failed: 0x%x (is com.apple.security.hypervisor signed?)\n",
                (unsigned)rc);
        return 1;
    }

    HVF_CHECK(hv_vm_map(vm.ram, GUEST_RAM_BASE, vm.ram_size,
                        HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
    HVF_CHECK(hv_vcpu_create(&vm.vcpu, &vm.exit_info, NULL));
    reset_guest(&vm, false);

    uint64_t start_ms = mono_ms();
    int exit_code = 0;
    bool running = true;

    while (running && !g_sig_stop) {
        if (timeout_ms > 0 && (mono_ms() - start_ms) >= timeout_ms) {
            fprintf(stderr, "\nns_hvf: timeout after %llu ms\n", (unsigned long long)timeout_ms);
            exit_code = 124;
            break;
        }
        if (poll_stdin_interactive(&vm)) {
            break;
        }
        uart_update_irq(&vm);
        HVF_CHECK(hv_vcpu_set_pending_interrupt(vm.vcpu, HV_INTERRUPT_TYPE_IRQ,
                                                gic_has_irq(&vm.gic)));

        HVF_CHECK(hv_vcpu_run(vm.vcpu));

        switch (vm.exit_info->reason) {
        case HV_EXIT_REASON_CANCELED:
            break;
        case HV_EXIT_REASON_VTIMER_ACTIVATED:
            vm.vtimer_masked = true;
            gic_set_pending(&vm.gic, IRQ_VTIMER, true);
            break;
        case HV_EXIT_REASON_EXCEPTION: {
            uint64_t esr = vm.exit_info->exception.syndrome;
            uint32_t ec = (uint32_t)((esr >> 26) & 0x3Fu);
            if (ec == 0x24u) {
                if (!handle_mmio(&vm, esr, vm.exit_info->exception.physical_address)) {
                    exit_code = 1;
                    running = false;
                }
            } else if (ec == 0x16u) {
                /* HVC: ELR_EL2 already points past the HVC instruction. */
                uint64_t x0 = get_reg_or_zero(vm.vcpu, 0u);
                if (x0 == PSCI_VERSION) {
                    set_reg_or_drop(vm.vcpu, 0u, 0x00010000ULL);
                } else if (x0 == PSCI_SYSTEM_OFF) {
                    exit_code = 0;
                    running = false;
                } else if (x0 == PSCI_SYSTEM_RESET) {
                    reset_guest(&vm, false);
                } else if (x0 == NS_EXIT_STATUS) {
                    exit_code = (int)(get_reg_or_zero(vm.vcpu, 1u) & 0xFFu);
                    running = false;
                } else {
                    set_reg_or_drop(vm.vcpu, 0u, (uint64_t)-1LL);
                }
            } else if (ec == 0x01u) {
                /* WFI / WFE */
                uint64_t pc = 0;
                HVF_CHECK(hv_vcpu_get_reg(vm.vcpu, HV_REG_PC, &pc));
                HVF_CHECK(hv_vcpu_set_reg(vm.vcpu, HV_REG_PC, pc + 4ULL));
                uart_pump_script_line(&vm.uart);
                uart_update_irq(&vm);
                if (!gic_has_irq(&vm.gic)) {
                    if (vm.interactive) {
                        struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0};
                        poll(&pfd, 1, 5);
                    } else {
                        usleep(1000);
                    }
                }
            } else {
                dump_vcpu_state(&vm, "unexpected guest exception");
                exit_code = 1;
                running = false;
            }
            break;
        }
        default:
            dump_vcpu_state(&vm, "unknown VM exit reason");
            exit_code = 1;
            running = false;
            break;
        }
    }

    hv_vcpu_destroy(vm.vcpu);
    hv_vm_unmap(GUEST_RAM_BASE, vm.ram_size);
    hv_vm_destroy();
    free(vm.ram);
    free(vm.kernel_buf);
    restore_tty();
    return exit_code;
}
