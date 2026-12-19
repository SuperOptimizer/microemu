/* A PCI Express bus: bus 0 of segment 0, configuration space memory-mapped at ECAM_BASE (ACPI's MCFG says so). A
   device is one function with at most one memory BAR, 64-bit, which holds its registers and after them its MSI-X
   table and pending bits. Addresses are assigned here, as firmware would; a guest may move them. */
#include <stdlib.h>
#include <string.h>
#include "emu.h"

#define MAXVEC 128
struct PciFn {
    uint8_t cfg[256], wmask[256]; /* configuration space, and which of its bits the guest can write */
    uint64_t reg_size, bar_size;  /* the device's registers; the whole BAR: registers, MSI-X table page, pending page */
    PciMmio mmio;
    void *dev;
    int nvec;
    uint32_t msix[MAXVEC][4]; /* address low and high, data, control (bit 0: masked) */
    bool pending[MAXVEC];
};
static PciFn *fns[32]; /* by device number */
static int nfn;
static uint64_t next_bar = MMIO_BASE;

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t get64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

PciFn *pci_add(uint16_t vendor, uint16_t device, uint32_t class_code, uint64_t reg_size, int nvec, PciMmio mmio, void *dev)
{
    PciFn *f = calloc(1, sizeof *f);
    if (!f || nfn == 32 || nvec > MAXVEC) die("too many PCI devices or interrupts");
    uint8_t *c = f->cfg, *w = f->wmask;
    put16(c, vendor), put16(c + 2, device);
    c[9] = (uint8_t)class_code, c[0xa] = (uint8_t)(class_code >> 8), c[0xb] = (uint8_t)(class_code >> 16);
    put16(c + 0x2c, vendor), put16(c + 0x2e, device); /* subsystem */
    w[4] = 0x07, w[5] = 0x04;                         /* command: I/O, memory, bus master; legacy interrupt off */
    f->mmio = mmio, f->dev = dev, f->nvec = nvec;
    if (reg_size) {
        f->reg_size = UP(reg_size, PAGE);
        for (f->bar_size = PAGE; f->bar_size < f->reg_size + 2 * PAGE;) f->bar_size <<= 1;
        next_bar = UP(next_bar, f->bar_size);
        put64(c + 0x10, next_bar | 4);                 /* memory, 64-bit */
        put64(w + 0x10, ~(f->bar_size - 1));           /* only the address bits above its size can be written: how a guest sizes it */
        next_bar += f->bar_size;
        c[6] = 0x10, c[0x34] = 0x40;                   /* a capability list: MSI-X */
        c[0x40] = 0x11, put16(c + 0x42, (uint16_t)(nvec - 1)), w[0x43] = 0xc0; /* enable, mask all */
        put32(c + 0x44, (uint32_t)f->reg_size), put32(c + 0x48, (uint32_t)(f->reg_size + PAGE)); /* table and pending bits, both in BAR 0 */
        for (int i = 0; i < nvec; i++) f->msix[i][3] = 1;
    }
    return fns[nfn++] = f;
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
    if (addr >= ECAM_BASE && addr < ECAM_BASE + MiB) { /* configuration space: bus 0, device, function, register */
        unsigned dev = addr >> 15 & 31, fn = addr >> 12 & 7, off = addr & 0xfff;
        PciFn *f = fn ? nullptr : fns[dev];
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
        uint64_t base = get64(f->cfg + 0x10) & ~0xfull, off = addr - base;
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
