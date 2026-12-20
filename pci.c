/* PCI Express: segment 0, its configuration space in memory at ECAM_BASE (ACPI's MCFG says so), a megabyte a bus. A
   function is a device's, with at most one memory BAR, 64-bit, which holds its registers and after them its MSI-X
   table and pending bits (it is the first BAR, or the third behind one of I/O ports that lead nowhere, as some cards
   have it); or a bridge's, which leads to the buses numbered from its secondary to its subordinate.
   Bus numbers are given by whoever builds the machine and addresses are assigned in pci_ready(), both as firmware
   leaves them for a kernel; a guest may move a BAR. What is behind a bridge is reached whatever the bridge's own
   registers say: they are there to be read, nothing is forwarded by them. */
#include <stdlib.h>
#include <string.h>
#include "emu.h"

#define MAXVEC 128
struct PciFn {
    int bdf, bar; /* bar: where in configuration space its memory BAR is */
    uint8_t cfg[256], wmask[256]; /* configuration space, and which of its bits the guest can write */
    uint64_t reg_size, bar_size;  /* the device's registers; the whole BAR: registers, MSI-X table page, pending page */
    PciMmio mmio;
    void *dev;
    int nvec;
    uint32_t msix[MAXVEC][4]; /* address low and high, data, control (bit 0: masked) */
    bool pending[MAXVEC];
};
static PciFn *at[1 << 16]; /* by bus, device and function */
static PciFn *fns[256];    /* all there are: in the order added, then (pci_ready) by place */
static int nfn;
int pci_buses = 1;

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t get64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static PciFn *place(int bdf, uint16_t vendor, uint16_t device, uint32_t class_code)
{
    PciFn *f = calloc(1, sizeof *f);
    if (bdf < 0) {
        for (bdf = 0; bdf < BDF(1, 0, 0) && at[bdf]; bdf += 8) {}
        if (bdf == BDF(1, 0, 0)) bdf = 1 << 16; /* the first bus is full */
    }
    if (!f || nfn == countof(fns) || bdf >= BDF(pci_buses, 0, 0) || at[bdf]) die("pci: no place for %04x:%04x", vendor, device);
    uint8_t *c = f->cfg, *w = f->wmask;
    put16(c, vendor), put16(c + 2, device);
    c[9] = (uint8_t)class_code, c[0xa] = (uint8_t)(class_code >> 8), c[0xb] = (uint8_t)(class_code >> 16);
    w[4] = 0x07, w[5] = 0x04; /* command: I/O, memory, bus master; legacy interrupt off */
    f->bdf = bdf;
    return at[bdf] = fns[nfn++] = f;
}
PciFn *pci_add(int bdf, uint16_t vendor, uint16_t device, uint32_t class_code, int bar, uint64_t reg_size, int nvec, PciMmio mmio, void *dev)
{
    if (nvec > MAXVEC) die("pci: too many interrupts for one device");
    PciFn *f = place(bdf, vendor, device, class_code);
    f->bar = 0x10 + 4 * bar;
    uint8_t *c = f->cfg, *w = f->wmask;
    put16(c + 0x2c, vendor), put16(c + 0x2e, device); /* subsystem */
    f->mmio = mmio, f->dev = dev, f->nvec = nvec;
    if (reg_size) {
        f->reg_size = UP(reg_size, PAGE);
        for (f->bar_size = PAGE; f->bar_size < f->reg_size + 2 * PAGE;) f->bar_size <<= 1;
        if (bar) put32(c + 0x10, 1), put32(w + 0x10, ~0xffu); /* 256 I/O ports, at no address */
        put64(c + f->bar, 4);                  /* memory, 64-bit; where is pci_ready's to say */
        put64(w + f->bar, ~(f->bar_size - 1)); /* only the address bits above its size can be written: how a guest sizes it */
        c[6] = 0x10, c[0x34] = 0x40;         /* a capability list: MSI-X */
        c[0x40] = 0x11, put16(c + 0x42, (uint16_t)(nvec - 1)), w[0x43] = 0xc0; /* enable, mask all */
        put32(c + 0x44, (uint32_t)f->reg_size | (uint32_t)bar), put32(c + 0x48, (uint32_t)(f->reg_size + PAGE) | (uint32_t)bar); /* table and pending bits, both in that BAR */
        for (int i = 0; i < nvec; i++) f->msix[i][3] = 1;
    }
    return f;
}
void pci_bridge(int bdf, uint16_t vendor, uint16_t device, int secondary, int subordinate)
{
    pci_buses = 256; /* (before place(): a bridge may itself be on a bus past the first) */
    PciFn *f = place(bdf, vendor, device, 0x060400);
    uint8_t *c = f->cfg, *w = f->wmask;
    c[0xe] = 1; /* the header is a bridge's */
    c[0x18] = (uint8_t)(bdf >> 8), c[0x19] = (uint8_t)secondary, c[0x1a] = (uint8_t)subordinate;
    w[0x18] = w[0x19] = w[0x1a] = 0xff;
    c[4] = 0x06; /* firmware leaves it passing memory and requests both ways */
    put16(w + 0x20, 0xfff0), put16(w + 0x22, 0xfff0), put16(w + 0x24, 0xfff0), put16(w + 0x26, 0xfff0), w[0x1c] = w[0x1d] = 0xf0, w[0x3e] = 0x43;
}
static int by_place(const void *a, const void *b) { return (*(PciFn *const *)a)->bdf - (*(PciFn *const *)b)->bdf; }
void pci_ready(void)
{
    uint64_t next = MMIO_BASE;
    /* Bus by bus, so that what is behind a bridge lies together and one window covers it; and from a megabyte's start
       on any bus but the first, because a bridge's window is whole megabytes and two must not share one. */
    qsort(fns, (size_t)nfn, sizeof fns[0], by_place);
    for (int i = 0; i < nfn; i++) {
        PciFn *f = fns[i];
        if ((f->bdf & 7) && at[f->bdf & ~7]) at[f->bdf & ~7]->cfg[0xe] |= 0x80; /* a device of several functions says so in its first */
        if (!f->bar_size) continue;
        next = UP(next, MAX(f->bar_size, f->bdf >> 8 ? MiB : PAGE));
        put64(f->cfg + f->bar, next | 4);
        next += f->bar_size;
    }
    if (next > IOAPIC_BASE) die("pci: the devices' registers do not fit below the interrupt controllers");
    for (int i = 0; i < nfn; i++) {
        uint8_t *c = fns[i]->cfg;
        uint64_t lo = ~0ull, hi = 0;
        if ((c[0xe] & 0x7f) != 1) continue;
        for (int k = 0; k < nfn; k++) {
            PciFn *f = fns[k];
            if (!f->bar_size || f->bdf >> 8 < c[0x19] || f->bdf >> 8 > c[0x1a]) continue;
            lo = MIN(lo, get64(f->cfg + f->bar) & ~0xfull), hi = MAX(hi, (get64(f->cfg + f->bar) & ~0xfull) + f->bar_size);
        }
        /* its windows: memory around what is behind it, or closed (a base above its limit); none for I/O ports or prefetchable memory */
        put16(c + 0x20, hi ? (uint16_t)(lo >> 16 & 0xfff0) : 0xfff0), put16(c + 0x22, hi ? (uint16_t)((hi - 1) >> 16 & 0xfff0) : 0);
        put16(c + 0x24, 0xfff1), put16(c + 0x26, 0x0001), c[0x1c] = 0xf0, c[0x1d] = 0;
    }
}

static bool msix_on(PciFn *f, int vec) { return (f->cfg[0x43] & 0xc0) == 0x80 && !(f->msix[vec][3] & 1); }
void pci_msix(PciFn *f, int vec)
{
    if (vec >= f->nvec) return;
    if (msix_on(f, vec))
        irq_msi(f->msix[vec][0] | (uint64_t)f->msix[vec][1] << 32, f->msix[vec][2]);
    else
        f->pending[vec] = true; /* until it is unmasked */
}
static void msix_flush(PciFn *f)
{
    for (int i = 0; i < f->nvec; i++)
        if (f->pending[i] && msix_on(f, i)) f->pending[i] = false, pci_msix(f, i);
}

bool pci_mmio(uint64_t addr, bool write, int size, void *data)
{
    if (addr >= ECAM_BASE && addr < ECAM_BASE + (uint64_t)pci_buses * MiB) { /* configuration space: bus, device, function, register */
        unsigned off = addr & 0xfff;
        PciFn *f = at[(addr - ECAM_BASE) >> 12];
        if (!write) memset(data, f ? 0 : 0xff, (size_t)size);
        if (!f || off + (unsigned)size > 256) return true;
        if (!write)
            memcpy(data, f->cfg + off, (size_t)size);
        else {
            for (int i = 0; i < size; i++) f->cfg[off + (unsigned)i] = (f->cfg[off + (unsigned)i] & ~f->wmask[off + (unsigned)i]) | (((uint8_t *)data)[i] & f->wmask[off + (unsigned)i]);
            msix_flush(f);
        }
        return true;
    }
    for (int i = 0; i < nfn; i++) {
        PciFn *f = fns[i];
        uint64_t base = f->bar ? get64(f->cfg + f->bar) & ~0xfull : 0, off = addr - base;
        if (!f->bar_size || !(f->cfg[4] & 2) || addr < base || off >= f->bar_size) continue;
        if (off < f->reg_size)
            f->mmio(f->dev, off, write, size, data);
        else if (off < f->reg_size + PAGE) { /* the MSI-X table */
            uint64_t o = off - f->reg_size;
            if (!write) memset(data, 0, (size_t)size);
            if (size == 4 && !(o & 3) && o / 16 < (uint64_t)f->nvec) {
                uint32_t *e = &f->msix[o / 16][o % 16 / 4];
                if (write)
                    memcpy(e, data, 4), msix_flush(f);
                else
                    memcpy(data, e, 4);
            }
        } else if (!write) { /* its pending bits */
            uint64_t o = (off - f->reg_size - PAGE) * 8;
            memset(data, 0, (size_t)size);
            for (uint64_t b = 0; b < (uint64_t)size * 8; b++)
                if (o + b < (uint64_t)f->nvec && f->pending[o + b]) ((uint8_t *)data)[b / 8] |= (uint8_t)(1 << b % 8);
        }
        return true;
    }
    return false;
}
