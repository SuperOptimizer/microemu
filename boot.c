/* What a loader does for micros, done here: the kernel's ELF into guest memory, page tables, ACPI tables that describe
   the machine we emulate, and the BootInfo of bootinfo.h. No firmware runs in the guest: its first instruction is the
   kernel's. */
#include <string.h>
#include "emu.h"

typedef struct {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Ehdr;
typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} Phdr;

#define PTE_P    0x1ull
#define PTE_W    0x2ull
#define PTE_PS   0x80ull
#define PTE_G    0x100ull
#define PTE_NX   (1ull << 63)
#define PTE_ADDR 0x000ffffffffff000ull

/* What we build goes into guest memory from 1 MiB up, one piece after another; the memory map says where it ends. */
static uint64_t bump = MiB;
static uint64_t alloc(uint64_t n) /* page-aligned and zero, as fresh memory is */
{
    uint64_t a = bump;
    if (n > ram_low || a > ram_low - UP(n, PAGE)) die("the guest's memory is too small for what it has to hold");
    bump += UP(n, PAGE);
    return a;
}
static void map(uint64_t pml4, uint64_t va, uint64_t pa, uint64_t len, uint64_t flags, int level) /* level 0: 4 KiB, 1: 2 MiB, 2: 1 GiB pages */
{
    for (uint64_t off = 0; off < len; off += PAGE << 9 * level) {
        uint64_t *t = gpa(pml4, PAGE);
        for (int l = 3; l > level; l--) {
            uint64_t *e = &t[(va + off) >> (12 + 9 * l) & 511];
            if (!(*e & PTE_P)) *e = alloc(PAGE) | PTE_P | PTE_W;
            t = gpa(*e & PTE_ADDR, PAGE);
        }
        t[(va + off) >> (12 + 9 * level) & 511] = (pa + off) | flags | (level ? PTE_PS : 0);
    }
}

static uint8_t sum(const uint8_t *p, size_t n)
{
    uint8_t s = 0;
    while (n--) s += *p++;
    return (uint8_t)-s;
}
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
/* An ACPI table's 36-byte header around `len` bytes in all, already in place at t; the checksum last. */
static void sdt(uint8_t *t, const char *sig, uint8_t rev, uint32_t len)
{
    memcpy(t, sig, 4);
    put32(t + 4, len);
    t[8] = rev;
    memcpy(t + 10, "MICROS", 6);
    memcpy(t + 16, "MICROEMU", 8);
    put32(t + 24, 1);
    memcpy(t + 28, "MEMU", 4);
    put32(t + 32, 1);
    t[9] = sum(t, len);
}
/* The tables a kernel finds its processors and interrupt controllers in. Returns the root pointer's address. */
static uint64_t acpi(void)
{
    uint64_t base = alloc(PAGE);
    uint8_t *p = gpa(base, PAGE), *rsdp = p, *xsdt = p + 64, *madt = p + 128, *e = madt + 44; /* 255 processors still fit the page */
    put32(madt + 36, (uint32_t)LAPIC_BASE);
    put32(madt + 40, 1); /* there is a pair of 8259s too */
    for (int i = 0; i < opts.ncpu; i++, e += 8) /* a processor: its number, its APIC id, enabled */
        e[0] = 0, e[1] = 8, e[2] = (uint8_t)i, e[3] = (uint8_t)i, put32(e + 4, 1);
    e[0] = 1, e[1] = 12, e[2] = 0, put32(e + 4, (uint32_t)IOAPIC_BASE), put32(e + 8, 0); /* the I/O APIC, interrupts 0 to 23 */
    e += 12;
    e[0] = 2, e[1] = 10, e[2] = 0, e[3] = 0, put32(e + 4, 2), put16(e + 8, 0); /* the timer's interrupt 0 is on input 2 */
    e += 10;
    e[0] = 4, e[1] = 6, e[2] = 0xff, put16(e + 3, 0), e[5] = 1; /* NMI on every processor's LINT1 */
    e += 6;
    sdt(madt, "APIC", 3, (uint32_t)(e - madt));
    uint8_t *mcfg = p + UP((uint64_t)(e - p), 16); /* where PCI configuration space is: segment 0, bus 0 */
    put64(mcfg + 44, ECAM_BASE);
    sdt(mcfg, "MCFG", 1, 44 + 16);
    put64(xsdt + 36, base + (uint64_t)(madt - p));
    put64(xsdt + 44, base + (uint64_t)(mcfg - p));
    sdt(xsdt, "XSDT", 1, 36 + 16);
    memcpy(rsdp, "RSD PTR ", 8);
    memcpy(rsdp + 9, "MICROS", 6);
    rsdp[15] = 2;
    put32(rsdp + 20, 36);
    put64(rsdp + 24, base + (uint64_t)(xsdt - p));
    rsdp[8] = sum(rsdp, 20);
    rsdp[32] = sum(rsdp, 36);
    return base;
}

Entry boot_micros(bool gbpages)
{
    uint64_t size, initrd_size = 0;
    uint8_t *elf = slurp(opts.kernel, &size), *initrd = opts.initrd ? slurp(opts.initrd, &initrd_size) : nullptr;
    const Ehdr *eh = (const Ehdr *)elf;
    if (size < sizeof *eh || memcmp(eh->ident, "\177ELF\2\1", 6) || eh->machine != 62 || eh->phentsize != sizeof(Phdr) ||
        eh->phoff > size || eh->phnum > (size - eh->phoff) / sizeof(Phdr))
        die("%s is not an x86-64 ELF", opts.kernel);
    const Phdr *ph = (const Phdr *)(elf + eh->phoff);
    uint64_t lo = ~0ull, hi = 0;
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type != 1) continue;
        if (ph[i].offset > size || ph[i].filesz > size - ph[i].offset || ph[i].filesz > ph[i].memsz) die("%s: a segment outside the file", opts.kernel);
        lo = MIN(lo, DOWN(ph[i].vaddr, PAGE)), hi = MAX(hi, UP(ph[i].vaddr + ph[i].memsz, PAGE));
    }
    if (lo != KERNEL_BASE || hi <= lo) die("%s is not a micros kernel: it is not linked at %llx", opts.kernel, (unsigned long long)KERNEL_BASE);

    uint64_t ksize = hi - lo, kphys = alloc(ksize); /* the first thing at 1 MiB */
    for (int i = 0; i < eh->phnum; i++)
        if (ph[i].type == 1) memcpy(gpa(kphys + ph[i].vaddr - lo, ph[i].filesz), elf + ph[i].offset, ph[i].filesz);

    /* the direct map: all of memory, and the first 4 GiB whatever is there */
    uint64_t top = UP(ram_high ? HIGH_BASE + ram_high : HIGH_BASE, GiB), pml4 = alloc(PAGE);
    if (top > KVA_BASE - DMAP_BASE) die("more memory than micros' direct map holds");
    map(pml4, DMAP_BASE, 0, top, PTE_P | PTE_W | PTE_G | PTE_NX, gbpages ? 2 : 1);
    for (int i = 0; i < eh->phnum; i++) {
        if (ph[i].type != 1) continue;
        uint64_t va = DOWN(ph[i].vaddr, PAGE);
        map(pml4, va, kphys + va - lo, UP(ph[i].vaddr + ph[i].memsz, PAGE) - va,
            PTE_P | PTE_G | (ph[i].flags & 2 ? PTE_W : 0) | (ph[i].flags & 1 ? 0 : PTE_NX), 0);
    }

    uint64_t bi_pa = alloc(PAGE), mem_pa = alloc(PAGE), cmd_pa = alloc(strlen(opts.cmdline) + 1);
    BootInfo *bi = gpa(bi_pa, PAGE);
    *bi = (BootInfo){.magic = BOOT_MAGIC, .version = BOOT_VERSION, .mem = mem_pa, .dmap_size = top, .kernel_phys = kphys,
                     .kernel_size = ksize, .cmdline = cmd_pa};
    strcpy(gpa(cmd_pa, strlen(opts.cmdline) + 1), opts.cmdline);
    bi->rsdp = acpi();
    if (initrd_size) {
        bi->initrd = alloc(initrd_size), bi->initrd_size = initrd_size;
        memcpy(gpa(bi->initrd, initrd_size), initrd, initrd_size);
    }
    /* The memory map, last: `bump` is now where what we built ends. The first megabyte is as on a PC. */
    BootMem *m = gpa(mem_pa, PAGE);
    uint32_t n = 0;
    m[n++] = (BootMem){0, 0xa0000, MEM_FREE, 0};
    m[n++] = (BootMem){0xa0000, MiB - 0xa0000, MEM_RESERVED, 0};
    m[n++] = (BootMem){kphys, ksize, MEM_KERNEL, 0};
    m[n++] = (BootMem){kphys + ksize, bump - kphys - ksize, MEM_LOADER, 0};
    if (bump < ram_low) m[n++] = (BootMem){bump, ram_low - bump, MEM_FREE, 0};
    if (ram_high) m[n++] = (BootMem){HIGH_BASE, ram_high, MEM_FREE, 0};
    bi->nmem = n;
    return (Entry){eh->entry, bi_pa, pml4};
}
