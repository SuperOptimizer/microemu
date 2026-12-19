/* microemu: one header for the emulator. */
#ifndef EMU_H
#define EMU_H
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include "bootinfo.h" /* micros' boot protocol: a copy of micros' include/bootinfo.h */

#define KiB 1024ull
#define MiB (1024 * KiB)
#define GiB (1024 * MiB)
#define PAGE 4096ull
#define UP(x, a)   (((x) + (a) - 1) & ~((a) - 1))
#define DOWN(x, a) ((x) & ~((a) - 1))
#define MIN(a, b)  ((a) < (b) ? (a) : (b))
#define MAX(a, b)  ((a) > (b) ? (a) : (b))
#define countof(a) (sizeof(a) / sizeof((a)[0]))
#define MAX_CPUS 255

/* main.c: the command line, and the guest's memory */
typedef struct {
    uint64_t mem; /* bytes */
    int ncpu, timeout;
    const char *kernel, *initrd, *cmdline, *disk;
} Opts;
extern Opts opts;
[[noreturn, gnu::format(printf, 1, 2)]] void die(const char *fmt, ...);
void *slurp(const char *path, uint64_t *size); /* a whole file; dies if it cannot be read */
/* Guest physical memory is one piece from 0 up to LOW_MAX; what does not fit below starts again at 4 GiB. The gap is
   where a PC keeps its interrupt controllers and device memory. */
#define LOW_MAX   (3 * GiB)
#define HIGH_BASE (4 * GiB)
extern uint8_t *ram; /* the low piece, then the high piece */
extern uint64_t ram_low, ram_high;
void *gpa(uint64_t pa, uint64_t len); /* guest physical memory as ours, or null if [pa, pa + len) is not all memory */

/* boot.c: a micros kernel in guest memory, ready to enter */
#define LAPIC_BASE  0xfee00000ull
#define IOAPIC_BASE 0xfec00000ull
#define ECAM_BASE   0xe0000000ull /* PCI configuration space, bus 0: 1 MiB */
#define MMIO_BASE   0xe1000000ull /* the devices' own registers, from here up */
typedef struct {
    uint64_t rip, rdi, cr3;
} Entry;
Entry boot_micros(bool gbpages); /* gbpages: the guest's processor has 1 GiB pages */

/* dev.c: the machine's devices, as the guest's processor reaches them */
extern pthread_mutex_t dev_lock; /* held around everything below: the devices are one thread's at a time */
void io_port(uint16_t port, bool out, int size, void *data); /* size 1, 2 or 4 */
void io_mmio(uint64_t addr, bool write, int size, void *data);
void uart_init(void);    /* standard input becomes the serial port's */
void term_restore(void); /* the terminal as it was found; exit() does this itself */
[[noreturn]] void guest_exit(int code); /* output flushed, and out */

/* pci.c: a PCI Express bus of single-function devices, each with one 64-bit memory BAR and MSI-X */
typedef struct PciFn PciFn;
typedef void (*PciMmio)(void *dev, uint64_t off, bool write, int size, void *data); /* an access to the device's registers */
PciFn *pci_add(uint16_t vendor, uint16_t device, uint32_t class_code /* class, subclass, interface */, uint64_t reg_size, int nvec,
               PciMmio mmio, void *dev); /* reg_size 0: no registers and no interrupts (nvec vectors otherwise) */
void pci_msix(PciFn *f, int vec);       /* the device interrupts */
bool pci_mmio(uint64_t addr, bool write, int size, void *data); /* false: not the bus's or any device's */

/* nvme.c */
void nvme_init(const char *path); /* an NVMe controller whose one namespace is that file */

/* kvm.c: processors by Linux's KVM */
void kvm_run(void); /* builds the machine, boots it and runs until the guest leaves */
void irq_msi(uint64_t addr, uint32_t data); /* a message-signalled interrupt: the write a device would do to an APIC */
void irq_line(int irq, bool level);         /* one of the PC's sixteen interrupt lines, as its I/O APIC sees it */

#endif
