/* The desk workstation: a machine in the shape of a real one, an AMD Zen 5 desktop (a Ryzen 9 9950X on an X870E board,
   three NVMe disks, a Realtek RTL8126 network card, two NVIDIA graphics cards), as far as a kernel can tell before it
   drives a device: what the processor says of itself, the numbers firmware gave its processors, its PCI buses with
   every bridge and function where the real machine has them, and firmware's name for it. The ACPI tables that
   describe the rest are boot.c's; the devices every PC has are pc.c's. A kernel that starts here has taken the ways
   through its own start-up that it will take on that machine: no hypervisor to ask, no x2APIC, no TSC-deadline
   timer, a clock to measure, processors whose APIC ids are not their numbers, a second I/O APIC, devices behind two
   levels of switches on buses up to 7c.

   What we cannot run we do not claim: the real processor's AVX-512, SVM, SSE4a and whatever else cpu.c lacks are
   absent from CPUID. Its time-stamp counter runs at 1 GHz like any of ours, not at 4.3. And only the disks and the
   network card (rtl8126.c) are devices: every other function is there to be found and says what it is, but has no
   registers. */
#include <string.h>
#include "emu.h"

/* Firmware numbers the processors a thread of each core first: ids 0, 2 .. 30, then the cores' second threads, 1, 3 .. 31. */
uint32_t apic_id_of(int cpu) { return !opts.desk ? (uint32_t)cpu : cpu < 16 ? 2 * (uint32_t)cpu : 2 * (uint32_t)(cpu - 16) + 1; }
int cpu_of_apic(uint32_t id)
{
    if (id >= MAX_CPUS) return -1;
    int cpu = !opts.desk ? (int)id : id & 1 ? 16 + (int)(id >> 1) : (int)(id >> 1);
    return cpu < opts.ncpu ? cpu : -1;
}

void desk_cpuid(uint32_t id, uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    static const char brand[48] = "AMD Ryzen 9 9950X 16-Core Processor";
    switch (leaf) {
    case 0: r[0] = 0x10, memcpy(&r[1], "Auth", 4), memcpy(&r[3], "enti", 4), memcpy(&r[2], "cAMD", 4); break;
    case 1:
        r[0] = 0x00b40f40;                         /* family 26, model 68, stepping 0 */
        r[1] = id << 24 | 32 << 16 | 8 << 8;
        r[2] &= ~(1u << 21 | 1u << 24 | 1u << 31); /* no x2APIC, no TSC-deadline timer, and nothing underneath */
        r[3] |= 1 << 7 | 1 << 14 | 1 << 28;        /* machine checks and their registers; more than one thread */
        break;
    case 0xb: /* two threads a core, sixteen cores */
        r[0] = r[1] = r[2] = 0, r[3] = id;
        if (sub == 0) r[0] = 1, r[1] = 2, r[2] = 0x100;
        if (sub == 1) r[0] = 5, r[1] = 32, r[2] = 0x201;
        if (sub > 1) r[2] = sub;
        break;
    case 0xe ... 0x3fffffff: case 0x40000000 ... 0x4fffffff: r[0] = r[1] = r[2] = r[3] = 0; break; /* no crystal to tell of, nobody underneath */
    case 0x80000000: memcpy(&r[1], "Auth", 4), memcpy(&r[3], "enti", 4), memcpy(&r[2], "cAMD", 4); break;
    case 0x80000001: r[0] = 0x00b40f40; break;
    case 0x80000002: case 0x80000003: case 0x80000004: memcpy(r, brand + (leaf - 0x80000002) * 16, 16); break;
    case 0x80000008: r[0] = 48 << 8 | 48, r[2] = 5 << 12 | 31; break; /* 48 bits of address both ways; 32 threads, ids of 5 bits */
    }
}

/* The buses. A bridge's last two numbers are the buses behind it, first and last. */
#define DEV(bus, dev, fn, vendor, device, class) {bus, dev, fn, vendor, device, class, 0, 0}
#define BRIDGE(bus, dev, fn, vendor, device, first, last) {bus, dev, fn, vendor, device, 0, first, last}
enum { NVME = 0x010802, XHCI = 0x0c0330, AHCI = 0x010601, VGA = 0x030000, AUDIO = 0x040300, HOST = 0x060000 };
static const struct {
    uint8_t bus, dev, fn;
    uint16_t vendor, device;
    uint32_t class_code; /* 0: a bridge */
    uint8_t first, last;
} map[] = {
    DEV(0x00, 0x00, 0, 0x1022, 0x14d8, HOST),     /* the root complex */
    DEV(0x00, 0x00, 2, 0x1022, 0x14d9, 0x080600), /* the IOMMU */
    DEV(0x00, 0x01, 0, 0x1022, 0x14da, HOST),
    BRIDGE(0x00, 0x01, 1, 0x1022, 0x14db, 0x01, 0x01),
    BRIDGE(0x00, 0x01, 2, 0x1022, 0x14db, 0x02, 0x02),
    BRIDGE(0x00, 0x01, 3, 0x1022, 0x14db, 0x03, 0x03),
    DEV(0x00, 0x02, 0, 0x1022, 0x14da, HOST),
    BRIDGE(0x00, 0x02, 1, 0x1022, 0x14db, 0x04, 0x16), /* to the chipset */
    BRIDGE(0x00, 0x02, 2, 0x1022, 0x14db, 0x17, 0x7a), /* to the USB4 controller */
    DEV(0x00, 0x03, 0, 0x1022, 0x14da, HOST),
    DEV(0x00, 0x04, 0, 0x1022, 0x14da, HOST),
    DEV(0x00, 0x08, 0, 0x1022, 0x14da, HOST),
    BRIDGE(0x00, 0x08, 1, 0x1022, 0x14dd, 0x7b, 0x7b), /* to what is inside the processor */
    BRIDGE(0x00, 0x08, 3, 0x1022, 0x14dd, 0x7c, 0x7c),
    DEV(0x00, 0x14, 0, 0x1022, 0x790b, 0x0c0500), /* SMBus */
    DEV(0x00, 0x14, 3, 0x1022, 0x790e, 0x060100), /* the bridge to what is left of ISA */
    DEV(0x00, 0x18, 0, 0x1022, 0x14e0, HOST),
    DEV(0x00, 0x18, 1, 0x1022, 0x14e1, HOST),
    DEV(0x00, 0x18, 2, 0x1022, 0x14e2, HOST),
    DEV(0x00, 0x18, 3, 0x1022, 0x14e3, HOST),
    DEV(0x00, 0x18, 4, 0x1022, 0x14e4, HOST),
    DEV(0x00, 0x18, 5, 0x1022, 0x14e5, HOST),
    DEV(0x00, 0x18, 6, 0x1022, 0x14e6, HOST),
    DEV(0x00, 0x18, 7, 0x1022, 0x14e7, HOST),
    DEV(0x01, 0x00, 0, 0x10de, 0x2d04, VGA), /* a GeForce RTX 5060 Ti, and its sound */
    DEV(0x01, 0x00, 1, 0x10de, 0x22eb, AUDIO),
    DEV(0x02, 0x00, 0, 0xc0a9, 0x560a, NVME), /* the first disk */
    DEV(0x03, 0x00, 0, 0x10de, 0x2d04, VGA), /* the second graphics card */
    DEV(0x03, 0x00, 1, 0x10de, 0x22eb, AUDIO),
    BRIDGE(0x04, 0x00, 0, 0x1022, 0x43f4, 0x05, 0x16), /* the chipset's switch: one port up, eight down */
    BRIDGE(0x05, 0x00, 0, 0x1022, 0x43f5, 0x06, 0x06),
    BRIDGE(0x05, 0x04, 0, 0x1022, 0x43f5, 0x07, 0x07),
    BRIDGE(0x05, 0x05, 0, 0x1022, 0x43f5, 0x08, 0x08),
    BRIDGE(0x05, 0x06, 0, 0x1022, 0x43f5, 0x09, 0x09),
    BRIDGE(0x05, 0x07, 0, 0x1022, 0x43f5, 0x0a, 0x0a),
    BRIDGE(0x05, 0x08, 0, 0x1022, 0x43f5, 0x0b, 0x14),
    BRIDGE(0x05, 0x0c, 0, 0x1022, 0x43f5, 0x15, 0x15),
    BRIDGE(0x05, 0x0d, 0, 0x1022, 0x43f5, 0x16, 0x16),
    DEV(0x09, 0x00, 0, 0x10ec, 0x8126, 0x020000), /* the network card, a Realtek RTL8126 */
    DEV(0x0a, 0x00, 0, 0x14c3, 0x0717, 0x028000), /* Wi-Fi */
    BRIDGE(0x0b, 0x00, 0, 0x1022, 0x43f4, 0x0c, 0x14), /* a second switch behind the first */
    BRIDGE(0x0c, 0x00, 0, 0x1022, 0x43f5, 0x0d, 0x0d),
    BRIDGE(0x0c, 0x04, 0, 0x1022, 0x43f5, 0x0e, 0x0e),
    BRIDGE(0x0c, 0x05, 0, 0x1022, 0x43f5, 0x0f, 0x0f),
    BRIDGE(0x0c, 0x06, 0, 0x1022, 0x43f5, 0x10, 0x10),
    BRIDGE(0x0c, 0x07, 0, 0x1022, 0x43f5, 0x11, 0x11),
    BRIDGE(0x0c, 0x08, 0, 0x1022, 0x43f5, 0x12, 0x12),
    BRIDGE(0x0c, 0x0c, 0, 0x1022, 0x43f5, 0x13, 0x13),
    BRIDGE(0x0c, 0x0d, 0, 0x1022, 0x43f5, 0x14, 0x14),
    DEV(0x0d, 0x00, 0, 0x1e4b, 0x1602, NVME), /* the second disk */
    DEV(0x12, 0x00, 0, 0xc0a9, 0x540a, NVME), /* the third */
    DEV(0x13, 0x00, 0, 0x1022, 0x43fd, XHCI),
    DEV(0x14, 0x00, 0, 0x1022, 0x43f6, AHCI),
    DEV(0x15, 0x00, 0, 0x1022, 0x43fd, XHCI),
    DEV(0x16, 0x00, 0, 0x1022, 0x43f6, AHCI),
    BRIDGE(0x17, 0x00, 0, 0x1b21, 0x2421, 0x18, 0x7a), /* the USB4 controller's switch */
    BRIDGE(0x18, 0x00, 0, 0x1b21, 0x2423, 0x19, 0x48),
    BRIDGE(0x18, 0x01, 0, 0x1b21, 0x2423, 0x49, 0x78),
    BRIDGE(0x18, 0x02, 0, 0x1b21, 0x2423, 0x79, 0x79),
    BRIDGE(0x18, 0x03, 0, 0x1b21, 0x2423, 0x7a, 0x7a),
    DEV(0x79, 0x00, 0, 0x1b21, 0x2426, XHCI),
    DEV(0x7a, 0x00, 0, 0x1b21, 0x2425, 0x0c0340), /* USB4 */
    DEV(0x7b, 0x00, 0, 0x1002, 0x13c0, VGA),      /* the processor's own graphics, and what else is in it */
    DEV(0x7b, 0x00, 1, 0x1002, 0x1640, AUDIO),
    DEV(0x7b, 0x00, 2, 0x1022, 0x1649, 0x108000),
    DEV(0x7b, 0x00, 3, 0x1022, 0x15b6, XHCI),
    DEV(0x7b, 0x00, 4, 0x1022, 0x15b7, XHCI),
    DEV(0x7b, 0x00, 6, 0x1022, 0x15e3, AUDIO),
    DEV(0x7c, 0x00, 0, 0x1022, 0x15b8, XHCI),
};
void desk_init(void)
{
    static const char *const model[] = {"CT1000P510SSD8", "SPCC M.2 PCIe SSD", "CT4000P3PSSD8"}; /* what the three disks call themselves */
    static const Borrow borrow[] = {{12288, 4096, 0, 0}, {10240, 2560, 256, 1}, {51200, 2048, 0, 4}}; /* none has memory of its own; what they ask for is made up, so that they differ */
    int disk = 0;
    if (opts.ncpu > 32) die("the desk machine has 32 processors");
    if (opts.ndisk > (int)countof(model)) die("the desk machine has room for %d disks", (int)countof(model));
    for (unsigned i = 0; i < countof(map); i++) {
        int bdf = BDF(map[i].bus, map[i].dev, map[i].fn);
        if (!map[i].class_code)
            pci_bridge(bdf, map[i].vendor, map[i].device, map[i].first, map[i].last);
        else if (map[i].vendor == 0x10ec)
            rtl8126_add(bdf, opts.net);
        else if (map[i].class_code != NVME)
            pci_add(bdf, map[i].vendor, map[i].device, map[i].class_code, 0, 0, 0, nullptr, nullptr);
        else if (disk < opts.ndisk) /* a slot with no file for it is an empty slot */
            nvme_add(bdf, map[i].vendor, map[i].device, model[disk], opts.disk[disk], &borrow[disk]), disk++;
    }
}

/* SMBIOS: who made the machine and its firmware, which is all a kernel reads of it before it knows anything else. */
static uint8_t *structure(uint8_t *p, uint8_t type, uint8_t len, uint16_t handle, const char *strings, size_t n) /* strings: each ends in a NUL */
{
    p[0] = type, p[1] = len, memcpy(p + 2, &handle, 2);
    memcpy(p + len, strings, n);
    return p + len + n + (n ? 1 : 2); /* a NUL ends the strings; where there are none, two do */
}
uint64_t desk_smbios(uint8_t *page, uint64_t pa)
{
    static const char bios[] = "American Megatrends International, LLC.\0003.30\00006/12/2025", board[] = "ASRock\0X870E Taichi Lite";
    uint8_t *e = page, *t = page + 32, *p = t, sum = 0;
    p[4] = 1, p[5] = 2, p[8] = 3; /* vendor, version, date: the first three strings */
    p = structure(p, 0, 26, 0, bios, sizeof bios);
    for (uint8_t type = 1; type <= 2; type++) { /* the system, and its board: the same two names */
        p[4] = 1, p[5] = 2;
        p = structure(p, type, type == 1 ? 27 : 15, type, board, sizeof board);
    }
    p = structure(p, 127, 4, 3, "", 0);
    memcpy(e, "_SM3_", 5);
    e[6] = 24, e[7] = 3, e[8] = 4, e[10] = 1;
    uint32_t size = (uint32_t)(p - t);
    uint64_t addr = pa + 32;
    memcpy(e + 12, &size, 4), memcpy(e + 16, &addr, 8);
    for (int i = 0; i < 24; i++) sum += e[i];
    e[5] = (uint8_t)-sum;
    return pa;
}
