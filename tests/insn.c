/* The interpreter against the real thing. For each kind of instruction, many times over: random registers, flags and
   memory; the instruction, with random operands, run once by the host's processor and once by cpu.c; and then every
   register, flag and byte of memory must be the same, or both must have faulted the same way. What a processor leaves
   undefined (some flags after a shift or a multiply, say) is left out of the comparison, instruction by instruction.

   Only what a program can run: no privileged state, no control transfers, nothing whose answer depends on the machine
   (cpuid, rdtsc, rdrand, xsave). Needs a host with AVX2, BMI2, FMA and F16C: an x86-64-v3 machine.

   With -jit the second runner is the interpreter with the translator in front of it, every block translated the first
   time it is met: the kinds the translator knows are then its work (how many, it says; too few is a failure), the
   others still the interpreter's. After that, the translator against the interpreter alone on stretches of several
   instructions with jumps between them (seq() below), 50 for each round asked for.

   usage: insn [-jit] [ROUNDS [SEED [NAME]]]   rounds for each kind (2000), the random seed (1), only kinds whose name has
                                               NAME in it ("stretches": only the stretches) */
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <cpuid.h>
#include "../emu.h"

#define CODE 0x10000000ull
#define DATA 0x20000000ull
#define DATA_SIZE 0x4000ull
#define MID (DATA + 0x2000)
#define STACK (DATA + 0x3000)

/* what cpu.c and vec.c want of the rest of the emulator */
Opts opts = {.ncpu = 1};
uint8_t *ram;
uint64_t ram_low, ram_high;
pthread_mutex_t dev_lock = PTHREAD_MUTEX_INITIALIZER;
void *gpa(uint64_t pa, uint64_t len) { return pa < ram_low && len <= ram_low - pa ? ram + pa : nullptr; }
void io_port(uint16_t, bool, int, void *) {}
void io_mmio(uint64_t, bool, int, void *) {}
bool apic_mmio(Cpu *, uint64_t, bool, int, uint64_t *) { return false; }
uint64_t apic_read(Cpu *, uint32_t) { return 0; }
void apic_write(Cpu *, uint32_t, uint64_t) {}
void apic_tsc_deadline(Cpu *, uint64_t) {}
void apic_eval(Cpu *) {}
int apic_ack(Cpu *) { return 0; }
uint64_t clock_now(Cpu *) { return 0; }
uint32_t apic_id_of(int cpu) { return (uint32_t)cpu; }
void desk_cpuid(uint32_t, uint32_t, uint32_t, uint32_t *) {}
void clock_cut(Cpu *, uint64_t) {}

typedef struct {
    uint64_t gpr[16], rflags;
    uint32_t mxcsr, pad[5];
    uint8_t ymm[16][32];
} State;
static_assert(offsetof(State, ymm) == 160);
alignas(64) State nat;
uint64_t host_rsp, code_entry = CODE;
uint32_t mxcsr_host; /* the host's own, which the interpreter keeps track of: put back after every native run */
void native_run(void);  /* nat into the processor, the code at CODE, and the processor back into nat */
void native_back(void); /* where the code jumps when it is done */
__asm__(".text\n"
        ".globl native_run\n"
        "native_run:\n"
        "    pushq %rbx\n    pushq %rbp\n    pushq %r12\n    pushq %r13\n    pushq %r14\n    pushq %r15\n"
        "    movq %rsp, host_rsp(%rip)\n"
        "    stmxcsr mxcsr_host(%rip)\n"
        "    .irp i,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
        "    vmovdqu nat+160+32*\\i(%rip), %ymm\\i\n"
        "    .endr\n"
        "    ldmxcsr nat+136(%rip)\n"
        "    pushq nat+128(%rip)\n    popfq\n"
        "    movq nat+0(%rip), %rax\n    movq nat+8(%rip), %rcx\n    movq nat+16(%rip), %rdx\n    movq nat+24(%rip), %rbx\n"
        "    movq nat+40(%rip), %rbp\n    movq nat+48(%rip), %rsi\n    movq nat+56(%rip), %rdi\n"
        "    .irp i,8,9,10,11,12,13,14,15\n"
        "    movq nat+8*\\i(%rip), %r\\i\n"
        "    .endr\n"
        "    movq nat+32(%rip), %rsp\n"
        "    jmpq *code_entry(%rip)\n"
        ".globl native_back\n"
        "native_back:\n"
        "    movq %rsp, nat+32(%rip)\n"
        "    movq host_rsp(%rip), %rsp\n"
        "    pushfq\n    popq nat+128(%rip)\n    cld\n"
        "    movq %rax, nat+0(%rip)\n    movq %rcx, nat+8(%rip)\n    movq %rdx, nat+16(%rip)\n    movq %rbx, nat+24(%rip)\n"
        "    movq %rbp, nat+40(%rip)\n    movq %rsi, nat+48(%rip)\n    movq %rdi, nat+56(%rip)\n"
        "    .irp i,8,9,10,11,12,13,14,15\n"
        "    movq %r\\i, nat+8*\\i(%rip)\n"
        "    .endr\n"
        "    stmxcsr nat+136(%rip)\n    ldmxcsr mxcsr_host(%rip)\n"
        "    .irp i,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
        "    vmovdqu %ymm\\i, nat+160+32*\\i(%rip)\n"
        "    .endr\n"
        "    vzeroupper\n"
        "    popq %r15\n    popq %r14\n    popq %r13\n    popq %r12\n    popq %rbp\n    popq %rbx\n"
        "    ret\n");

void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    exit(2);
}

static uint64_t seed = 1;
static uint64_t rnd64(void)
{
    seed ^= seed >> 12, seed ^= seed << 25, seed ^= seed >> 27;
    return seed * 0x2545f4914f6cdd1d;
}
static unsigned rnd(unsigned n) { return (unsigned)(rnd64() >> 33) % n; }
static uint64_t rnd_reg(void) /* numbers that find corners more often than chance would */
{
    static const uint64_t corner[] = {0, 1, 2, ~0ull, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff,
                                      0x7fffffffffffffff, 0x8000000000000000, 0x100000000, 0xfffffffe, 0xffffffff00000000};
    switch (rnd(6)) {
    case 0: return corner[rnd(countof(corner))];
    case 1: return rnd(64);
    case 2: return rnd64() >> rnd(64);
    case 3: return (uint64_t)((int64_t)rnd64() >> rnd(64));
    default: return rnd64();
    }
}
static float rnd_f32(void)
{
    static const float corner[] = {0, -0.0f, 1, -1, 0.5f, 1.5f, 2.5f, -2.5f, 1e30f, -1e30f, 3e38f, 1e-40f, 2147483648.0f, -2147483648.0f, 9.3e18f, 0.1f, 16777216.0f};
    uint32_t bits = rnd(2) ? 0x7fc00000 : 0x7fa00000; /* a quiet NaN, a signalling one */
    float f;
    switch (rnd(8)) {
    case 0: return corner[rnd(countof(corner))];
    case 1: return rnd(2) ? __builtin_inff() : -__builtin_inff();
    case 2: bits |= rnd(2) << 31 | rnd(0x1000); memcpy(&f, &bits, 4); return f;
    case 3: return (float)(int)(rnd(2001) - 1000);
    default: return (float)((double)(int64_t)rnd64() / 9.2e18 * __builtin_ldexp(1, (int)rnd(60) - 30));
    }
}
static double rnd_f64(void)
{
    static const double corner[] = {0, -0.0, 1, -1, 0.5, 1.5, 2.5, -2.5, 1e300, -1e300, 1.7e308, 1e-310, 2147483648.0, -2147483649.0, 9.3e18, 0.1, 9007199254740992.0, 1e39, 3.5e38};
    uint64_t bits = rnd(2) ? 0x7ff8000000000000 : 0x7ff4000000000000;
    double f;
    switch (rnd(8)) {
    case 0: return corner[rnd(countof(corner))];
    case 1: return rnd(2) ? __builtin_inf() : -__builtin_inf();
    case 2: bits |= (uint64_t)rnd(2) << 63 | rnd(0x1000); memcpy(&f, &bits, 8); return f;
    case 3: return (double)(int)(rnd(2001) - 1000);
    default: return (double)(int64_t)rnd64() / 9.2e18 * __builtin_ldexp(1, (int)rnd(80) - 40);
    }
}

/* The kinds of instruction. */
enum {
    F_SZ = 1 << 0,     /* 16, 32 or 64 bits by prefix */
    F_NO16 = 1 << 1,
    F_BYTE = 1 << 2,   /* byte registers: with and without a REX prefix */
    F_MEM = 1 << 3,    /* the r/m operand is memory; F_REG: a register; neither: either */
    F_REG = 1 << 4,
    F_I8 = 1 << 5,     /* an immediate byte follows; F_IZ: 16 or 32 bits by size; F_IFULL: the operand's whole size */
    F_IZ = 1 << 6,
    F_IFULL = 1 << 7,
    F_NOMODRM = 1 << 8,
    F_OPREG = 1 << 9,  /* a register in the opcode's low three bits */
    F_64 = 1 << 10,    /* a stack instruction: 64 bits, or 16 */
    F_VEX = 1 << 11,
    F_L = 1 << 12,     /* VEX: 256 bits allowed; F_L1: required */
    F_L1 = 1 << 13,
    F_W1 = 1 << 14,    /* REX.W or VEX.W set; F_WR: either */
    F_WR = 1 << 15,
    F_V = 1 << 16,     /* VEX: vvvv is an operand */
    F_ALIGN = 1 << 17, /* memory must be aligned to the vector's size */
    F_DIV = 1 << 18,   /* often give it a dividend it can divide */
    F_STR = 1 << 19,   /* rsi and rdi point at memory, rcx is small */
    F_POPF = 1 << 20,  /* the stack's top holds flags a program may have */
    F_RBP = 1 << 21,   /* rbp points at memory */
    F_BT = 1 << 22,    /* with memory, the bit number in the register is small */
    F_F32 = 1 << 23,   /* vectors and memory hold floats; F_F64: doubles */
    F_F64 = 1 << 24,
    F_NOPE = 1 << 25,  /* MXCSR's "inexact" is not compared */
    F_LEGACY = 1 << 26, /* vector kinds: only without VEX; F_VONLY: only with */
    F_VONLY = 1 << 27,
    F_LIG = 1 << 28,   /* VEX: L is ignored, so try both */
};
#define ALLF (CF | PF | AF | ZF | SF | OF)
typedef struct {
    char name[24];
    uint8_t pfx, map, op;
    int8_t ext;
    uint32_t f, undef; /* undef: the flags not compared */
} Pat;
static Pat pats[2048];
static int npat, nint; /* nint: the kinds before it work on the general registers */
static void add(const char *name, uint8_t pfx, unsigned mapop, int ext, uint32_t f, uint32_t undef)
{
    if (npat == countof(pats)) die("too many kinds");
    Pat *p = &pats[npat++];
    snprintf(p->name, sizeof p->name, "%s", name);
    p->pfx = pfx, p->map = (uint8_t)(mapop >> 8), p->op = (uint8_t)mapop, p->ext = (int8_t)ext, p->f = f, p->undef = undef;
}
static void addf(uint8_t pfx, unsigned mapop, int ext, uint32_t f, uint32_t undef, const char *fmt, ...)
{
    char name[24];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(name, sizeof name, fmt, ap);
    va_end(ap);
    add(name, pfx, mapop, ext, f, undef);
}
/* A vector instruction, in its SSE spelling and its AVX one. v: the AVX form takes a second source in vvvv. */
static void vec(const char *name, unsigned pp, unsigned mapop, int ext, uint32_t f, bool v, bool l)
{
    static const uint8_t pfx[4] = {0, 0x66, 0xf3, 0xf2};
    if (!(f & F_VONLY)) addf(pfx[pp], mapop, ext, f & ~(uint32_t)(F_L | F_L1 | F_LIG), 0, "%s", name);
    if (!(f & F_LEGACY)) addf(pfx[pp], mapop, ext, f | F_VEX | (v ? F_V : 0) | (l ? F_L : 0), 0, "v%s", name);
}
static void patterns(void)
{
    static const char *alu[8] = {"add", "or", "adc", "sbb", "and", "sub", "xor", "cmp"}, *sh[8] = {"rol", "ror", "rcl", "rcr", "shl", "shr", "sal", "sar"};
    static const char *cc[16] = {"o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g"};
    for (unsigned k = 0; k < 8; k++) {
        addf(0, k * 8 + 0, -1, F_BYTE, 0, "%s rm8,r8", alu[k]);
        addf(0, k * 8 + 1, -1, F_SZ, 0, "%s rm,r", alu[k]);
        addf(0, k * 8 + 2, -1, F_BYTE, 0, "%s r8,rm8", alu[k]);
        addf(0, k * 8 + 3, -1, F_SZ, 0, "%s r,rm", alu[k]);
        addf(0, k * 8 + 4, -1, F_NOMODRM | F_I8, 0, "%s al,i8", alu[k]);
        addf(0, k * 8 + 5, -1, F_NOMODRM | F_SZ | F_IZ, 0, "%s ax,iz", alu[k]);
        addf(0, 0x80, (int)k, F_BYTE | F_I8, 0, "%s rm8,i8", alu[k]);
        addf(0, 0x81, (int)k, F_SZ | F_IZ, 0, "%s rm,iz", alu[k]);
        addf(0, 0x83, (int)k, F_SZ | F_I8, 0, "%s rm,i8", alu[k]);
        uint32_t rot = k < 4 ? 0 : AF; /* a shift's AF is undefined; and OF, unless it is by one */
        addf(0, 0xc0, (int)k, F_BYTE | F_I8, rot | OF, "%s rm8,i8", sh[k]);
        addf(0, 0xc1, (int)k, F_SZ | F_I8, rot | OF, "%s rm,i8", sh[k]);
        addf(0, 0xd0, (int)k, F_BYTE, rot, "%s rm8,1", sh[k]);
        addf(0, 0xd1, (int)k, F_SZ, rot, "%s rm,1", sh[k]);
        addf(0, 0xd2, (int)k, F_BYTE, rot | OF, "%s rm8,cl", sh[k]);
        addf(0, 0xd3, (int)k, F_SZ, rot | OF, "%s rm,cl", sh[k]);
    }
    for (unsigned k = 0; k < 16; k++) {
        addf(0, 0x140 + k, -1, F_SZ, 0, "cmov%s", cc[k]);
        addf(0, 0x190 + k, -1, F_BYTE, 0, "set%s", cc[k]);
    }
    add("test rm8,r8", 0, 0x84, -1, F_BYTE, 0), add("test rm,r", 0, 0x85, -1, F_SZ, 0);
    add("xchg rm8,r8", 0, 0x86, -1, F_BYTE, 0), add("xchg rm,r", 0, 0x87, -1, F_SZ, 0);
    add("mov rm8,r8", 0, 0x88, -1, F_BYTE, 0), add("mov rm,r", 0, 0x89, -1, F_SZ, 0);
    add("mov r8,rm8", 0, 0x8a, -1, F_BYTE, 0), add("mov r,rm", 0, 0x8b, -1, F_SZ, 0);
    add("lea", 0, 0x8d, -1, F_SZ | F_MEM, 0), add("movsxd", 0, 0x63, -1, F_SZ, 0);
    add("imul r,rm,iz", 0, 0x69, -1, F_SZ | F_IZ, SF | ZF | AF | PF), add("imul r,rm,i8", 0, 0x6b, -1, F_SZ | F_I8, SF | ZF | AF | PF);
    add("imul r,rm", 0, 0x1af, -1, F_SZ, SF | ZF | AF | PF);
    add("mov rm8,i8", 0, 0xc6, 0, F_BYTE | F_I8, 0), add("mov rm,iz", 0, 0xc7, 0, F_SZ | F_IZ, 0);
    add("test rm8,i8", 0, 0xf6, 0, F_BYTE | F_I8, 0), add("test rm,iz", 0, 0xf7, 0, F_SZ | F_IZ, 0);
    add("not rm8", 0, 0xf6, 2, F_BYTE, 0), add("not rm", 0, 0xf7, 2, F_SZ, 0);
    add("neg rm8", 0, 0xf6, 3, F_BYTE, 0), add("neg rm", 0, 0xf7, 3, F_SZ, 0);
    add("mul rm8", 0, 0xf6, 4, F_BYTE, SF | ZF | AF | PF), add("mul rm", 0, 0xf7, 4, F_SZ, SF | ZF | AF | PF);
    add("imul rm8", 0, 0xf6, 5, F_BYTE, SF | ZF | AF | PF), add("imul rm", 0, 0xf7, 5, F_SZ, SF | ZF | AF | PF);
    add("div rm8", 0, 0xf6, 6, F_BYTE | F_DIV, ALLF), add("div rm", 0, 0xf7, 6, F_SZ | F_DIV, ALLF);
    add("idiv rm8", 0, 0xf6, 7, F_BYTE | F_DIV, ALLF), add("idiv rm", 0, 0xf7, 7, F_SZ | F_DIV, ALLF);
    add("inc rm8", 0, 0xfe, 0, F_BYTE, 0), add("dec rm8", 0, 0xfe, 1, F_BYTE, 0);
    add("inc rm", 0, 0xff, 0, F_SZ, 0), add("dec rm", 0, 0xff, 1, F_SZ, 0);
    add("push rm", 0, 0xff, 6, F_64, 0), add("pop rm", 0, 0x8f, 0, F_64, 0);
    add("push r", 0, 0x50, -1, F_NOMODRM | F_OPREG | F_64, 0), add("pop r", 0, 0x58, -1, F_NOMODRM | F_OPREG | F_64, 0);
    add("push iz", 0, 0x68, -1, F_NOMODRM | F_64 | F_IZ, 0), add("push i8", 0, 0x6a, -1, F_NOMODRM | F_64 | F_I8, 0);
    add("pushf", 0, 0x9c, -1, F_NOMODRM | F_64, 0), add("popf", 0, 0x9d, -1, F_NOMODRM | F_64 | F_POPF, 0);
    add("leave", 0, 0xc9, -1, F_NOMODRM | F_64 | F_RBP, 0);
    add("mov r8,i8", 0, 0xb0, -1, F_NOMODRM | F_OPREG | F_BYTE | F_I8, 0), add("mov r,i", 0, 0xb8, -1, F_NOMODRM | F_OPREG | F_SZ | F_IFULL, 0);
    add("xchg ax,r", 0, 0x90, -1, F_NOMODRM | F_OPREG | F_SZ, 0);
    add("cbw", 0, 0x98, -1, F_NOMODRM | F_SZ, 0), add("cwd", 0, 0x99, -1, F_NOMODRM | F_SZ, 0);
    add("sahf", 0, 0x9e, -1, F_NOMODRM, 0), add("lahf", 0, 0x9f, -1, F_NOMODRM, 0);
    add("cmc", 0, 0xf5, -1, F_NOMODRM, 0), add("clc", 0, 0xf8, -1, F_NOMODRM, 0), add("stc", 0, 0xf9, -1, F_NOMODRM, 0);
    add("cld", 0, 0xfc, -1, F_NOMODRM, 0), add("std", 0, 0xfd, -1, F_NOMODRM, 0);
    add("test al,i8", 0, 0xa8, -1, F_NOMODRM | F_I8, 0), add("test ax,iz", 0, 0xa9, -1, F_NOMODRM | F_SZ | F_IZ, 0);
    for (unsigned k = 0; k < 3; k++) {
        static const uint8_t rep[3] = {0, 0xf3, 0xf2};
        static const char *rn[3] = {"", "rep ", "repne "};
        addf(rep[k], 0xa4, -1, F_NOMODRM | F_STR, 0, "%smovsb", rn[k]), addf(rep[k], 0xa5, -1, F_NOMODRM | F_STR | F_SZ, 0, "%smovs", rn[k]);
        addf(rep[k], 0xa6, -1, F_NOMODRM | F_STR, 0, "%scmpsb", rn[k]), addf(rep[k], 0xa7, -1, F_NOMODRM | F_STR | F_SZ, 0, "%scmps", rn[k]);
        addf(rep[k], 0xaa, -1, F_NOMODRM | F_STR, 0, "%sstosb", rn[k]), addf(rep[k], 0xab, -1, F_NOMODRM | F_STR | F_SZ, 0, "%sstos", rn[k]);
        addf(rep[k], 0xac, -1, F_NOMODRM | F_STR, 0, "%slodsb", rn[k]), addf(rep[k], 0xad, -1, F_NOMODRM | F_STR | F_SZ, 0, "%slods", rn[k]);
        addf(rep[k], 0xae, -1, F_NOMODRM | F_STR, 0, "%sscasb", rn[k]), addf(rep[k], 0xaf, -1, F_NOMODRM | F_STR | F_SZ, 0, "%sscas", rn[k]);
    }
    add("bt rm,r", 0, 0x1a3, -1, F_SZ | F_BT, OF | SF | AF | PF), add("bts rm,r", 0, 0x1ab, -1, F_SZ | F_BT, OF | SF | AF | PF);
    add("btr rm,r", 0, 0x1b3, -1, F_SZ | F_BT, OF | SF | AF | PF), add("btc rm,r", 0, 0x1bb, -1, F_SZ | F_BT, OF | SF | AF | PF);
    for (int k = 4; k < 8; k++) addf(0, 0x1ba, k, F_SZ | F_I8, OF | SF | AF | PF, "bt/%d rm,i8", k);
    add("shld i8", 0, 0x1a4, -1, F_SZ | F_NO16 | F_I8, AF | OF), add("shld cl", 0, 0x1a5, -1, F_SZ | F_NO16, AF | OF);
    add("shrd i8", 0, 0x1ac, -1, F_SZ | F_NO16 | F_I8, AF | OF), add("shrd cl", 0, 0x1ad, -1, F_SZ | F_NO16, AF | OF);
    add("cmpxchg rm8", 0, 0x1b0, -1, F_BYTE, 0), add("cmpxchg rm", 0, 0x1b1, -1, F_SZ, 0);
    add("xadd rm8", 0, 0x1c0, -1, F_BYTE, 0), add("xadd rm", 0, 0x1c1, -1, F_SZ, 0);
    add("movzx r,rm8", 0, 0x1b6, -1, F_SZ, 0), add("movzx r,rm16", 0, 0x1b7, -1, F_SZ, 0);
    add("movsx r,rm8", 0, 0x1be, -1, F_SZ, 0), add("movsx r,rm16", 0, 0x1bf, -1, F_SZ, 0);
    add("popcnt", 0xf3, 0x1b8, -1, F_SZ, 0);
    add("bsf", 0, 0x1bc, -1, F_SZ, CF | OF | SF | AF | PF), add("bsr", 0, 0x1bd, -1, F_SZ, CF | OF | SF | AF | PF);
    add("tzcnt", 0xf3, 0x1bc, -1, F_SZ, OF | SF | AF | PF), add("lzcnt", 0xf3, 0x1bd, -1, F_SZ, OF | SF | AF | PF);
    add("bswap", 0, 0x1c8, -1, F_NOMODRM | F_OPREG | F_SZ | F_NO16, 0);
    add("cmpxchg8b", 0, 0x1c7, 1, F_MEM, 0), add("cmpxchg16b", 0, 0x1c7, 1, F_MEM | F_W1 | F_ALIGN, 0);
    add("movnti", 0, 0x1c3, -1, F_MEM | F_SZ | F_NO16, 0), add("nop rm", 0, 0x11f, 0, F_SZ, 0);
    add("movbe r,m", 0, 0x2f0, -1, F_MEM | F_SZ, 0), add("movbe m,r", 0, 0x2f1, -1, F_MEM | F_SZ, 0);
    add("crc32 r,rm8", 0xf2, 0x2f0, -1, F_WR, 0), add("crc32 r,rm", 0xf2, 0x2f1, -1, F_SZ, 0);
    add("adcx", 0x66, 0x2f6, -1, F_WR, 0), add("adox", 0xf3, 0x2f6, -1, F_WR, 0);
    add("andn", 0, 0x2f2, -1, F_VEX | F_V | F_WR, AF | PF);
    add("blsr", 0, 0x2f3, 1, F_VEX | F_V | F_WR, AF | PF), add("blsmsk", 0, 0x2f3, 2, F_VEX | F_V | F_WR, AF | PF), add("blsi", 0, 0x2f3, 3, F_VEX | F_V | F_WR, AF | PF);
    add("bzhi", 0, 0x2f5, -1, F_VEX | F_V | F_WR, AF | PF), add("pdep", 0xf2, 0x2f5, -1, F_VEX | F_V | F_WR, 0), add("pext", 0xf3, 0x2f5, -1, F_VEX | F_V | F_WR, 0);
    add("mulx", 0xf2, 0x2f6, -1, F_VEX | F_V | F_WR, 0), add("bextr", 0, 0x2f7, -1, F_VEX | F_V | F_WR, SF | AF | PF);
    add("shlx", 0x66, 0x2f7, -1, F_VEX | F_V | F_WR, 0), add("sarx", 0xf3, 0x2f7, -1, F_VEX | F_V | F_WR, 0), add("shrx", 0xf2, 0x2f7, -1, F_VEX | F_V | F_WR, 0);
    add("rorx", 0xf2, 0x3f0, -1, F_VEX | F_WR | F_I8, 0);
    nint = npat;

    /* vectors: moves */
    vec("movups", 0, 0x110, -1, 0, false, true), vec("movupd", 1, 0x110, -1, 0, false, true);
    vec("movups st", 0, 0x111, -1, 0, false, true), vec("movupd st", 1, 0x111, -1, 0, false, true);
    vec("movss m", 2, 0x110, -1, F_MEM | F_LIG, false, false), vec("movsd m", 3, 0x110, -1, F_MEM | F_LIG, false, false);
    vec("movss r", 2, 0x110, -1, F_REG | F_LIG, true, false), vec("movsd r", 3, 0x110, -1, F_REG | F_LIG, true, false);
    vec("movss st m", 2, 0x111, -1, F_MEM | F_LIG, false, false), vec("movsd st m", 3, 0x111, -1, F_MEM | F_LIG, false, false);
    vec("movss st r", 2, 0x111, -1, F_REG | F_LIG, true, false), vec("movsd st r", 3, 0x111, -1, F_REG | F_LIG, true, false);
    vec("movlps", 0, 0x112, -1, F_MEM, true, false), vec("movhlps", 0, 0x112, -1, F_REG, true, false), vec("movlpd", 1, 0x112, -1, F_MEM, true, false);
    vec("movhps", 0, 0x116, -1, F_MEM, true, false), vec("movlhps", 0, 0x116, -1, F_REG, true, false), vec("movhpd", 1, 0x116, -1, F_MEM, true, false);
    vec("movlps st", 0, 0x113, -1, F_MEM, false, false), vec("movlpd st", 1, 0x113, -1, F_MEM, false, false);
    vec("movhps st", 0, 0x117, -1, F_MEM, false, false), vec("movhpd st", 1, 0x117, -1, F_MEM, false, false);
    vec("movddup", 3, 0x112, -1, 0, false, true), vec("movsldup", 2, 0x112, -1, F_ALIGN, false, true), vec("movshdup", 2, 0x116, -1, F_ALIGN, false, true);
    vec("unpcklps", 0, 0x114, -1, F_ALIGN, true, true), vec("unpcklpd", 1, 0x114, -1, F_ALIGN, true, true);
    vec("unpckhps", 0, 0x115, -1, F_ALIGN, true, true), vec("unpckhpd", 1, 0x115, -1, F_ALIGN, true, true);
    vec("movaps", 0, 0x128, -1, F_ALIGN, false, true), vec("movapd", 1, 0x128, -1, F_ALIGN, false, true);
    vec("movaps st", 0, 0x129, -1, F_ALIGN, false, true), vec("movapd st", 1, 0x129, -1, F_ALIGN, false, true);
    vec("movntps", 0, 0x12b, -1, F_MEM | F_ALIGN, false, true), vec("movntpd", 1, 0x12b, -1, F_MEM | F_ALIGN, false, true);
    vec("movdqa", 1, 0x16f, -1, F_ALIGN, false, true), vec("movdqu", 2, 0x16f, -1, 0, false, true);
    vec("movdqa st", 1, 0x17f, -1, F_ALIGN, false, true), vec("movdqu st", 2, 0x17f, -1, 0, false, true);
    vec("movntdq", 1, 0x1e7, -1, F_MEM | F_ALIGN, false, true), vec("movntdqa", 1, 0x22a, -1, F_MEM | F_ALIGN, false, true), vec("lddqu", 3, 0x1f0, -1, F_MEM, false, true);
    vec("movd x,rm", 1, 0x16e, -1, F_WR, false, false), vec("movd rm,x", 1, 0x17e, -1, F_WR, false, false);
    vec("movq x,xm", 2, 0x17e, -1, 0, false, false), vec("movq xm,x", 1, 0x1d6, -1, 0, false, false);
    vec("movmskps", 0, 0x150, -1, F_REG, false, true), vec("movmskpd", 1, 0x150, -1, F_REG, false, true), vec("pmovmskb", 1, 0x1d7, -1, F_REG, false, true);
    /* floating point */
    for (unsigned pp = 0; pp < 4; pp++) {
        static const char *suf[4] = {"ps", "pd", "ss", "sd"};
        static const struct { const char *name; unsigned op; } ar[] = {{"add", 0x158}, {"mul", 0x159}, {"sub", 0x15c}, {"min", 0x15d}, {"div", 0x15e}, {"max", 0x15f}};
        uint32_t f = (pp & 1 ? F_F64 : F_F32) | (pp < 2 ? F_ALIGN : F_LIG);
        char name[24];
        for (unsigned k = 0; k < countof(ar); k++) snprintf(name, sizeof name, "%s%s", ar[k].name, suf[pp]), vec(name, pp, ar[k].op, -1, f, true, pp < 2);
        snprintf(name, sizeof name, "sqrt%s", suf[pp]), vec(name, pp, 0x151, -1, f, pp >= 2, pp < 2);
        snprintf(name, sizeof name, "cmp%s", suf[pp]), vec(name, pp, 0x1c2, -1, f | F_I8, true, pp < 2);
        if (pp >= 2) continue;
        static const char *bit[4] = {"and", "andn", "or", "xor"};
        for (unsigned k = 0; k < 4; k++) snprintf(name, sizeof name, "%s%s", bit[k], suf[pp]), vec(name, pp, 0x154 + k, -1, F_ALIGN, true, true);
        snprintf(name, sizeof name, "ucomis%c", pp ? 'd' : 's'), vec(name, pp, 0x12e, -1, f | F_LIG, false, false);
        snprintf(name, sizeof name, "comis%c", pp ? 'd' : 's'), vec(name, pp, 0x12f, -1, f | F_LIG, false, false);
        snprintf(name, sizeof name, "shuf%s", suf[pp]), vec(name, pp, 0x1c6, -1, F_ALIGN | F_I8, true, true);
    }
    vec("cvtsi2ss", 2, 0x12a, -1, F_WR | F_LIG, true, false), vec("cvtsi2sd", 3, 0x12a, -1, F_WR | F_LIG, true, false);
    vec("cvttss2si", 2, 0x12c, -1, F_WR | F_F32 | F_LIG, false, false), vec("cvttsd2si", 3, 0x12c, -1, F_WR | F_F64 | F_LIG, false, false);
    vec("cvtss2si", 2, 0x12d, -1, F_WR | F_F32 | F_LIG, false, false), vec("cvtsd2si", 3, 0x12d, -1, F_WR | F_F64 | F_LIG, false, false);
    vec("cvtps2pd", 0, 0x15a, -1, F_F32, false, true), vec("cvtpd2ps", 1, 0x15a, -1, F_F64 | F_ALIGN, false, true);
    vec("cvtss2sd", 2, 0x15a, -1, F_F32 | F_LIG, true, false), vec("cvtsd2ss", 3, 0x15a, -1, F_F64 | F_LIG, true, false);
    vec("cvtdq2ps", 0, 0x15b, -1, F_ALIGN, false, true), vec("cvtps2dq", 1, 0x15b, -1, F_F32 | F_ALIGN, false, true), vec("cvttps2dq", 2, 0x15b, -1, F_F32 | F_ALIGN, false, true);
    vec("cvttpd2dq", 1, 0x1e6, -1, F_F64 | F_ALIGN, false, true), vec("cvtdq2pd", 2, 0x1e6, -1, 0, false, true), vec("cvtpd2dq", 3, 0x1e6, -1, F_F64 | F_ALIGN, false, true);
    vec("roundps", 1, 0x308, -1, F_F32 | F_ALIGN | F_I8 | F_NOPE, false, true), vec("roundpd", 1, 0x309, -1, F_F64 | F_ALIGN | F_I8 | F_NOPE, false, true);
    vec("roundss", 1, 0x30a, -1, F_F32 | F_I8 | F_NOPE | F_LIG, true, false), vec("roundsd", 1, 0x30b, -1, F_F64 | F_I8 | F_NOPE | F_LIG, true, false);
    /* integers */
    static const struct { const char *name; unsigned op; } bin[] = {
        {"punpcklbw", 0x160}, {"punpcklwd", 0x161}, {"punpckldq", 0x162}, {"packsswb", 0x163}, {"pcmpgtb", 0x164}, {"pcmpgtw", 0x165}, {"pcmpgtd", 0x166},
        {"packuswb", 0x167}, {"punpckhbw", 0x168}, {"punpckhwd", 0x169}, {"punpckhdq", 0x16a}, {"packssdw", 0x16b}, {"punpcklqdq", 0x16c}, {"punpckhqdq", 0x16d},
        {"pcmpeqb", 0x174}, {"pcmpeqw", 0x175}, {"pcmpeqd", 0x176}, {"psrlw", 0x1d1}, {"psrld", 0x1d2}, {"psrlq", 0x1d3}, {"paddq", 0x1d4}, {"pmullw", 0x1d5},
        {"psubusb", 0x1d8}, {"psubusw", 0x1d9}, {"pminub", 0x1da}, {"pand", 0x1db}, {"paddusb", 0x1dc}, {"paddusw", 0x1dd}, {"pmaxub", 0x1de}, {"pandn", 0x1df},
        {"pavgb", 0x1e0}, {"psraw", 0x1e1}, {"psrad", 0x1e2}, {"pavgw", 0x1e3}, {"pmulhuw", 0x1e4}, {"pmulhw", 0x1e5}, {"psubsb", 0x1e8}, {"psubsw", 0x1e9},
        {"pminsw", 0x1ea}, {"por", 0x1eb}, {"paddsb", 0x1ec}, {"paddsw", 0x1ed}, {"pmaxsw", 0x1ee}, {"pxor", 0x1ef}, {"psllw", 0x1f1}, {"pslld", 0x1f2},
        {"psllq", 0x1f3}, {"pmuludq", 0x1f4}, {"pmaddwd", 0x1f5}, {"psadbw", 0x1f6}, {"psubb", 0x1f8}, {"psubw", 0x1f9}, {"psubd", 0x1fa}, {"psubq", 0x1fb},
        {"paddb", 0x1fc}, {"paddw", 0x1fd}, {"paddd", 0x1fe}, {"pshufb", 0x200}, {"pmaddubsw", 0x204}, {"psignb", 0x208}, {"psignw", 0x209}, {"psignd", 0x20a},
        {"pmulhrsw", 0x20b}, {"pmuldq", 0x228}, {"pcmpeqq", 0x229}, {"packusdw", 0x22b}, {"pcmpgtq", 0x237}, {"pminsb", 0x238}, {"pminsd", 0x239},
        {"pminuw", 0x23a}, {"pminud", 0x23b}, {"pmaxsb", 0x23c}, {"pmaxsd", 0x23d}, {"pmaxuw", 0x23e}, {"pmaxud", 0x23f}, {"pmulld", 0x240}};
    for (unsigned k = 0; k < countof(bin); k++) vec(bin[k].name, 1, bin[k].op, -1, F_ALIGN, true, true);
    vec("pabsb", 1, 0x21c, -1, F_ALIGN, false, true), vec("pabsw", 1, 0x21d, -1, F_ALIGN, false, true), vec("pabsd", 1, 0x21e, -1, F_ALIGN, false, true);
    vec("ptest", 1, 0x217, -1, F_ALIGN, false, true);
    for (unsigned k = 0; k < 6; k++) {
        static const char *mv[6] = {"bw", "bd", "bq", "wd", "wq", "dq"};
        char name[24];
        snprintf(name, sizeof name, "pmovsx%s", mv[k]), vec(name, 1, 0x220 + k, -1, 0, false, true);
        snprintf(name, sizeof name, "pmovzx%s", mv[k]), vec(name, 1, 0x230 + k, -1, 0, false, true);
    }
    vec("pshufd", 1, 0x170, -1, F_ALIGN | F_I8, false, true), vec("pshufhw", 2, 0x170, -1, F_ALIGN | F_I8, false, true), vec("pshuflw", 3, 0x170, -1, F_ALIGN | F_I8, false, true);
    for (unsigned k = 0; k < 8; k++) {
        static const struct { const char *name; unsigned op; int ext; } s[8] = {{"psrlw i", 0x171, 2}, {"psraw i", 0x171, 4}, {"psllw i", 0x171, 6}, {"psrld i", 0x172, 2},
                                                                                {"psrad i", 0x172, 4}, {"pslld i", 0x172, 6}, {"psrlq i", 0x173, 2}, {"psllq i", 0x173, 6}};
        vec(s[k].name, 1, s[k].op, s[k].ext, F_REG | F_I8, true, true);
    }
    vec("psrldq", 1, 0x173, 3, F_REG | F_I8, true, true), vec("pslldq", 1, 0x173, 7, F_REG | F_I8, true, true);
    vec("pinsrw", 1, 0x1c4, -1, F_I8, true, false), vec("pextrw r", 1, 0x1c5, -1, F_REG | F_I8, false, false);
    vec("pinsrb", 1, 0x320, -1, F_I8, true, false), vec("pinsrd", 1, 0x322, -1, F_I8 | F_WR, true, false), vec("insertps", 1, 0x321, -1, F_I8, true, false);
    vec("pextrb", 1, 0x314, -1, F_I8, false, false), vec("pextrw", 1, 0x315, -1, F_I8, false, false), vec("pextrd", 1, 0x316, -1, F_I8 | F_WR, false, false);
    vec("extractps", 1, 0x317, -1, F_I8, false, false);
    vec("blendps", 1, 0x30c, -1, F_ALIGN | F_I8, true, true), vec("blendpd", 1, 0x30d, -1, F_ALIGN | F_I8, true, true), vec("pblendw", 1, 0x30e, -1, F_ALIGN | F_I8, true, true);
    vec("palignr", 1, 0x30f, -1, F_ALIGN | F_I8, true, true);
    vec("pblendvb", 1, 0x210, -1, F_ALIGN | F_LEGACY, false, false), vec("blendvps", 1, 0x214, -1, F_ALIGN | F_LEGACY, false, false), vec("blendvpd", 1, 0x215, -1, F_ALIGN | F_LEGACY, false, false);
    vec("pcmpestrm", 1, 0x360, -1, F_I8 | F_WR, false, false), vec("pcmpestri", 1, 0x361, -1, F_I8 | F_WR, false, false);
    vec("pcmpistrm", 1, 0x362, -1, F_I8, false, false), vec("pcmpistri", 1, 0x363, -1, F_I8, false, false);
    /* AVX and AVX2 only */
    vec("blendvps", 1, 0x34a, -1, F_VONLY | F_I8, true, true), vec("blendvpd", 1, 0x34b, -1, F_VONLY | F_I8, true, true), vec("pblendvb", 1, 0x34c, -1, F_VONLY | F_I8, true, true);
    vec("permilps", 1, 0x20c, -1, F_VONLY, true, true), vec("permilpd", 1, 0x20d, -1, F_VONLY, true, true);
    vec("permilps i", 1, 0x304, -1, F_VONLY | F_I8, false, true), vec("permilpd i", 1, 0x305, -1, F_VONLY | F_I8, false, true);
    vec("broadcastss", 1, 0x218, -1, F_VONLY, false, true), vec("broadcastsd", 1, 0x219, -1, F_VONLY | F_L1, false, true);
    vec("broadcastf128", 1, 0x21a, -1, F_VONLY | F_L1 | F_MEM, false, true), vec("broadcasti128", 1, 0x25a, -1, F_VONLY | F_L1 | F_MEM, false, true);
    vec("pbroadcastb", 1, 0x278, -1, F_VONLY, false, true), vec("pbroadcastw", 1, 0x279, -1, F_VONLY, false, true);
    vec("pbroadcastd", 1, 0x258, -1, F_VONLY, false, true), vec("pbroadcastq", 1, 0x259, -1, F_VONLY, false, true);
    vec("permps", 1, 0x216, -1, F_VONLY | F_L1, true, true), vec("permd", 1, 0x236, -1, F_VONLY | F_L1, true, true);
    vec("permq", 1, 0x300, -1, F_VONLY | F_L1 | F_W1 | F_I8, false, true), vec("permpd", 1, 0x301, -1, F_VONLY | F_L1 | F_W1 | F_I8, false, true);
    vec("pblendd", 1, 0x302, -1, F_VONLY | F_I8, true, true);
    vec("perm2f128", 1, 0x306, -1, F_VONLY | F_L1 | F_I8, true, true), vec("perm2i128", 1, 0x346, -1, F_VONLY | F_L1 | F_I8, true, true);
    vec("insertf128", 1, 0x318, -1, F_VONLY | F_L1 | F_I8, true, true), vec("inserti128", 1, 0x338, -1, F_VONLY | F_L1 | F_I8, true, true);
    vec("extractf128", 1, 0x319, -1, F_VONLY | F_L1 | F_I8, false, true), vec("extracti128", 1, 0x339, -1, F_VONLY | F_L1 | F_I8, false, true);
    vec("psrlvd", 1, 0x245, -1, F_VONLY | F_WR, true, true), vec("psravd", 1, 0x246, -1, F_VONLY, true, true), vec("psllvd", 1, 0x247, -1, F_VONLY | F_WR, true, true);
    vec("cvtph2ps", 1, 0x213, -1, F_VONLY, false, true), vec("cvtps2ph", 1, 0x31d, -1, F_VONLY | F_I8 | F_F32, false, true);
    for (unsigned op = 0x296; op <= 0x2bf; op++) {
        if ((op & 15) < 6) continue;
        char name[24];
        bool scalar = (op & 15) >= 8 && (op & 1);
        snprintf(name, sizeof name, "fma %x s", op & 0xff), vec(name, 1, op, -1, F_VONLY | F_F32 | (scalar ? F_LIG : 0), true, !scalar);
        snprintf(name, sizeof name, "fma %x d", op & 0xff), vec(name, 1, op, -1, F_VONLY | F_F64 | F_W1 | (scalar ? F_LIG : 0), true, !scalar);
    }
    add("vzeroupper", 0, 0x177, -1, F_VEX | F_NOMODRM, 0), add("vzeroall", 0, 0x177, -1, F_VEX | F_NOMODRM | F_L1, 0);
    add("ldmxcsr", 0, 0x1ae, 2, F_MEM, 0), add("stmxcsr", 0, 0x1ae, 3, F_MEM, 0);
}

/* One instruction of kind p into code; the registers it will find its memory through are set in s. Returns its length. */
static int osz_last, base_last;
static int emit(const Pat *p, uint8_t *code, State *s)
{
    int n = 0, osz = 4, reg = (int)rnd(16), rm = (int)rnd(16), idx = (int)rnd(16), vv = (int)rnd(16), l = 0, base = -1;
    bool w = false, p66 = false, mem = p->f & F_MEM ? true : p->f & F_REG ? false : rnd(2);
    uint8_t body[16];
    int nb = 0, rip_at = -1;
    if (p->f & F_SZ) {
        unsigned k = rnd(3);
        if (k == 0 && !(p->f & F_NO16)) p66 = true, osz = 2;
        if (k == 1) w = true, osz = 8;
    }
    if (p->f & F_64) osz = 8, p66 = !(p->f & F_NO16) && !rnd(4), osz = p66 ? 2 : 8;
    if (p->f & F_W1) w = true;
    if (p->f & F_WR) w = rnd(2);
    if (p->f & (F_L | F_LIG)) l = (int)rnd(2);
    if (p->f & F_L1) l = 1;
    if (p->ext >= 0) reg = p->ext;
    if (p->f & F_OPREG) rm = (int)rnd(16), reg = 0, idx = 0;
    if (p->f & F_NOMODRM) {
        if (!(p->f & F_OPREG)) reg = rm = 0;
        idx = 0;
    } else if (!mem) {
        body[nb++] = (uint8_t)(0xc0 | (reg & 7) << 3 | (rm & 7));
        idx = 0;
    } else {
        int32_t disp = p->f & F_ALIGN ? (int32_t)(rnd(8) * 32) - 128 : (int32_t)rnd(256) - 128;
        switch (rnd(4)) {
        case 0: /* [base] */
            while ((rm & 7) == 4 || (rm & 7) == 5) rm = (int)rnd(16);
            body[nb++] = (uint8_t)((reg & 7) << 3 | (rm & 7)), base = rm, idx = 0;
            break;
        case 1: /* [base + disp8] */
            while ((rm & 7) == 4) rm = (int)rnd(16);
            body[nb++] = (uint8_t)(0x40 | (reg & 7) << 3 | (rm & 7)), body[nb++] = (uint8_t)disp, base = rm, idx = 0;
            break;
        case 2: /* [base + index * scale + disp8] */
            while (idx == 4 || idx == rm || rm == 4) idx = (int)rnd(16), rm = (int)rnd(16);
            body[nb++] = (uint8_t)(0x44 | (reg & 7) << 3);
            unsigned scale = p->f & F_ALIGN ? 0 : rnd(4);
            body[nb++] = (uint8_t)(scale << 6 | (idx & 7) << 3 | (rm & 7)), body[nb++] = (uint8_t)disp, base = rm;
            s->gpr[idx] = p->f & F_ALIGN ? rnd(4) * 32 : rnd(32);
            break;
        default: /* [rip + disp32]: filled in once the length is known */
            body[nb++] = (uint8_t)((reg & 7) << 3 | 5), rip_at = nb, nb += 4, rm = idx = 0;
        }
        if (base >= 0) s->gpr[base] = MID + (uint64_t)(rnd(17) * 64) - 512;
    }
    if (p->f & F_VEX) {
        static const uint8_t pp[256] = {[0x66] = 1, [0xf3] = 2, [0xf2] = 3};
        code[n++] = 0xc4;
        code[n++] = (uint8_t)((~reg >> 3 & 1) << 7 | (~idx >> 3 & 1) << 6 | (~rm >> 3 & 1) << 5 | p->map);
        code[n++] = (uint8_t)(w << 7 | (p->f & F_V ? ~vv & 15 : 15) << 3 | l << 2 | pp[p->pfx]);
    } else {
        if (p66 && p->pfx != 0x66) code[n++] = 0x66;
        if (p->pfx) code[n++] = p->pfx;
        uint8_t rex = (uint8_t)(0x40 | w << 3 | (reg >> 3) << 2 | (idx >> 3) << 1 | rm >> 3);
        if (rex != 0x40 || ((p->f & F_BYTE) && rnd(2))) code[n++] = rex;
        if (p->map) code[n++] = 0x0f;
        if (p->map == 2) code[n++] = 0x38;
        if (p->map == 3) code[n++] = 0x3a;
    }
    code[n++] = (uint8_t)(p->op | (p->f & F_OPREG ? rm & 7 : 0));
    int body_at = n;
    memcpy(code + n, body, (size_t)nb), n += nb;
    int ni = p->f & F_I8 ? 1 : p->f & F_IZ ? (osz == 2 ? 2 : 4) : p->f & F_IFULL ? osz : 0;
    for (int i = 0; i < ni; i++) code[n++] = (uint8_t)rnd(256);
    if (rip_at >= 0) {
        int32_t rel = (int32_t)(MID + (p->f & F_ALIGN ? rnd(8) * 32 : rnd(256)) - (CODE + (unsigned)n));
        memcpy(code + body_at + rip_at, &rel, 4);
    }
    osz_last = osz, base_last = base;
    /* what the kind wants of the registers */
    if (p->f & F_DIV && rnd(4)) {
        bool sign = p->ext == 7;
        if (p->f & F_BYTE) s->gpr[0] = (s->gpr[0] & ~0xff00ull) | (sign && (s->gpr[0] & 0x80) ? 0xff00 : 0);
        else s->gpr[2] = sign && (s->gpr[0] >> (osz * 8 - 1) & 1) ? ~0ull : 0;
    }
    if (p->f & F_STR) s->gpr[6] = MID + rnd(64) - 32, s->gpr[7] = MID + 0x400 + rnd(64) - 32, s->gpr[1] = rnd(4) ? rnd(40) : 0;
    if (p->f & F_RBP) s->gpr[5] = MID + rnd(16) * 8;
    if ((p->f & F_BT) && mem && reg != base && !(rip_at < 0 && reg == idx && idx)) s->gpr[reg] = rnd(4) ? rnd(256) : (uint64_t)-(int64_t)rnd(256);
    return n;
}

static Cpu cpu;
static uint8_t *native_data, *guest_data, *guest_code, pool[3][DATA_SIZE], guest_first[DATA_SIZE];
static sigjmp_buf back;
static volatile int trap;
static void on_fault(int, siginfo_t *, void *arg)
{
    static const int order[16] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
    ucontext_t *u = arg;
    for (int i = 0; i < 16; i++) nat.gpr[i] = (uint64_t)u->uc_mcontext.gregs[order[i]];
    nat.rflags = (uint64_t)u->uc_mcontext.gregs[REG_EFL];
    trap = (int)u->uc_mcontext.gregs[REG_TRAPNO];
    siglongjmp(back, 1);
}
static void setup(void)
{
    static uint8_t altstack[65536];
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack};
    struct sigaction sa = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigaltstack(&ss, nullptr);
    static const int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (unsigned i = 0; i < countof(sigs); i++) sigaction(sigs[i], &sa, nullptr);
    uint8_t *code = mmap((void *)CODE, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    native_data = mmap((void *)DATA, DATA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    ram_low = 16 * MiB;
    ram = mmap(nullptr, ram_low, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code != (void *)CODE || native_data != (void *)DATA || ram == MAP_FAILED) die("no memory where the test wants it");
    /* the guest's page tables: the same two addresses, on its own memory */
    uint64_t *pml4 = (uint64_t *)(ram + 0x1000), *pdpt = (uint64_t *)(ram + 0x2000), *pd = (uint64_t *)(ram + 0x3000);
    uint64_t *pt_code = (uint64_t *)(ram + 0x4000), *pt_data = (uint64_t *)(ram + 0x5000);
    pml4[0] = 0x2000 | 7, pdpt[0] = 0x3000 | 7, pd[CODE >> 21 & 0x1ff] = 0x4000 | 7, pd[DATA >> 21 & 0x1ff] = 0x5000 | 7;
    pt_code[0] = 0x100000 | 7;
    for (unsigned i = 0; i < DATA_SIZE / PAGE; i++) pt_data[i] = (0x200000 + i * PAGE) | 7 | 1ull << 63;
    guest_code = ram + 0x100000, guest_data = ram + 0x200000;
    cpu.bare = true;
    cpu_reset(&cpu);
    cpu.mode = 64, cpu.cr0 = 0x80050033, cpu.cr3 = 0x1000, cpu.cr4 = 0x20 | 1 << 9 | 1 << 10 | 1 << 18, cpu.efer = 0xd01, cpu.xcr0 = 7;
    cpu.cpl = 3, cpu.user = true;
    cpu.seg[CS] = (Seg){.sel = 0x33, .attr = 0xa0fb}, cpu.seg[SS] = (Seg){.sel = 0x2b, .attr = 0xc0f3};
    for (unsigned i = 0; i < DATA_SIZE; i++) pool[0][i] = (uint8_t)rnd(256);
    for (unsigned i = 0; i < DATA_SIZE / 4; i++) {
        float f = rnd_f32();
        memcpy(pool[1] + 4 * i, &f, 4);
    }
    for (unsigned i = 0; i < DATA_SIZE / 8; i++) {
        double f = rnd_f64();
        memcpy(pool[2] + 8 * i, &f, 8);
    }
}

static bool with_jit;
static long translated;     /* -jit: rounds in which the translator's code ran the instruction, not the interpreter */
static int failures, shown; /* shown: of the kind being tried */
static long faulted;                                              /* rounds that ended in the same fault on both */
static void report(const Pat *p, const uint8_t *code, int n, const State *before, const char *fmt, ...)
{
    va_list ap;
    failures++;
    if (++shown > 3) return;
    printf("FAIL %s:", p->name);
    for (int i = 0; i < n; i++) printf(" %02x", code[i]);
    printf("\n  ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n  before: rax %llx rcx %llx rdx %llx rbx %llx rflags %llx mxcsr %x\n", (unsigned long long)before->gpr[0], (unsigned long long)before->gpr[1],
           (unsigned long long)before->gpr[2], (unsigned long long)before->gpr[3], (unsigned long long)before->rflags, before->mxcsr);
}
static const char *regname[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
static bool one(const Pat *p)
{
    State s;
    uint8_t code[32];
    const uint8_t *fill = pool[p->f & F_F32 ? 1 : p->f & F_F64 ? 2 : 0];
    for (int i = 0; i < 16; i++) s.gpr[i] = rnd_reg();
    s.gpr[4] = STACK;
    s.rflags = 0x202 | (rnd64() & (ALLF | DF));
    s.mxcsr = 0x1f80 | (uint32_t)(rnd(3) ? 0 : rnd(4) << 13) | (rnd(4) ? 0 : 0x40) | (rnd(4) ? 0 : 0x8000); /* rounding; tiny numbers are zero, as operands or as results */
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 4; j++) {
            uint64_t v = rnd(8) ? rnd64() : rnd_reg();
            double d = rnd_f64();
            float f[2] = {rnd_f32(), rnd_f32()};
            memcpy(s.ymm[i] + 8 * j, p->f & F_F32 ? (void *)f : p->f & F_F64 ? (void *)&d : (void *)&v, 8);
        }
    int n = emit(p, code, &s);
    unsigned off = (unsigned)rnd(DATA_SIZE / 64) * 64; /* a different stretch of the pool each time */
    for (unsigned i = 0; i < DATA_SIZE; i++) native_data[i] = fill[(i + off) % DATA_SIZE];
    if (p->f & F_POPF) {
        uint64_t fl = 0x202 | (rnd64() & (ALLF | DF));
        memcpy(native_data + (STACK - DATA), &fl, 8);
    }
    if (!strncmp(p->name, "ldmxcsr", 7) || !strncmp(p->name, "vldmxcsr", 8)) return true; /* any bits at all: tried below with fair ones instead */
    memcpy(guest_data, native_data, DATA_SIZE), memcpy(guest_first, native_data, DATA_SIZE);
    memcpy((void *)CODE, code, (size_t)n);
    memcpy((uint8_t *)CODE + n, "\xff\x25\0\0\0\0", 6);
    uint64_t home = (uint64_t)native_back;
    memcpy((uint8_t *)CODE + n + 6, &home, 8);
    memcpy(guest_code, (void *)CODE, 32);
    if (with_jit) jit_wrote(guest_code, 32);

    nat = s, trap = -1;
    if (!sigsetjmp(back, 0)) native_run();
    else __asm__ volatile("ldmxcsr mxcsr_host(%rip)\n\tvzeroupper");

    int got = -1;
    for (int pass = 0; pass < 1 + with_jit; pass++) { /* with the translator twice: the second time the interpreter's tables are full, and none of it is the interpreter's */
        static Cpu was;
        if (pass) memcpy(&cpu, &was, offsetof(Cpu, apic)), memcpy(guest_data, guest_first, DATA_SIZE);
        else memcpy(&was, &cpu, offsetof(Cpu, apic));
        memcpy(cpu.r, s.gpr, sizeof s.gpr);
        cpu.rip = CODE, cpu.rflags = s.rflags, cpu.mxcsr = s.mxcsr;
        memcpy(cpu.v, s.ymm, sizeof s.ymm);
        got = -1;
        uint64_t before = jit_count();
        /* (with the translator two at a time: its block is the instruction and the jump after it, and it starts none it may not finish) */
        for (int step = 0; step < 4096 && got < 0 && cpu.rip == CODE; step++) got = cpu_run(&cpu, 1 + with_jit);
        if (pass) translated += jit_count() - before >= 2; /* (one is the jump alone, after the interpreter did the instruction) */
    }
    if (got == 0x100) {
        report(p, code, n, &s, "the interpreter does not have it");
        return false;
    }
    if (got != trap && !((got == XGP || got == XSS) && (trap == XGP || trap == XSS))) {
        report(p, code, n, &s, "the processor %s (%d), the interpreter %s (%d)", trap < 0 ? "ran it" : "faulted", trap, got < 0 ? "ran it" : "faulted", got);
        return false;
    }
    for (int i = 0; i < 16; i++)
        if (cpu.r[i] != nat.gpr[i]) {
            report(p, code, n, &s, "%s: the processor %llx, the interpreter %llx", regname[i], (unsigned long long)nat.gpr[i], (unsigned long long)cpu.r[i]);
            return false;
        }
    uint64_t fmask = (ALLF | DF) & ~(uint64_t)p->undef;
    if ((cpu.rflags ^ nat.rflags) & fmask) {
        report(p, code, n, &s, "flags: the processor %llx, the interpreter %llx (of %llx)", (unsigned long long)(nat.rflags & fmask), (unsigned long long)(cpu.rflags & fmask),
               (unsigned long long)fmask);
        return false;
    }
    if (memcmp(guest_data, native_data, DATA_SIZE)) {
        unsigned at = 0;
        while (guest_data[at] == native_data[at]) at++;
        report(p, code, n, &s, "memory at %llx: the processor %02x, the interpreter %02x", (unsigned long long)(DATA + at), native_data[at], guest_data[at]);
        return false;
    }
    if (trap >= 0) return faulted++, true; /* a fault: the vector registers were not read back */
    uint32_t mmask = 0xffff & ~(2u | (p->f & F_NOPE ? 0x20u : 0));
    if ((cpu.mxcsr ^ nat.mxcsr) & mmask) {
        report(p, code, n, &s, "mxcsr: the processor %x, the interpreter %x", nat.mxcsr & mmask, cpu.mxcsr & mmask);
        return false;
    }
    for (int i = 0; i < 16; i++)
        if (memcmp(cpu.v[i].b, nat.ymm[i], 32)) {
            char a[80], b[80];
            for (int j = 0; j < 32; j++) sprintf(a + 2 * j, "%02x", nat.ymm[i][31 - j]), sprintf(b + 2 * j, "%02x", cpu.v[i].b[31 - j]);
            report(p, code, n, &s, "ymm%d: the processor\n    %s, the interpreter\n    %s", i, a, b);
            return false;
        }
    return true;
}

/* The translator against the interpreter alone. A stretch of several instructions, most of them of the kinds compiled
   code is made of, with jumps and calls over some of them and jumps back (the jumps by the flags), is run three times
   from one start: by the interpreter, then twice with the translator in front of it, which the second time finds its
   translations made and the interpreter's tables full. Each runs until it faults (the stretch ends in a jump to
   nowhere) or has run BUDGET instructions, as a loop in it may. The registers, the flags, memory, the fault and the
   number of instructions it took must come out the same. */
enum { BUDGET = 700 };
static long seq_skipped, seq_len;
static int seq_run(const Cpu *start, const uint8_t *data, bool jit, int64_t *took)
{
    uint8_t *map = jit_code;
    memcpy(&cpu, start, offsetof(Cpu, apic));
    memcpy(guest_data, data, DATA_SIZE);
    if (!jit) jit_code = nullptr;
    int got = cpu_run(&cpu, BUDGET);
    jit_code = map;
    *took = BUDGET - cpu.left;
    return got;
}
static bool seq(long round)
{
    static uint8_t data[DATA_SIZE], data_ref[DATA_SIZE], code[PAGE];
    static Cpu start, ref;
    State s;
    uint8_t item[16][32];
    int len[16], kind[16], at[17], k = 2 + (int)rnd(14), n = 0;
    for (int i = 0; i < 16; i++) s.gpr[i] = rnd_reg();
    s.gpr[4] = STACK;
    s.rflags = 0x202 | (rnd64() & (ALLF | DF));
    s.mxcsr = 0x1f80;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 4; j++) {
            uint64_t v = rnd64();
            memcpy(s.ymm[i] + 8 * j, &v, 8);
        }
    for (int i = 0; i < k; i++) {
        unsigned w = (unsigned)rnd(24);
        kind[i] = w < 4 ? 1 : w == 4 ? 2 : 0;
        if (w < 3 && !rnd(4)) kind[i] = 3;                            /* ... back, to here or up to three before */
        if (w < 3) item[i][0] = (uint8_t)(0x70 | rnd(16)), len[i] = 2; /* jcc */
        else if (w == 3) item[i][0] = 0xeb, len[i] = 2;                /* jmp */
        else if (w == 4) item[i][0] = 0xe8, len[i] = 5;                /* call */
        else if (w == 5) item[i][0] = 0xc3, len[i] = 1;                /* ret, to wherever the stack says */
        else len[i] = emit(&pats[w < 22 ? rnd((unsigned)nint) : rnd((unsigned)npat)], item[i], &s);
    }
    for (int i = 0; i < k; i++) at[i] = n, n += len[i];
    at[k] = n;
    memset(code, 0, sizeof code);
    for (int i = 0; i < k; i++) {
        int to = kind[i] == 3 ? i - (int)rnd(4) : i + 1 + (int)rnd(3);
        int32_t rel = at[to > k ? k : to < 0 ? 0 : to] - at[i + 1];
        if (kind[i] == 1 || kind[i] == 3) item[i][1] = (uint8_t)rel;
        if (kind[i] == 2) memcpy(item[i] + 1, &rel, 4);
        memcpy(code + at[i], item[i], (size_t)len[i]);
    }
    memcpy(code + n, "\xff\x25\0\0\0\0\0\0\0\x30\0\0\0\0", 14); /* jmp [rip]: to an address with nothing there */
    unsigned off = (unsigned)rnd(DATA_SIZE / 64) * 64;
    for (unsigned i = 0; i < DATA_SIZE; i++) data[i] = pool[0][(i + off) % DATA_SIZE];

    memcpy(cpu.r, s.gpr, sizeof s.gpr);
    cpu.rip = CODE, cpu.rflags = s.rflags, cpu.mxcsr = s.mxcsr;
    memcpy(cpu.v, s.ymm, sizeof s.ymm);
    start = cpu;
    memcpy(guest_code, code, PAGE), jit_wrote(guest_code, PAGE);
    int64_t took_ref, took;
    int got_ref = seq_run(&start, data, false, &took_ref);
    memcpy(&ref, &cpu, offsetof(Cpu, apic)), memcpy(data_ref, guest_data, DATA_SIZE);
    memset(cpu.tlb, 0, sizeof cpu.tlb); /* (made with no translator to keep the pages of code out of them) */
    seq_skipped += got_ref < 0; /* it went on and on: then where it was after BUDGET instructions is compared */
    seq_len += took_ref;
    for (int pass = 0; pass < 2; pass++) {
        const char *what = nullptr;
        char buf[160];
        if (memcmp(guest_code, code, PAGE)) memcpy(guest_code, code, PAGE), jit_wrote(guest_code, PAGE); /* it wrote on itself */
        int got = seq_run(&start, data, true, &took);
        if (got != got_ref) snprintf(buf, sizeof buf, "the interpreter ended in fault %d, with the translator in fault %d", got_ref, got), what = buf;
        for (int i = 0; i < 16 && !what; i++)
            if (cpu.r[i] != ref.r[i])
                snprintf(buf, sizeof buf, "%s: the interpreter %llx, with the translator %llx", regname[i], (unsigned long long)ref.r[i], (unsigned long long)cpu.r[i]), what = buf;
        if (!what && cpu.rip != ref.rip) snprintf(buf, sizeof buf, "rip: the interpreter %llx, with the translator %llx", (unsigned long long)ref.rip, (unsigned long long)cpu.rip), what = buf;
        if (!what && cpu.rflags != ref.rflags)
            snprintf(buf, sizeof buf, "flags: the interpreter %llx, with the translator %llx", (unsigned long long)ref.rflags, (unsigned long long)cpu.rflags), what = buf;
        if (!what && took != took_ref) snprintf(buf, sizeof buf, "the interpreter ran %lld instructions, with the translator %lld", (long long)took_ref, (long long)took), what = buf;
        if (!what && memcmp(&cpu.seg, &ref.seg, offsetof(Cpu, apic) - offsetof(Cpu, seg))) what = "the vector registers or the rest of the processor's state";
        if (!what && memcmp(guest_data, data_ref, DATA_SIZE)) {
            unsigned a = 0;
            while (guest_data[a] == data_ref[a]) a++;
            snprintf(buf, sizeof buf, "memory at %llx: the interpreter %02x, with the translator %02x", (unsigned long long)(DATA + a), data_ref[a], guest_data[a]), what = buf;
        }
        if (!what) continue;
        failures++;
        if (++shown > 5) return false;
        printf("FAIL stretch %ld, %s:", round, pass ? "translations made" : "first run");
        for (int i = 0; i < k; i++) {
            printf(" |");
            for (int j = 0; j < len[i]; j++) printf(" %02x", item[i][j]);
        }
        printf("\n  %s\n  before:", what);
        for (int i = 0; i < 16; i++) printf(" %s %llx", regname[i], (unsigned long long)s.gpr[i]);
        printf(" rflags %llx\n", (unsigned long long)s.rflags);
        return false;
    }
    return true;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "-jit")) with_jit = true, argc--, argv++;
    int rounds = argc > 1 ? atoi(argv[1]) : 2000, kinds_bad = 0, tried = 0;
    const char *only = argc > 3 ? argv[3] : nullptr;
    if (argc > 2) seed = strtoull(argv[2], nullptr, 0) | 1;
    unsigned a, b, c1, d, b7, c81;
    __cpuid(1, a, b, c1, d);
    __cpuid_count(7, 0, a, b7, c81, d);
    __cpuid(0x80000001, a, b, c81, d);
    /* FMA, MOVBE, POPCNT, AVX, F16C; BMI1, AVX2, BMI2, ADX; LZCNT */
    if ((c1 & 0x30c01000) != 0x30c01000 || (b7 & 0x80128) != 0x80128 || !(c81 & 0x20)) {
        printf("insn: skipped: this host's processor does not have every instruction the interpreter has\n");
        return 0;
    }
    setup();
    if (with_jit) {
        setenv("MICROEMU_JIT_HOT", "1", 0), setenv("MICROEMU_JIT_KILLS", "1000", 0); /* at once, and the one page of code is new every round */
        cpus = &cpu;
        if (!jit_init()) {
            printf("insn: -jit skipped: built without the translator\n");
            return 0;
        }
    }
    patterns();
    int kinds_translated = 0;
    long all_translated = 0;
    for (int i = 0; i < npat; i++) {
        if (only && !strstr(pats[i].name, only)) continue;
        int bad = 0;
        shown = 0, translated = 0;
        for (int r = 0; r < rounds; r++) bad += !one(&pats[i]);
        if (bad) kinds_bad++, printf("     %s: %d of %d differ\n", pats[i].name, bad, rounds);
        tried++, kinds_translated += translated != 0, all_translated += translated;
    }
    if (with_jit && tried) {
        printf("insn -jit: the translator's own code ran %d of the kinds, in %ld rounds; the rest it left to the interpreter\n", kinds_translated, all_translated);
        if (!only && rounds >= 20 && kinds_translated < 100) kinds_bad++, printf("FAIL: that is not the translator being tested\n");
    }
    if (with_jit && (!only || !strcmp(only, "stretches"))) {
        long nseq = 50l * rounds, bad = 0;
        shown = 0;
        uint64_t before = jit_count();
        for (long r = 0; r < nseq; r++) bad += !seq(r);
        uint64_t by = jit_count() - before;
        printf("insn -jit: %ld stretches of instructions (%ld instructions, and of the %ld run again with the translator its own code ran %llu; %ld of the stretches "
               "were stopped in a loop): %s (%ld differ from the interpreter alone)\n", nseq, seq_len, 2 * seq_len, (unsigned long long)by, seq_skipped, bad ? "FAIL" : "ok", bad);
        kinds_bad += bad != 0;
        if (nseq >= 1000 && by < (uint64_t)seq_len / 2) kinds_bad++, printf("FAIL: that is not the translator being tested\n");
    }
    if (with_jit) jit_stats();
    printf("insn%s: %d kinds of instruction, %d rounds each: %s (%d kinds differ, %d rounds; %ld rounds faulted alike)\n", with_jit ? " -jit" : "", tried, rounds, kinds_bad ? "FAIL" : "ok",
           kinds_bad, failures, faulted);
    return kinds_bad != 0;
}
