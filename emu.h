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
    int ncpu, timeout, ndisk, button; /* button: the power button is pressed after that many seconds of the guest's time; 0: never */
    bool emulate, warp, count, jit; /* the processors are our interpreter; its clock skips the time nothing runs; it says how much it ran; the translator is in front of it */
    bool desk;                      /* the machine is the desk workstation's (desk.c), not the small PC */
    const char *kernel, *initrd, *cmdline, *disk[4], *net; /* net: the socket the network card's cable ends in */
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
#define HPET_BASE   0xfed00000ull
#define ECAM_BASE   0xe0000000ull /* PCI configuration space: 1 MiB a bus, up to 256 of them */
#define MMIO_BASE   0xf0000000ull /* the devices' own registers, from here up */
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

/* pci.c: PCI Express buses. A function has at most one memory BAR, 64-bit, and MSI-X; a bridge leads to more buses. */
typedef struct PciFn PciFn;
typedef void (*PciMmio)(void *dev, uint64_t off, bool write, int size, void *data); /* an access to the device's registers */
#define BDF(bus, dev, fn) ((bus) << 8 | (dev) << 3 | (fn))
extern int pci_buses; /* how many configuration space covers: 1 until a bridge is added, then all 256 */
PciFn *pci_add(int bdf /* -1: the next free place on bus 0 */, uint16_t vendor, uint16_t device, uint32_t class_code /* class, subclass, interface */,
               int bar /* which BAR its registers are: 0 or 2 */, uint64_t reg_size, int nvec, PciMmio mmio, void *dev);
               /* reg_size 0: no registers and no interrupts (nvec vectors otherwise) */
void pci_bridge(int bdf, uint16_t vendor, uint16_t device, int secondary, int subordinate); /* to the buses secondary .. subordinate */
void pci_ready(void);                   /* all are added: addresses for their registers, windows for the bridges, as firmware leaves them */
void pci_msix(PciFn *f, int vec);       /* the device interrupts */
bool pci_mmio(uint64_t addr, bool write, int size, void *data); /* false: not the bus's or any device's */

/* nvme.c */
typedef struct {
    uint32_t want, least, piece, pieces; /* pages: how much it would like, and must have; a piece's least; and how many pieces at most (0: any) */
} Borrow;
void nvme_add(int bdf, uint16_t vendor, uint16_t device, const char *model, const char *path, const Borrow *); /* an NVMe controller whose one namespace is that file; and
                                                                 what it asks of the guest's memory, as one with none of its own does, or null */

/* rtl8126.c */
void rtl8126_add(int bdf, const char *wire); /* a Realtek RTL8126 network card; wire: the socket its cable ends in, or null for none */

/* pc.c: what a PC has besides, and a kernel written for real machines looks for: the HPET, ACPI's timer, registers and
   power button, the 8254, the clock with a battery. Only the desk machine has them. */
bool pc_port(uint16_t port, bool out, int size, uint32_t *v);  /* false: none of these */
bool pc_mmio(uint64_t addr, bool write, int size, void *data);
uint64_t pc_due(uint64_t now); /* does what was to happen by now, on the guest's clock; when the next thing is, or UINT64_MAX */
uint64_t time_now(void);       /* the guest's clock, in nanoseconds since it started, as a device sees it */

/* desk.c: the desk workstation, a machine in the shape of a real one */
uint32_t apic_id_of(int cpu);  /* processor number cpu's APIC id */
int cpu_of_apic(uint32_t id);  /* the processor with that id, or -1 */
void desk_init(void);          /* its PCI buses and what is on them; the files of -disk are its NVMe disks, in the order of its slots */
void desk_cpuid(uint32_t apic_id, uint32_t leaf, uint32_t sub, uint32_t r[4]); /* what its processor says of itself, over what ours said */
uint64_t desk_smbios(uint8_t *page, uint64_t pa); /* SMBIOS tables into that page of guest memory, which is at pa: the entry point's address */

/* Interrupts from the devices, to whichever kind of processors the machine has (main.c hands them on). */
void irq_msi(uint64_t addr, uint32_t data); /* a message-signalled interrupt: the write a device would do to an APIC */
void irq_line(int irq, bool level);         /* one of the PC's interrupt lines, by the number ACPI gives it (its GSI) */
void on_machine(void (*fn)(void *), void *arg); /* from a thread of our own: fn(arg) soon, where a device may touch the guest, dev_lock held */

/* kvm.c: processors by Linux's KVM */
void kvm_run(void); /* builds the machine, boots it and runs until the guest leaves */
void kvm_msi(uint64_t addr, uint32_t data);
void kvm_line(int irq, bool level);

/* cpu.c, vec.c: processors of our own, an x86-64 interpreter. apic.c: their interrupt controllers, their clock, and the
   loop that gives each its turn. */
enum { CF = 1, PF = 4, AF = 0x10, ZF = 0x40, SF = 0x80, TF = 0x100, IF = 0x200, DF = 0x400, OF = 0x800 }; /* rflags */
enum { XDE = 0, XDB = 1, XBP = 3, XUD = 6, XNM = 7, XDF = 8, XNP = 11, XSS = 12, XGP = 13, XPF = 14, XMF = 16 }; /* faults */
enum { ES, CS, SS, DS, FS, GS, NOSEG };
enum { R, W, X }; /* what an access to memory is for */
typedef union {
    uint8_t b[32];
    uint16_t w[16];
    uint32_t d[8];
    uint64_t q[4];
    int8_t sb[32];
    int16_t sw[16];
    int32_t sd[8];
    int64_t sq[4];
    float f[8];
    double g[4];
} Vec;
typedef struct {
    uint64_t base;
    uint32_t limit;
    uint16_t sel, attr; /* attr: the descriptor's bits 40 to 55 */
} Seg;
typedef struct {
    uint64_t tag, pa; /* the virtual page | 1, or 0 for none (a device's page is never kept); the physical page */
    uint8_t *host;    /* that page as ours, or null if it is a device's */
    uint64_t add;     /* what to add to an address in the page to have ours */
} Tlb;
static_assert(sizeof(Tlb) == 32); /* (translated code finds an entry by a shift) */
#define TLB_N 256
typedef struct {
    uint64_t m;
    uint16_t se;
} F80; /* an x87 register: 64 bits of significand, then sign and exponent */
typedef struct {
    uint32_t id, tpr, svr, esr, icr_hi, tdcr, ticr, lvt[7];
    uint32_t irr[8], isr[8], tmr[8];
    uint64_t start, deadline, tsc_deadline; /* the count's start; when the timer fires, in clock time, 0 if it will not */
} Lapic;
typedef struct Cpu {
    uint64_t r[16], rip, rflags; /* rax rcx rdx rbx rsp rbp rsi rdi r8.. */
    /* Translated code leaves the arithmetic flags as the operation that sets them last, to be worked out when something
       reads them: lz_op is LZ_* | size << 8 (0: rflags is whole), lz_a and lz_b its operands, lz_c the carry that went
       into an adc or sbb. An inc or dec does not change the carry, so with one of those here rflags' carry is already
       the guest's. cpu_flags() makes rflags whole; the interpreter never runs without that done. */
    uint64_t lz_op, lz_a, lz_b, lz_c;
    Seg seg[6], gdtr, idtr, tr, ldtr;
    uint64_t cr0, cr2, cr3, cr4, efer, xcr0, dr[8];
    uint64_t star, lstar, cstar, fmask, kgs_base, pat, tsc_aux, apic_base;
    int id, mode, cpl; /* mode: the running code's, 16, 32 or 64 bits */
    bool user;         /* memory is reached with a program's rights, not the kernel's */
    bool halted, wait_sipi, shadow, irq, nmi_pending, nmi_masked;
    Vec v[16]; /* ymm0..15 */
    uint32_t mxcsr;
    uint16_t fcw, fsw, ftw, fop; /* ftw: a bit a register, set if it holds something */
    uint64_t fip, fdp;
    F80 st[8]; /* by physical number; the top of the stack is in fsw */
    Lapic apic;
    Tlb tlb[2][3][TLB_N]; /* by user, by kind of access */
    void *jc[1024];       /* jit.c: the translated block last found at an address, by the address's low bits */
    int64_t turn, left;   /* this turn's instructions, and how many are still to run */
    uint64_t trail[32];   /* the last instructions' addresses */
    unsigned ntrail;
    bool bare; /* tests: a fault ends cpu_run with its number, nothing is delivered */
    int delivering;
    uint32_t fault_err;
    bool fault_has_err;
    void *jb; /* a jmp_buf: where a fault lands */
} Cpu;
/* One instruction as it is taken apart. */
typedef struct {
    Cpu *c;
    const uint8_t *p, *p0, *end; /* its next byte, as ours */
    uint64_t ip0;                /* the guest's address of p0 */
    uint64_t ea, off;            /* the memory operand's address, and the same before its segment's base was added */
    uint16_t op;                 /* map << 8 | opcode: maps 0 (one byte), 1 (0F), 2 (0F 38), 3 (0F 3A) */
    uint8_t osz, asz, rex, rep, seg, mod, reg, rm, lock, p66, vex, vl, vv, spbase, again;
} D;
#define NEXT(d) ((d)->ip0 + (uint64_t)((d)->p - (d)->p0))
#define CLOCK_HZ 1000000000ull /* the interpreter's clock and time-stamp counter: a tick an instruction */
extern Cpu *cpus;
void cpu_reset(Cpu *c);
void cpu_start(Cpu *c, unsigned vec);    /* a start-up IPI: real mode, at page vec */
int cpu_run(Cpu *c, int64_t n);          /* up to n instructions; -1, or in a bare processor the fault that stopped it */
[[noreturn]] void cpu_dead(Cpu *c, const char *why);
[[noreturn]] void cpu_unimplemented(D *d);
[[noreturn]] void fault(Cpu *c, int vec, bool has_err, uint32_t err);
void tlb_flush(Cpu *c);
enum { LZ_INC = 1, LZ_DEC, LZ_ALU /* + add or adc sbb and sub xor cmp */, LZ_SHIFT = 11 /* + rol ror rcl rcr shl shr shl sar */, LZ_IMUL = 19 };
void cpu_flags(Cpu *c);                                        /* the flags translated code left to be worked out, into rflags */
uint64_t cpu_shift(Cpu *c, uint64_t a, uint64_t n, uint64_t k); /* a shift or rotate as the interpreter does it: k is its kind | size << 8 */
uint64_t mem_rd(Cpu *c, uint64_t va, int n); /* n 1, 2, 4 or 8 */
void mem_wr(Cpu *c, uint64_t va, int n, uint64_t v);
void mem_get(Cpu *c, uint64_t va, void *buf, int n); /* up to a page */
void mem_put(Cpu *c, uint64_t va, const void *buf, int n);
uint8_t fetch8(D *d);
void modrm(D *d);
uint64_t reg_get(D *d, int i, int sz);
void reg_set(D *d, int i, int sz, uint64_t v);
bool vec_op(D *d);            /* an SSE or AVX instruction; false if it is none we know */
void x87_op(D *d);            /* opcodes D8 to DF */
void fpstate_op(D *d);        /* 0F AE with memory: fxsave, xsave, ldmxcsr and theirs */
void fp_reset(Cpu *c);
uint64_t clock_now(Cpu *c);   /* the time-stamp counter */
void clock_cut(Cpu *c, uint64_t until); /* the running turn ends no later than then */
uint64_t apic_read(Cpu *c, uint32_t reg);
void apic_write(Cpu *c, uint32_t reg, uint64_t v);
bool apic_mmio(Cpu *c, uint64_t pa, bool write, int n, uint64_t *v); /* false: not an interrupt controller's */
void apic_tsc_deadline(Cpu *c, uint64_t tsc);
void apic_eval(Cpu *c);       /* works out c->irq again */
int apic_ack(Cpu *c);         /* the interrupt it takes now: the vector */
void emu_run(void);
void emu_msi(uint64_t addr, uint32_t data);
void emu_line(int irq, bool level);
uint64_t emu_now(void); /* the clock, from a device the running processor has reached */
void emu_call(void (*fn)(void *), void *arg);

/* jit.c: a translator in front of the interpreter, with microc as its code generator (built in when make finds microc) */
extern uint8_t *jit_code; /* by page of the guest's memory: translated code was made from it. Null: no translator */
bool jit_init(void);      /* false: this microemu was built without one */
int jit_run(Cpu *c);      /* runs translated code while there is some; then how many instructions the interpreter is to run (0: the turn is over) */
void jit_wrote(const uint8_t *host, uint64_t len); /* the guest's memory there was changed other than by a processor's own write */
void jit_page(uint64_t page);                      /* ... a processor is about to write to that page of memory */
void jit_stats(void);
uint64_t jit_count(void); /* the instructions run as translated code so far */

#endif
