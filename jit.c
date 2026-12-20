/* A translator in front of the interpreter. Guest code that has run a few times is turned, a basic block at a time, into
   host code and run in the interpreter's place. The code generator is not ours to write twice: the block is built as
   microc's intermediate representation (its SSA form, ir.h) and goes through microc's optimiser, register allocator
   and x86-64 back end, in this process, into memory we then call.

   What a block does to the machine is what the interpreter would have done, on the same Cpu:
   - the registers it uses are read from the Cpu when first needed and written back when it leaves;
   - memory goes through the interpreter's own table of page translations, checked in line. A page that is not in the
     table, a device's page, an access across a page's end: the block leaves before the instruction, the interpreter does
     that one instruction (and takes whatever fault it brings), and translated code goes on after it. So translated
     code itself never faults and never touches a device;
   - the arithmetic flags are not worked out. The block leaves the last operation that set them in the Cpu (lz_op and
     its operands) and cpu_flags() makes rflags of that if something asks; inside a block, a condition is tested on the
     operands themselves (cmp then jl is one comparison);
   - an instruction the translator does not know ends the block before it, and the interpreter does it;
   - the instructions it ran are counted exactly, and a block is not entered with fewer left in the turn than it has. So
     the guest's clock, which is that count, reads what it would without the translator, and with -warp a run is the
     same run, instruction for instruction: the translator changes how long it takes us and nothing else.
   The instructions it knows are the ones compiled integer code is made of: moves, arithmetic and logic, shifts,
   comparisons, the stack, calls, returns and jumps, conditional moves and sets. No vector code, no string
   instructions, nothing privileged: those are the interpreter's.

   A block is not quite a basic block: it goes on past a conditional jump forward (taken, the jump is one more way out)
   and through jumps forward and calls inside its page, up to MAXI instructions, and when it jumps to its own start it
   goes round again without leaving. That is because the way from one block to the next is long (back here, a lookup,
   a call) and microc's functions cannot jump into each other.

   A block is found by where its first byte is in the guest's memory, the address it runs at, and whether it runs as a
   program: one translation serves every address space that maps it there. Code changes: a page that blocks were found
   in is kept out of the write table, so a write to it comes to the interpreter, which calls jit_page(), and what is
   known of the page is gone before the write happens.

   Built only when make finds microc (MICROC=DIR); otherwise the few functions the interpreter calls are empty. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "emu.h"

uint8_t *jit_code;
#ifndef JIT
bool jit_init(void) { return false; }
int jit_run(Cpu *) { return 1; }
void jit_wrote(const uint8_t *, uint64_t) {}
void jit_page(uint64_t) {}
void jit_stats(void) {}
uint64_t jit_count(void) { return 0; }
#else
#include "ir.h" /* microc's */
#undef getenv

#define MAXI 48                  /* a block's instructions at most */
#define CODE_SIZE (64 * MiB)     /* translated code; when it is full, everything is forgotten and made again */
#define NTB (1u << 18)
#define NHASH (1u << 16)

typedef struct Tb {
    uint64_t rip, pa;        /* where it runs, and where its first byte is in the guest's memory */
    uint32_t (*fn)(Cpu *);   /* the translation, or null. It returns 1 if the interpreter is to do the instruction at rip */
    struct Tb *next, *page;  /* the next with its hash; the next made from the same page */
    uint32_t hits;
    uint8_t n;               /* its instructions at most: what the interpreter runs from here before it asks again, while it is untranslated */
    bool user, interp, dead; /* interp: never to be translated */
} Tb;
static Tb *tbs, *hash[NHASH], **page_tbs, *spare; /* spare: the ones whose page was written over, to be used again */
static uint32_t ntb, hot = 8, limit = ~0u; /* hot: a block is translated when it has been run this often */
static unsigned kills = 16;                /* a page whose code is written over this often in a short while is left to the interpreter */
static uint8_t *code, *page_kills, *page_when; /* page_kills: how often the page's code was written over, in the stretch of time page_when */
static size_t code_len;
static uint64_t npages;
static bool dump;
static struct {
    uint64_t made, bytes, ran, insns, back, none, flushes, kills, never;
} st;

/* An instruction of the guest's, taken apart. */
typedef struct {
    uint64_t ip, next;
    uint32_t op;        /* map << 8 | opcode, as the interpreter's */
    uint8_t sz, osz;    /* its operands' size (1 for the byte forms), and what the prefixes said */
    uint8_t rex, seg, mod, reg, rm, scale, rep;
    int8_t base, index; /* registers of the memory operand, -1 for none; base 16: the next instruction's address */
    int64_t disp, imm;
} G;
static bool decode(const uint8_t *p, const uint8_t *end, uint64_t ip, G *g) /* false: not one the translator knows */
{
    enum { M = 1, I8 = 2, IZ = 4, I64 = 8, J8 = 16, J32 = 32, B = 64, I16 = 128, D64 = 256 /* 64 bits whatever the prefixes */, LOCK = 512 };
    const uint8_t *p0 = p;
    bool p66 = false, lock = false;
    int f = 0;
    memset(g, 0, sizeof *g);
    g->ip = ip, g->base = g->index = -1;
    if (end - p > 15) end = p + 15;
    for (;; p++) {
        if (p >= end) return false;
        if (*p == 0x66) p66 = true;
        else if (*p == 0x64 || *p == 0x65) g->seg = *p == 0x64 ? FS : GS;
        else if (*p == 0xf2 || *p == 0xf3) g->rep = *p;
        else if (*p == 0xf0) lock = true;
        else if (*p != 0x2e && *p != 0x36 && *p != 0x3e && *p != 0x26) break;
    }
    if ((*p & 0xf0) == 0x40) g->rex = *p++;
    if (end - p < 2) return false; /* (an opcode byte, and room to look at the one after) */
    uint32_t op = *p++;
    if (op == 0x0f) op = 0x100 | *p++;
    g->op = op, g->osz = g->rex & 8 ? 8 : p66 ? 2 : 4;
    switch (op) {
    case 0x00 ... 0x3d:
        if ((op & 7) > 5) return false;
        f = ((op & 7) < 4 ? M : (op & 7) == 4 ? I8 : IZ) | (op & 1 ? 0 : B) | ((op & 6) == 0 && (op >> 3) != 7 ? LOCK : 0);
        break;
    case 0x50 ... 0x5f: f = D64; break;
    case 0x63: f = M; if (g->osz != 8) return false; break;
    case 0x68: f = IZ | D64; break;
    case 0x6a: f = I8 | D64; break;
    case 0x69: f = M | IZ; if (p66) return false; break;
    case 0x6b: f = M | I8; if (p66) return false; break;
    case 0x70 ... 0x7f: case 0xeb: f = J8 | D64; break;
    case 0x80: f = M | I8 | B | LOCK; break;
    case 0x81: f = M | IZ | LOCK; break;
    case 0x83: f = M | I8 | LOCK; break;
    case 0x84: case 0x86: case 0x88: case 0x8a: f = M | B; break;
    case 0x85: case 0x87: case 0x89: case 0x8b: case 0x8d: f = M; break;
    case 0x90: if (g->rep) return false; break; /* (with a repeat prefix it is pause) */
    case 0x91 ... 0x99: break;
    case 0xa8: f = I8 | B; break;
    case 0xa9: f = IZ; break;
    case 0xb0 ... 0xb7: f = I8 | B; break;
    case 0xb8 ... 0xbf: f = g->osz == 8 ? I64 : IZ; break;
    case 0xc0: f = M | I8 | B; break;
    case 0xc1: f = M | I8; break;
    case 0xd0: case 0xd2: f = M | B; break;
    case 0xd1: case 0xd3: f = M; break;
    case 0xc2: f = I16 | D64; break;
    case 0xc3: case 0xc9: f = D64; break;
    case 0xc6: f = M | I8 | B; break;
    case 0xc7: f = M | IZ; break;
    case 0xe8: case 0xe9: case 0x180 ... 0x18f: f = J32 | D64; break;
    case 0xf6: case 0xfe: f = M | B | LOCK; break;
    case 0xf7: case 0xff: f = M | LOCK; break;
    case 0x11e: case 0x11f: case 0x140 ... 0x14f: case 0x1b6: case 0x1b7: case 0x1be: case 0x1bf: f = M; break;
    case 0x190 ... 0x19f: f = M | B; break;
    case 0x1af: f = M; if (p66) return false; break;
    case 0x1c8 ... 0x1cf: if (p66) return false; break;
    default: return false;
    }
    if ((f & D64) && p66) return false;
    if (g->rep && op != 0xc3 && op != 0x11e) return false; /* (rep ret is ret; endbr64 has the prefix in its name) */
    g->sz = f & B ? 1 : f & D64 ? 8 : g->osz;
    if (f & M) {
        if (p >= end) return false;
        uint8_t b = *p++, s;
        g->mod = b >> 6, g->reg = (uint8_t)((b >> 3 & 7) | (g->rex & 4) << 1), g->rm = (uint8_t)((b & 7) | (g->rex & 1) << 3);
        if (g->mod != 3) {
            int n = g->mod == 1 ? 1 : g->mod == 2 ? 4 : 0;
            if ((b & 7) == 4) {
                if (p >= end) return false;
                s = *p++, g->scale = s >> 6;
                if (((s >> 3 & 7) | (g->rex & 2) << 2) != 4) g->index = (int8_t)((s >> 3 & 7) | (g->rex & 2) << 2);
                if ((s & 7) == 5 && g->mod == 0) n = 4;
                else g->base = (int8_t)((s & 7) | (g->rex & 1) << 3);
            } else if ((b & 7) == 5 && g->mod == 0)
                g->base = 16, n = 4;
            else
                g->base = (int8_t)g->rm;
            if (end - p < n) return false;
            if (n == 1) g->disp = (int8_t)*p;
            if (n == 4) g->disp = (int32_t)((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
            p += n;
        }
        int k = g->reg & 7;
        switch (op) { /* what the opcode alone did not say */
        case 0x86: case 0x87: if (g->mod != 3) return false; break; /* (with memory: locked, the interpreter's) */
        case 0x8d: if (g->mod == 3) return false; break;
        case 0xc0: case 0xc1: /* a count of 0 changes nothing but is still a write: rare enough to leave */
            if (p >= end || !(*p & (g->osz == 8 && op == 0xc1 ? 63 : 31))) return false;
            break;
        case 0xc6: case 0xc7: if (k) return false; break;
        case 0xf6: case 0xf7:
            if (k > 3) return false; /* mul, imul, div, idiv */
            if (k < 2) f |= op == 0xf6 ? I8 : IZ;
            break;
        case 0xfe: if (k > 1) return false; break;
        case 0xff:
            if (k == 3 || k == 5 || k == 7) return false;
            if (k >= 2) {
                if (p66) return false;
                g->sz = 8;
            }
            break;
        case 0x11e: if (b != 0xfa || g->rep != 0xf3) return false; break;
        }
        if (lock && (g->mod == 3 || !(f & LOCK) || (op >= 0x80 && op <= 0x83 && k == 7) || (op >= 0xf6 && (k < 2 ? op < 0xfe : k > 3)) || (op == 0xff && k > 1)))
            return false; /* (locked, with memory to change: the same instruction here, where one thread runs every processor) */
    } else if (lock)
        return false;
    if (g->seg && !(f & M)) g->seg = 0;
    int n = f & (I8 | J8) ? 1 : f & I16 ? 2 : f & IZ ? (g->sz == 2 ? 2 : 4) : f & J32 ? 4 : f & I64 ? 8 : 0;
    if (end - p < n) return false;
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint64_t)p[i] << (8 * i);
    g->imm = f & I16 ? (int64_t)v : n == 1 ? (int8_t)v : n == 2 ? (int16_t)v : n == 4 ? (int32_t)v : (int64_t)v;
    p += n;
    g->next = ip + (uint64_t)(p - p0);
    return true;
}
/* A block is a path through one page of the guest's code, from start. at(): the instruction at ip, if the path may go
   there. onward(): where the path goes after the instruction g, or 0 if the block ends with it. After a conditional
   jump forward it goes on below the jump (the jump taken is one more way out of the block); a jump forward or a call
   is followed if it stays in the page. A jump back ends it, so no loop is followed round. */
static bool at(const uint8_t *page, uint64_t start, uint64_t ip, G *g) { return !((ip ^ start) >> 12) && decode(page + (ip & 0xfff), page + PAGE, ip, g); }
static uint64_t onward(const G *g, uint64_t start)
{
    uint64_t to = g->next + (uint64_t)g->imm;
    if ((g->op >= 0x70 && g->op <= 0x7f) || (g->op >= 0x180 && g->op <= 0x18f)) return g->imm > 0 ? g->next : 0;
    if (g->op == 0xe9 || g->op == 0xeb) return to > g->ip && !((to ^ start) >> 12) ? to : 0;
    if (g->op == 0xe8) return !((to ^ start) >> 12) ? to : 0;
    return g->op == 0xc2 || g->op == 0xc3 || (g->op == 0xff && ((g->reg & 7) == 2 || (g->reg & 7) == 4)) ? 0 : g->next;
}

/* The block being built. Values are microc's: numbers of instructions in F. */
static Func *F;
static Obj *O;
static u32 CP, tb_sym;    /* the Cpu, the function's one parameter; its symbol in O */
static u32 rv[16];        /* the guest's registers as they stand */
static uint32_t have, dirty; /* which of rv are set; which differ from the Cpu's */
enum { FK_UNKNOWN, FK_NONE, FK_ALU, FK_INC, FK_DEC, FK_SHIFT, FK_IMUL };
static struct {
    int kind, op, sz; /* FK_UNKNOWN: whatever the Cpu holds; FK_NONE: rflags itself; else the operation that set them last */
    u32 a, b, c, r;   /* its operands, the carry that went in (after an inc or dec: the carry, or 0 if that is rflags' own), its result */
} fd;
static uint64_t blk_start; /* the block's first address; */
static int blk_n;          /* how many instructions it has at most; */
static u32 blk_head;       /* and where its code starts, to which it may go back */
static bool fl_dirty; /* fd is newer than what the Cpu holds */
static int ndone;     /* instructions of the block finished so far */
static bool as_user;

static u32 K(uint64_t v) { return ir_const(F, IT_I64, v); }
static u32 K4(uint32_t v) { return ir_const(F, IT_I32, (u64)(i64)(i32)v); }
static u32 I(int op, u32 a, u32 b) { return ir_ins(F, op, IT_I64, a, b); }
static u32 lo32(u32 v) { return ir_ins(F, OP_TRUNC, IT_I32, v, 0); }
static u32 up64(u32 v) { return ir_ins(F, OP_ZEXT32, IT_I64, v, 0); }
static u32 cmp(int op, u32 a, u32 b) { return ir_ins(F, op, IT_I32, a, b); }
static u32 zx(u32 v, int sz) { return sz == 8 ? v : sz == 4 ? up64(lo32(v)) : I(OP_AND, v, K(sz == 1 ? 0xff : 0xffff)); }
static u32 sx(u32 v, int sz) { return sz == 8 ? v : sz == 4 ? ir_ins(F, OP_SEXT32, IT_I64, lo32(v), 0) : I(OP_SAR, I(OP_SHL, v, K(64 - 8 * (unsigned)sz)), K(64 - 8 * (unsigned)sz)); }
static u32 sel(u32 c, u32 a, u32 b)
{
    u32 v = ir_raw(F, OP_SELECT, IT_I64, c, a);
    F->ins[v].c = b;
    ir_append(F, F->cur, v);
    return v;
}
static u32 fld(size_t off) { return I(OP_ADD, CP, K(off)); } /* the address of something in the Cpu */
static u32 ld64(u32 addr) { return ir_load(F, IT_I64, M_64, addr); }
static void st64(u32 addr, u32 v) { ir_store(F, M_64, addr, v); }
static u32 call(void *fn, int ty, const u32 *args, u32 n) { return ir_call(F, ty, K((uint64_t)(uintptr_t)fn), args, n, ~0u, 0); }

static u32 creg(int r)
{
    if (!(have >> r & 1)) rv[r] = ld64(fld(offsetof(Cpu, r) + 8 * (size_t)r)), have |= 1u << r;
    return rv[r];
}
static void wreg(int r, u32 v) { rv[r] = v, have |= 1u << r, dirty |= 1u << r; }
static bool hi8(const G *g, int r, int sz) { return sz == 1 && !g->rex && r >= 4 && r < 8; } /* ah, ch, dh, bh */
static u32 rget(const G *g, int r, int sz) { return hi8(g, r, sz) ? I(OP_SHR, creg(r - 4), K(8)) : creg(r); } /* its low sz bytes are the register */
static void rset(const G *g, int r, int sz, u32 v)
{
    if (sz == 8) wreg(r, v);
    else if (sz == 4) wreg(r, zx(v, 4));
    else if (sz == 2) wreg(r, I(OP_OR, I(OP_AND, creg(r), K(~0xffffull)), zx(v, 2)));
    else if (hi8(g, r, 1)) wreg(r - 4, I(OP_OR, I(OP_AND, creg(r - 4), K(~0xff00ull)), I(OP_SHL, zx(v, 1), K(8))));
    else wreg(r, I(OP_OR, I(OP_AND, creg(r), K(~0xffull)), zx(v, 1)));
}

/* Leaving: what the block changed goes back into the Cpu. code 1: the interpreter does the instruction at rip. */
static void lz_store(void)
{
    uint64_t k = fd.kind == FK_ALU ? LZ_ALU + (unsigned)fd.op : fd.kind == FK_INC ? LZ_INC : fd.kind == FK_DEC ? LZ_DEC : fd.kind == FK_SHIFT ? LZ_SHIFT + (unsigned)fd.op : LZ_IMUL;
    st64(fld(offsetof(Cpu, lz_op)), K(k | (uint64_t)fd.sz << 8)), st64(fld(offsetof(Cpu, lz_a)), fd.a);
    if (fd.kind == FK_INC || fd.kind == FK_DEC) {
        u32 fl = fld(offsetof(Cpu, rflags));
        if (fd.c) st64(fl, I(OP_OR, I(OP_AND, ld64(fl), K(~(uint64_t)CF)), fd.c)); /* the carry it kept goes where cpu_flags() looks for it */
        return;
    }
    st64(fld(offsetof(Cpu, lz_b)), fd.b);
    if (fd.kind == FK_ALU && (fd.op == 2 || fd.op == 3)) st64(fld(offsetof(Cpu, lz_c)), fd.c);
}
static void out(int code, int n)
{
    for (int r = 0; r < 16; r++)
        if (dirty >> r & 1) st64(fld(offsetof(Cpu, r) + 8 * (size_t)r), rv[r]);
    if (fl_dirty) lz_store();
    if (n) {
        u32 left = fld(offsetof(Cpu, left));
        st64(left, I(OP_SUB, ld64(left), K((uint64_t)n)));
    }
    ir_ret(F, K4((uint32_t)code));
}
static void go(u32 rip, int code, int n) { st64(fld(offsetof(Cpu, rip)), rip), out(code, n); }
/* The block jumps to its own start: round again without leaving, if the turn has room for all of it once more. What it
   changed is in the Cpu by then, and the code from blk_head on takes it from there as it did the first time. */
static void again(int n)
{
    u32 leftp = fld(offsetof(Cpu, left)), away = ir_new_block(F), left;
    for (int r = 0; r < 16; r++)
        if (dirty >> r & 1) st64(fld(offsetof(Cpu, r) + 8 * (size_t)r), rv[r]);
    if (fl_dirty) lz_store();
    st64(leftp, left = I(OP_SUB, ld64(leftp), K((uint64_t)n)));
    ir_br(F, cmp(OP_SLT, left, K((uint64_t)blk_n)), away, blk_head);
    F->cur = away;
    st64(fld(offsetof(Cpu, rip)), K(blk_start));
    ir_ret(F, K4(0));
}

/* Memory: ours for n bytes of the guest's at va, by the interpreter's table for that kind of access. Where the table
   does not have the page, the block ends before the instruction g. */
static u32 hostp(const G *g, u32 va, int n, int acc)
{
    u32 ent = I(OP_ADD, fld(offsetof(Cpu, tlb) + ((size_t)as_user * 3 + (size_t)acc) * TLB_N * sizeof(Tlb)), I(OP_AND, I(OP_SHR, va, K(7)), K((TLB_N - 1) << 5)));
    u32 want = I(OP_OR, I(OP_AND, n > 1 ? I(OP_ADD, va, K((uint64_t)n - 1)) : va, K(~0xfffull)), K(1)); /* (its last byte's page: across a page's end, no match) */
    u32 fast = ir_new_block(F), slow = ir_new_block(F);
    ir_br(F, cmp(OP_EQ, ld64(ent), want), fast, slow);
    F->cur = slow;
    go(K(g->ip), 1, ndone);
    F->cur = fast;
    return I(OP_ADD, va, ld64(I(OP_ADD, ent, K(offsetof(Tlb, add)))));
}
static const u8 memk[9] = {[1] = M_8U, [2] = M_16U, [4] = M_32, [8] = M_64};
static u32 pload(u32 p, int sz) { return sz == 8 ? ld64(p) : up64(ir_load(F, IT_I32, memk[sz], p)); }
static void pstore(u32 p, int sz, u32 v) { ir_store(F, memk[sz], p, sz == 8 ? v : lo32(v)); }
static u32 ea(const G *g, bool seg) /* the memory operand's address; seg: with its segment's base */
{
    u32 v = 0;
    if (g->base == 16)
        v = K(g->next + (uint64_t)g->disp);
    else {
        if (g->base >= 0) v = creg(g->base);
        if (g->index >= 0) {
            u32 t = g->scale ? I(OP_SHL, creg(g->index), K(g->scale)) : creg(g->index);
            v = v ? I(OP_ADD, v, t) : t;
        }
        if (g->disp || !v) v = v ? I(OP_ADD, v, K((uint64_t)g->disp)) : K((uint64_t)g->disp);
    }
    if (seg && g->seg) v = I(OP_ADD, v, ld64(fld(offsetof(Cpu, seg) + g->seg * sizeof(Seg) + offsetof(Seg, base))));
    return v;
}
/* The r/m operand: opened once (which is where the block may end), then read and written. */
typedef struct {
    bool mem;
    u32 p;
} Rm;
static Rm rm_open(const G *g, int sz, int acc) { return g->mod == 3 ? (Rm){0} : (Rm){true, hostp(g, ea(g, true), sz, acc)}; }
static u32 rm_get(const G *g, const Rm *o, int sz) { return o->mem ? pload(o->p, sz) : rget(g, g->rm, sz); }
static void rm_put(const G *g, const Rm *o, int sz, u32 v)
{
    if (o->mem) pstore(o->p, sz, v);
    else rset(g, g->rm, sz, v);
}

/* The flags. */
static void fl_set(int kind, int op, int sz, u32 a, u32 b, u32 c, u32 r)
{
    fd.kind = kind, fd.op = op, fd.sz = sz, fd.a = a, fd.b = b ? b : K(0), fd.c = c || kind == FK_INC || kind == FK_DEC ? c : K(0), fd.r = r;
    fl_dirty = true;
}
static void fl_sync(void) /* rflags whole, in the Cpu */
{
    if (fd.kind == FK_NONE) return;
    if (fl_dirty) lz_store();
    call(cpu_flags, IT_VOID, &CP, 1);
    fd.kind = FK_NONE, fl_dirty = false;
}
static u32 flag(uint64_t mask) { return cmp(OP_NE, I(OP_AND, ld64(fld(offsetof(Cpu, rflags))), K(mask)), K(0)); }
static u32 cond(int cc) /* a condition code as 0 or 1 (32 bits): from the last operation's operands where that is short, else from rflags */
{
    int k = cc >> 1, sz = fd.sz;
    bool alu = fd.kind == FK_ALU, sub = alu && (fd.op == 5 || fd.op == 7), add = alu && fd.op == 0, logic = alu && (fd.op == 1 || fd.op == 4 || fd.op == 6);
    bool res = alu || fd.kind == FK_INC || fd.kind == FK_DEC || fd.kind == FK_SHIFT; /* zero and sign are the result's */
    u32 v = 0;
    switch (k) {
    case 0: v = logic ? K4(0) : 0; break;
    case 1:
        v = sub ? cmp(OP_ULT, zx(fd.a, sz), zx(fd.b, sz)) : add ? cmp(OP_ULT, zx(fd.r, sz), zx(fd.a, sz)) : logic ? K4(0) :
            fd.kind == FK_INC || fd.kind == FK_DEC ? (fd.c ? cmp(OP_NE, fd.c, K(0)) : flag(CF)) : 0;
        break;
    case 2: v = sub ? cmp(OP_EQ, zx(fd.a, sz), zx(fd.b, sz)) : res ? cmp(OP_EQ, zx(fd.r, sz), K(0)) : 0; break;
    case 3: v = sub ? cmp(OP_ULE, zx(fd.a, sz), zx(fd.b, sz)) : logic ? cmp(OP_EQ, zx(fd.r, sz), K(0)) : 0; break;
    case 4: v = res ? cmp(OP_SLT, sx(fd.r, sz), K(0)) : 0; break;
    case 6: v = sub ? cmp(OP_SLT, sx(fd.a, sz), sx(fd.b, sz)) : logic ? cmp(OP_SLT, sx(fd.r, sz), K(0)) : 0; break;
    case 7: v = sub ? cmp(OP_SLE, sx(fd.a, sz), sx(fd.b, sz)) : logic ? cmp(OP_SLE, sx(fd.r, sz), K(0)) : 0; break;
    }
    if (!v) {
        static const uint64_t bit[6] = {OF, CF, ZF, CF | ZF, SF, PF};
        fl_sync();
        if (k < 6)
            v = flag(bit[k]);
        else {
            u32 f = ld64(fld(offsetof(Cpu, rflags))), lt = I(OP_XOR, I(OP_SHR, f, K(7)), I(OP_SHR, f, K(11))); /* sign != overflow */
            v = cmp(OP_NE, I(OP_AND, k == 7 ? I(OP_OR, lt, I(OP_SHR, f, K(6))) : lt, K(1)), K(0));
        }
    }
    return cc & 1 ? cmp(OP_EQ, v, K4(0)) : v;
}

/* The carry as it stands, for an inc or dec to keep: a value, or 0 if rflags' own is it. It is that with rflags whole
   and after an inc or dec, also one the Cpu still holds to be worked out; whatever else the Cpu holds is worked out. */
static u32 carry(void)
{
    if (fd.kind == FK_INC || fd.kind == FK_DEC) return fd.c;
    if (fd.kind == FK_UNKNOWN) {
        u32 slow = ir_new_block(F), on = ir_new_block(F);
        ir_br(F, cmp(OP_ULE, I(OP_AND, ld64(fld(offsetof(Cpu, lz_op))), K(0xff)), K(LZ_DEC)), on, slow);
        F->cur = slow;
        call(cpu_flags, IT_VOID, &CP, 1);
        ir_jmp(F, on);
        F->cur = on;
        return 0;
    }
    if (fd.kind == FK_NONE) return 0;
    u32 v = up64(cond(2));
    return fd.kind == FK_NONE ? 0 : v;
}
static void push(const G *g, u32 v)
{
    u32 sp = I(OP_SUB, creg(4), K(8));
    pstore(hostp(g, sp, 8, W), 8, v);
    wreg(4, sp);
}
/* One instruction into the block; to is where the block goes on after it, or 0 if it ends with it. Nothing of the
   guest's is changed (rv, fd) before the last place the block may be left in it (hostp), so the interpreter can do the
   whole instruction over. True: the block ended with it. */
static bool xlate(const G *g, uint64_t to)
{
    uint32_t op = g->op;
    int sz = g->sz, k = g->reg & 7, r = (int)((op & 7) | (g->rex & 1) << 3);
    u32 a, b, v, c = 0, next = K(g->next);
    Rm o;
    switch (op) {
    case 0x00 ... 0x3d: case 0x80: case 0x81: case 0x83: { /* add or adc sbb and sub xor cmp */
        bool acc = op < 0x40 && (op & 7) >= 4, imm = op >= 0x80 || acc, torm = op >= 0x80 || !(op & 2);
        if (op < 0x40) k = (int)(op >> 3);
        o = acc ? (Rm){0} : rm_open(g, sz, torm && k != 7 ? W : R);
        if (acc) a = rget(g, 0, sz), b = K((uint64_t)g->imm);
        else if (imm) a = rm_get(g, &o, sz), b = K((uint64_t)g->imm);
        else if (torm) a = rm_get(g, &o, sz), b = rget(g, g->reg, sz);
        else a = rget(g, g->reg, sz), b = rm_get(g, &o, sz);
        if (k == 2 || k == 3) c = up64(cond(2));
        v = k == 0 ? I(OP_ADD, a, b) : k == 1 ? I(OP_OR, a, b) : k == 2 ? I(OP_ADD, I(OP_ADD, a, b), c) : k == 3 ? I(OP_SUB, I(OP_SUB, a, b), c) :
            k == 4 ? I(OP_AND, a, b) : k == 6 ? I(OP_XOR, a, b) : I(OP_SUB, a, b);
        if (k != 7) {
            if (acc) rset(g, 0, sz, v);
            else if (torm) rm_put(g, &o, sz, v);
            else rset(g, g->reg, sz, v);
        }
        fl_set(FK_ALU, k, sz, a, b, c, v);
        return false;
    }
    case 0x84: case 0x85: case 0xa8: case 0xa9: /* test */
        if (op < 0xa0) o = rm_open(g, sz, R), a = rm_get(g, &o, sz), b = rget(g, g->reg, sz);
        else a = rget(g, 0, sz), b = K((uint64_t)g->imm);
        fl_set(FK_ALU, 4, sz, a, b, 0, I(OP_AND, a, b));
        return false;
    case 0x50 ... 0x57: push(g, creg(r)); return false;
    case 0x58 ... 0x5f: a = creg(4), v = pload(hostp(g, a, 8, R), 8), wreg(4, I(OP_ADD, a, K(8))), wreg(r, v); return false;
    case 0x68: case 0x6a: push(g, K((uint64_t)g->imm)); return false;
    case 0x63: o = rm_open(g, 4, R), rset(g, g->reg, 8, sx(rm_get(g, &o, 4), 4)); return false;
    case 0x69: case 0x6b: case 0x1af: /* imul */
        o = rm_open(g, sz, R);
        if (op == 0x1af) a = rget(g, g->reg, sz), b = rm_get(g, &o, sz);
        else a = rm_get(g, &o, sz), b = K((uint64_t)g->imm);
        v = I(OP_MUL, a, b);
        rset(g, g->reg, sz, v), fl_set(FK_IMUL, 0, sz, a, b, 0, v);
        return false;
    case 0x70 ... 0x7f: case 0x180 ... 0x18f:
        if (to) { /* on below it; the jump taken leaves */
            u32 taken = ir_new_block(F), below = ir_new_block(F);
            ir_br(F, cond((int)(op & 15)), taken, below);
            F->cur = taken;
            go(K(g->next + (uint64_t)g->imm), 0, ndone + 1);
            F->cur = below;
            return false;
        }
        if (g->next + (uint64_t)g->imm == blk_start) { /* a loop of one block */
            u32 back = ir_new_block(F), below = ir_new_block(F);
            ir_br(F, cond((int)(op & 15)), back, below);
            F->cur = back;
            again(ndone + 1);
            F->cur = below;
            go(next, 0, ndone + 1);
            return true;
        }
        go(sel(cond((int)(op & 15)), K(g->next + (uint64_t)g->imm), next), 0, ndone + 1);
        return true;
    case 0x86: case 0x87: a = rget(g, g->reg, sz), b = rget(g, g->rm, sz), rset(g, g->reg, sz, b), rset(g, g->rm, sz, a); return false;
    case 0x91 ... 0x97: a = creg(0), b = creg(r), rset(g, 0, sz, b), rset(g, r, sz, a); return false;
    case 0x90: /* nop, or with a prefix xchg r8, rax */
        if (g->rex & 1) a = creg(0), b = creg(r), rset(g, 0, sz, b), rset(g, r, sz, a);
        return false;
    case 0x88: case 0x89: o = rm_open(g, sz, W), rm_put(g, &o, sz, rget(g, g->reg, sz)); return false;
    case 0x8a: case 0x8b: o = rm_open(g, sz, R), rset(g, g->reg, sz, rm_get(g, &o, sz)); return false;
    case 0x8d: rset(g, g->reg, sz, ea(g, false)); return false;
    case 0x98: rset(g, 0, sz, sx(creg(0), sz / 2)); return false;                                       /* cbw, cwde, cdqe */
    case 0x99: rset(g, 2, sz, I(OP_SAR, sx(creg(0), sz), K((uint64_t)sz * 8 - 1))); return false; /* cwd, cdq, cqo */
    case 0xb0 ... 0xbf: rset(g, r, sz, K((uint64_t)g->imm)); return false;
    case 0xc6: case 0xc7: o = rm_open(g, sz, W), rm_put(g, &o, sz, K((uint64_t)g->imm)); return false;
    case 0xc0: case 0xc1: case 0xd0 ... 0xd3: { /* rol ror rcl rcr shl shr shl sar */
        unsigned n = (unsigned)(op < 0xd0 ? g->imm : 1) & (sz == 8 ? 63 : 31);
        o = rm_open(g, sz, W), a = rm_get(g, &o, sz);
        if (op >= 0xd2 || k < 4) { /* by cl, or a rotate, whose flags are some of the old ones: as the interpreter does it */
            fl_sync();
            v = call(cpu_shift, IT_I64, (u32[]){CP, a, op >= 0xd2 ? creg(1) : K(n), K((uint64_t)k | (uint64_t)sz << 8)}, 4);
            rm_put(g, &o, sz, v);
        } else {
            v = k == 5 ? I(OP_SHR, zx(a, sz), K(n)) : k == 7 ? I(OP_SAR, sx(a, sz), K(n)) : I(OP_SHL, a, K(n));
            rm_put(g, &o, sz, v), fl_set(FK_SHIFT, k, sz, a, K(n), 0, v);
        }
        return false;
    }
    case 0xc2: case 0xc3:
        a = creg(4), v = pload(hostp(g, a, 8, R), 8), wreg(4, I(OP_ADD, a, K(8 + (uint64_t)g->imm)));
        go(v, 0, ndone + 1);
        return true;
    case 0xc9: a = creg(5), v = pload(hostp(g, a, 8, R), 8), wreg(4, I(OP_ADD, a, K(8))), wreg(5, v); return false; /* leave */
    case 0xe8: push(g, next); [[fallthrough]];
    case 0xe9: case 0xeb:
        if (to) return false;
        if (g->next + (uint64_t)g->imm == blk_start) again(ndone + 1);
        else go(K(g->next + (uint64_t)g->imm), 0, ndone + 1);
        return true;
    case 0xf6: case 0xf7:
        o = rm_open(g, sz, k < 2 ? R : W), a = rm_get(g, &o, sz);
        if (k < 2) b = K((uint64_t)g->imm), fl_set(FK_ALU, 4, sz, a, b, 0, I(OP_AND, a, b)); /* test */
        else if (k == 2) rm_put(g, &o, sz, I(OP_XOR, a, K(~0ull)));                               /* not */
        else v = I(OP_SUB, K(0), a), rm_put(g, &o, sz, v), fl_set(FK_ALU, 5, sz, K(0), a, 0, v);   /* neg */
        return false;
    case 0xfe: case 0xff:
        if (k < 2) { /* inc, dec: the carry stays */
            o = rm_open(g, sz, W), a = rm_get(g, &o, sz), c = carry();
            v = I(k ? OP_SUB : OP_ADD, a, K(1));
            rm_put(g, &o, sz, v), fl_set(k ? FK_DEC : FK_INC, 0, sz, a, 0, c, v);
            return false;
        }
        o = rm_open(g, 8, R), v = rm_get(g, &o, 8);
        if (k == 6) return push(g, v), false;
        if (k == 2) push(g, next); /* call; 4 is jmp */
        go(v, 0, ndone + 1);
        return true;
    case 0x11e: case 0x11f: return false; /* endbr64, the long nops */
    case 0x140 ... 0x14f: o = rm_open(g, sz, R), b = rm_get(g, &o, sz), rset(g, g->reg, sz, sel(cond((int)(op & 15)), b, rget(g, g->reg, sz))); return false;
    case 0x190 ... 0x19f: o = rm_open(g, 1, W), rm_put(g, &o, 1, up64(cond((int)(op & 15)))); return false;
    case 0x1b6: case 0x1b7: case 0x1be: case 0x1bf: { /* movzx, movsx */
        int from = op & 1 ? 2 : 1;
        o = rm_open(g, from, R), v = rm_get(g, &o, from);
        rset(g, g->reg, sz, op < 0x1b8 ? zx(v, from) : sx(v, from));
        return false;
    }
    case 0x1c8 ... 0x1cf: wreg(r, sz == 8 ? I(OP_BSWAP, creg(r), 0) : up64(ir_ins(F, OP_BSWAP, IT_I32, lo32(creg(r)), 0))); return false;
    }
    die("jit: an instruction was taken apart and then not translated (%x)", op);
}

static void forget(void) /* every translation, and the room they took */
{
    memset(hash, 0, sizeof hash), memset(jit_code, 0, npages), memset(page_tbs, 0, npages * sizeof *page_tbs);
    for (int i = 0; i < opts.ncpu; i++) memset(cpus[i].jc, 0, sizeof cpus[i].jc);
    ntb = 0, code_len = 0, spare = nullptr, st.flushes++;
}
static void translate(Tb *tb, const uint8_t *page)
{
    uint64_t ip = tb->rip;
    bool ended = false;
    G g;
    int n = 0;
    ir_func_reset(F);
    F->cur = ir_new_block(F), F->name = "tb", F->sym = tb_sym, F->ret_ty = IT_I32;
    O->syms[tb_sym].sec = SEC_UNDEF, O->syms[tb_sym].value = 0, O->syms[tb_sym].size = 0;
    O->sec[SEC_TEXT].len = 0, O->nrel[SEC_TEXT] = 0;
    opt_obj = O, ir_loc = 0, ir_mem_flags = IF_PUN; /* (the guest's memory is read as any type) */
    CP = ir_add_param(F, IT_I64);
    blk_start = tb->rip, blk_n = tb->n, blk_head = ir_new_block(F);
    ir_jmp(F, blk_head);
    F->cur = blk_head;
    have = dirty = 0, fd.kind = FK_UNKNOWN, fl_dirty = false, ndone = 0, as_user = tb->user;
    for (uint64_t to; n < MAXI && !ended && at(page, tb->rip, ip, &g); n++, ndone++) {
        to = onward(&g, tb->rip);
        if (xlate(&g, to) != !to) die("jit: a block that ends and goes on (%x)", g.op);
        ended = !to, ip = to;
    }
    if (!ended) go(K(ip), n < MAXI, ndone); /* (stopped by an instruction that is not ours: straight to the interpreter) */
    if (dump) fprintf(stderr, "jit: block at %llx, %d instructions\n", (unsigned long long)tb->rip, n), ir_dump(F);
    opt_run(F);
    arm64_gen(F, O); /* (which is x64_gen on this target) */
    size_t len = O->sec[SEC_TEXT].len;
    if (O->nrel[SEC_TEXT] || O->syms[tb_sym].sec != SEC_TEXT) die("jit: microc made code that needs a linker");
    memcpy(code + code_len, O->sec[SEC_TEXT].p, len);
    tb->fn = (uint32_t (*)(Cpu *))(void *)(code + code_len + O->syms[tb_sym].value);
    code_len = UP(code_len + len, 16);
    st.made++, st.bytes += len;
}
static Tb *find(Cpu *c, uint64_t rip, uint64_t pa, const uint8_t *page)
{
    uint32_t h = (uint32_t)((pa ^ pa >> 16) & (NHASH - 1));
    Tb *tb;
    for (tb = hash[h]; tb; tb = tb->next)
        if (tb->pa == pa && tb->rip == rip && tb->user == c->user && !tb->dead) return tb;
    if ((ntb == NTB && !spare) || code_len > CODE_SIZE - 64 * KiB) forget();
    if (spare) tb = spare, spare = tb->next;
    else tb = &tbs[ntb++];
    *tb = (Tb){.rip = rip, .pa = pa, .user = c->user, .next = hash[h]};
    hash[h] = tb;
    G g;
    for (uint64_t ip = rip; tb->n < MAXI && at(page, rip, ip, &g);)
        if (tb->n++, !(ip = onward(&g, rip))) break;
    if (!tb->n) tb->n = 1, tb->interp = true, st.never++;
    uint64_t pg = (uint64_t)(page - ram) >> 12;
    if ((page_kills[pg] >= kills && page_when[pg] == (uint8_t)(st.ran >> 22)) || st.made >= limit) tb->interp = true; /* (code and data in one page) */
    tb->page = page_tbs[pg], page_tbs[pg] = tb;
    if (!jit_code[pg]) { /* from now on a write to the page must come to us: no processor may keep it in its write table */
        jit_code[pg] = 1;
        for (int i = 0; i < opts.ncpu; i++) memset(cpus[i].tlb[0][W], 0, sizeof cpus[i].tlb[0][W]), memset(cpus[i].tlb[1][W], 0, sizeof cpus[i].tlb[1][W]);
    }
    return tb;
}
int jit_run(Cpu *c)
{
    for (;;) {
        if (c->left <= 0) return 0;
        if ((c->irq && (c->rflags & IF)) || (c->nmi_pending && !c->nmi_masked)) return 1; /* the interpreter's loop delivers it */
        uint64_t rip = c->rip;
        Tlb *t = &c->tlb[c->user][X][rip >> 12 & (TLB_N - 1)];
        if (t->tag != ((rip & ~0xfffull) | 1)) return 1; /* the interpreter finds the page, or faults */
        uint64_t pa = t->pa | (rip & 0xfff);
        Tb **slot = (Tb **)&c->jc[(rip ^ rip >> 10) & (countof(c->jc) - 1)], *tb = *slot;
        if (!tb || tb->rip != rip || tb->pa != pa || tb->user != c->user || tb->dead) *slot = tb = find(c, rip, pa, t->host);
        if (!tb->fn) {
            if (tb->interp || ++tb->hits < hot) return tb->n;
            translate(tb, t->host);
        }
        if (c->left < tb->n) return (int)c->left; /* the turn may end inside the block: the interpreter takes it there, to the instruction */
        int64_t left = c->left;
        uint32_t back = tb->fn(c);
        st.ran++, st.insns += (uint64_t)(left - c->left);
        if (back) return st.back++, st.none += c->rip == rip, 1;
    }
}
void jit_page(uint64_t page)
{
    for (Tb *tb = page_tbs[page], *next; tb; tb = next) {
        Tb **at = &hash[(tb->pa ^ tb->pa >> 16) & (NHASH - 1)];
        while (*at != tb) at = &(*at)->next;
        *at = tb->next, next = tb->page;
        tb->dead = true, tb->fn = nullptr, tb->next = spare, spare = tb; /* (dead: a processor may still have it as the last it found somewhere) */
    }
    page_tbs[page] = nullptr, jit_code[page] = 0, st.kills++;
    if (page_when[page] != (uint8_t)(st.ran >> 22)) page_when[page] = (uint8_t)(st.ran >> 22), page_kills[page] = 0;
    if (page_kills[page] < 255) page_kills[page]++;
}
void jit_wrote(const uint8_t *host, uint64_t len)
{
    if (!jit_code || !len) return;
    for (uint64_t page = (uint64_t)(host - ram) >> 12; page <= (uint64_t)(host + len - 1 - ram) >> 12; page++)
        if (jit_code[page]) jit_page(page);
}
bool jit_init(void)
{
    npages = (ram_low + ram_high) >> 12;
    tbs = calloc(NTB, sizeof *tbs), page_tbs = calloc(npages, sizeof *page_tbs), page_kills = calloc(npages, 1), page_when = calloc(npages, 1);
    code = mmap(nullptr, CODE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *map = calloc(npages, 1);
    if (!tbs || !page_tbs || !page_kills || !page_when || !map || code == MAP_FAILED) die("no memory for the translator");
    if (getenv("MICROEMU_JIT_HOT")) hot = (uint32_t)atoi(getenv("MICROEMU_JIT_HOT"));     /* debugging: translate at the nth run, */
    if (getenv("MICROEMU_JIT_LIMIT")) limit = (uint32_t)atoi(getenv("MICROEMU_JIT_LIMIT")); /* only the first n blocks, */
    if (getenv("MICROEMU_JIT_KILLS")) kills = (unsigned)atoi(getenv("MICROEMU_JIT_KILLS")); /* pages given up later, */
    dump = getenv("MICROEMU_JIT_DUMP") != nullptr;                                          /* and show each as it is built */
    opt_arch = ARCH_X64, opt_target = TARGET_LINUX, opt_level = 2, opt_strict_aliasing = 0;
    __builtin_cpu_init();
    opt_x64_bmi2 = __builtin_cpu_supports("bmi2") != 0, opt_x64_popcnt = __builtin_cpu_supports("popcnt") != 0;
    lex_init(), warn_init();
    O = obj_new("jit"), F = ir_func_new();
    inline_reset();
    tb_sym = obj_add_sym(O, intern_cstr("tb"), SEC_UNDEF, 0, 1);
    jit_code = map;
    return true;
}
uint64_t jit_count(void) { return st.insns; }
void jit_stats(void)
{
    fprintf(stderr, "microemu: translator: %llu blocks made (%llu KiB of code), run %llu times for %llu instructions, %llu of them ending at the interpreter "
                    "(%llu before their first instruction); %llu times a page of code was written over, everything forgotten %llu times; %llu places it cannot translate\n",
            (unsigned long long)st.made, (unsigned long long)(st.bytes / KiB), (unsigned long long)st.ran, (unsigned long long)st.insns, (unsigned long long)st.back,
            (unsigned long long)st.none, (unsigned long long)st.kills, (unsigned long long)st.flushes, (unsigned long long)st.never);
}
#endif
