/*
 * macho_to_bin.c - Flatten a -preload arm64 Mach-O kernel into a raw binary.
 *
 * Verifies:
 *   - MH_MAGIC_64, CPU_TYPE_ARM64
 *   - _start symbol (or LC_UNIXTHREAD pc) resides at 0x4000_0000
 *   - Every non-zero segment falls inside [0x4000_0000, 0x4020_0000)
 */

#include <errno.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KERNEL_BASE 0x40000000ULL
#define KERNEL_MAX  0x40200000ULL /* 2 MiB image ceiling before kernel heap */

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: macho_to_bin <input.macho> <output.bin>\n");
        return 2;
    }

    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "macho_to_bin: cannot open '%s': %s\n", argv[1], strerror(errno));
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long file_len = ftell(f);
    rewind(f);
    if (file_len < (long)sizeof(struct mach_header_64)) {
        fprintf(stderr, "macho_to_bin: input too small\n");
        fclose(f);
        return 1;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)file_len);
    if (!buf || fread(buf, 1, (size_t)file_len, f) != (size_t)file_len) {
        fprintf(stderr, "macho_to_bin: read failed\n");
        free(buf);
        fclose(f);
        return 1;
    }
    fclose(f);

    const struct mach_header_64 *hdr = (const struct mach_header_64 *)buf;
    if (hdr->magic != MH_MAGIC_64 || hdr->cputype != CPU_TYPE_ARM64) {
        fprintf(stderr, "macho_to_bin: not a 64-bit ARM64 Mach-O (magic=0x%x cpu=0x%x)\n",
                hdr->magic, hdr->cputype);
        free(buf);
        return 1;
    }

    uint64_t end_va = KERNEL_BASE;
    bool found_entry = false;
    uint64_t entry_va = 0;

    const uint8_t *cmd_ptr = buf + sizeof(struct mach_header_64);
    for (uint32_t i = 0; i < hdr->ncmds; i++) {
        const struct load_command *lc = (const struct load_command *)cmd_ptr;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)cmd_ptr;
            if (seg->filesize > 0) {
                uint64_t seg_end = seg->vmaddr + seg->filesize;
                if (seg->vmaddr < KERNEL_BASE || seg_end > KERNEL_MAX) {
                    fprintf(stderr, "macho_to_bin: segment %.16s [0x%llx..0x%llx) outside [0x%llx..0x%llx)\n",
                            seg->segname,
                            (unsigned long long)seg->vmaddr,
                            (unsigned long long)seg_end,
                            (unsigned long long)KERNEL_BASE,
                            (unsigned long long)KERNEL_MAX);
                    free(buf);
                    return 1;
                }
                if (seg_end > end_va) end_va = seg_end;
            }
        } else if (lc->cmd == LC_SYMTAB) {
            const struct symtab_command *st = (const struct symtab_command *)cmd_ptr;
            const struct nlist_64 *syms = (const struct nlist_64 *)(buf + st->symoff);
            const char *strs = (const char *)(buf + st->stroff);
            for (uint32_t s = 0; s < st->nsyms; s++) {
                const char *name = strs + syms[s].n_un.n_strx;
                if (strcmp(name, "_start") == 0) {
                    found_entry = true;
                    entry_va = syms[s].n_value;
                }
            }
        } else if (lc->cmd == LC_UNIXTHREAD) {
            const uint32_t *words = (const uint32_t *)(cmd_ptr + sizeof(struct load_command));
            if (words[0] == 6u /* ARM_THREAD_STATE64 */) {
                uint64_t pc = 0;
                memcpy(&pc, (const uint8_t *)words + 8 + 32 * 8, 8);
                if (!found_entry) {
                    found_entry = true;
                    entry_va = pc;
                }
            }
        }
        cmd_ptr += lc->cmdsize;
    }

    if (!found_entry || entry_va != KERNEL_BASE) {
        fprintf(stderr, "macho_to_bin: _start expected at 0x%llx, got found=%d addr=0x%llx\n",
                (unsigned long long)KERNEL_BASE, found_entry ? 1 : 0, (unsigned long long)entry_va);
        free(buf);
        return 1;
    }

    size_t out_size = (size_t)(end_va - KERNEL_BASE);
    uint8_t *out = (uint8_t *)calloc(1, out_size > 0 ? out_size : 1);
    if (!out) {
        fprintf(stderr, "macho_to_bin: out of memory\n");
        free(buf);
        return 1;
    }

    cmd_ptr = buf + sizeof(struct mach_header_64);
    printf("macho_to_bin: base=0x%llx entry=0x%llx size=%zu bytes\n",
           (unsigned long long)KERNEL_BASE, (unsigned long long)entry_va, out_size);
    for (uint32_t i = 0; i < hdr->ncmds; i++) {
        const struct load_command *lc = (const struct load_command *)cmd_ptr;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)cmd_ptr;
            if (seg->filesize > 0) {
                memcpy(out + (seg->vmaddr - KERNEL_BASE), buf + seg->fileoff, (size_t)seg->filesize);
                printf("  seg %.16s: vmaddr=0x%llx filesz=%llu vmsz=%llu\n",
                       seg->segname,
                       (unsigned long long)seg->vmaddr,
                       (unsigned long long)seg->filesize,
                       (unsigned long long)seg->vmsize);
            }
        }
        cmd_ptr += lc->cmdsize;
    }

    FILE *of = fopen(argv[2], "wb");
    if (!of || fwrite(out, 1, out_size, of) != out_size) {
        fprintf(stderr, "macho_to_bin: failed writing '%s'\n", argv[2]);
        if (of) fclose(of);
        free(out);
        free(buf);
        return 1;
    }
    fclose(of);
    free(out);
    free(buf);
    return 0;
}
