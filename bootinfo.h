/* micros boot protocol: what a loader hands the kernel. boot/ builds it from UEFI on a real machine; an emulator or a
   hypervisor (microemu) can build it itself and enter the kernel directly, with no firmware in between.

   Entry: long mode, 4-level paging, interrupts off, rdi = the physical address of a BootInfo. Mapped then:
   - physical [0, dmap_size) at DMAP_BASE, read-write, no-execute;
   - the kernel's PT_LOAD segments at their link addresses, with their ELF permissions;
   - the framebuffer, if there is one, at FB_BASE + (fb_phys % FB_ALIGN), with PWT set (PAT entry 1, which the kernel
     makes write-combining).
   Nothing else is promised: the kernel loads its own GDT, IDT and stack before anything can fault. */
#ifndef MICROS_BOOTINFO_H
#define MICROS_BOOTINFO_H
#include <stdint.h>

#define BOOT_MAGIC   0x0000736f7263696dull /* "micros" */
#define BOOT_VERSION 1

#define DMAP_BASE   0xffff800000000000ull /* all physical memory (64 TiB of room) */
#define KVA_BASE    0xffffc00000000000ull /* the kernel's own mappings: stacks, device memory */
#define FB_BASE     0xfffffe0000000000ull
#define FB_ALIGN    0x200000ull
#define KERNEL_BASE 0xffffffff80000000ull

enum {
    MEM_FREE = 1, /* usable now (the loader's own code and stack are in here: gone once the kernel has its stack) */
    MEM_KERNEL,   /* the kernel image */
    MEM_LOADER,   /* what the loader built and the kernel still reads: page tables, BootInfo, the map itself */
    MEM_ACPI,     /* ACPI tables: reclaimable once parsed */
    MEM_NVS,      /* firmware's, to be kept */
    MEM_RESERVED,
    MEM_MMIO,
    MEM_BAD,
    MEM_PMEM,
};

typedef struct {
    uint64_t base, len; /* bytes, page-aligned */
    uint32_t type, pad;
} BootMem;

enum { FB_NONE, FB_BGRX, FB_RGBX }; /* byte order in memory, 32 bits a pixel */

typedef struct {
    uint64_t magic;
    uint32_t version, nmem;
    uint64_t mem;                      /* BootMem[nmem], sorted by base, no two overlapping */
    uint64_t dmap_size;
    uint64_t kernel_phys, kernel_size; /* where the image is, as it is mapped at KERNEL_BASE */
    uint64_t rsdp;                     /* ACPI's root pointer, or 0 */
    uint64_t smbios;                   /* SMBIOS 3 entry point, or 0 */
    uint64_t efi_systab;               /* the UEFI system table (runtime services), or 0 */
    uint64_t cmdline;                  /* NUL-terminated, or 0 */
    uint64_t initrd, initrd_size;
    uint64_t fb_phys, fb_size;
    uint32_t fb_width, fb_height, fb_pitch /* bytes a line */, fb_format;
} BootInfo;

#endif
