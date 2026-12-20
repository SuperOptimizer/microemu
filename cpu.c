/* An x86-64 processor in software: an interpreter. It takes one instruction at a time from the guest's memory, through
   the guest's own page tables, and does to a Cpu what the instruction says. Nothing is translated or kept between
   instructions but a small table of page translations, so what runs is always what is in memory now.

   A fault leaves the instruction by longjmp, so every instruction changes memory and registers only once nothing in it
   can fault any more: it starts again from the top after the guest's handler returns.

   What it is not: real-mode and 32-bit code get only what it takes to climb to long mode (micros' start-up for its
   other processors), there are no MMX registers, no single-stepping (TF), no debug registers that do anything, no
   port strings, and floating-point exceptions are never delivered. An instruction it does not know stops the machine
   with a report rather than a guess. A little-endian host is assumed. */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "emu.h"

static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);
#define ADDR 0x000ffffffffff000ull
#define MASK(sz) ((sz) == 8 ? ~0ull : (1ull << ((sz) * 8)) - 1)
#define ARITH (CF | PF | AF | ZF | SF | OF)
#define FLAGS(c, mask, v) ((c)->rflags = ((c)->rflags & ~(uint64_t)(mask)) | (v))
#define PRIV(c) do { if ((c)->cpl) fault((c), XGP, true, 0); } while (0)
enum { IOPL = 0x3000, NT = 0x4000, RF = 0x10000, VM = 0x20000, AC = 0x40000, ID = 0x200000 };

Cpu *cpus;

void fault(Cpu *c, int vec, bool has_err, uint32_t err)
{
    c->fault_err = err, c->fault_has_err = has_err;
    longjmp(*(jmp_buf *)c->jb, vec + 1);
}
void cpu_dead(Cpu *c, const char *why)
{
    fflush(stdout);
    fprintf(stderr, "\nmicroemu: processor %d: %s\n rip %016llx rsp %016llx rflags %llx cs %x cpl %d, %d-bit code\n", c->id, why,
            (unsigned long long)c->rip, (unsigned long long)c->r[4], (unsigned long long)c->rflags, c->seg[CS].sel, c->cpl, c->mode);
    for (int i = 0; i < 16; i += 4)
        fprintf(stderr, " %016llx %016llx %016llx %016llx\n", (unsigned long long)c->r[i], (unsigned long long)c->r[i + 1], (unsigned long long)c->r[i + 2],
                (unsigned long long)c->r[i + 3]);
    fprintf(stderr, " cr0 %llx cr2 %llx cr3 %llx cr4 %llx efer %llx\n the instructions before:", (unsigned long long)c->cr0, (unsigned long long)c->cr2,
            (unsigned long long)c->cr3, (unsigned long long)c->cr4, (unsigned long long)c->efer);
    for (unsigned i = c->ntrail > 16 ? c->ntrail - 16 : 0; i < c->ntrail; i++) fprintf(stderr, " %llx", (unsigned long long)c->trail[i % countof(c->trail)]);
    fprintf(stderr, "\n");
    exit(125);
}

/* Memory. A virtual page's translation is found the way the processor's own page walker finds it and then kept, one
   table for each kind of access and for programs and kernel apart, so a hit needs no check of rights. */
void tlb_flush(Cpu *c) { memset(c->tlb, 0, sizeof c->tlb); }
static void tlb_fill(Cpu *c, uint64_t va, int acc, Tlb *t)
{
    uint64_t pa = va & ~0xfffull;
    if (c->cr0 >> 31 & 1) {
        if (!(c->efer >> 10 & 1)) cpu_dead(c, "paging outside long mode: not something this processor does");
        if ((uint64_t)((int64_t)va >> 47) + 1 > 1) fault(c, XGP, true, 0); /* not a canonical address */
        uint64_t table = c->cr3 & ADDR, e, *p, span;
        uint32_t err = (uint32_t)(acc == W) << 1 | (uint32_t)c->user << 2 | (uint32_t)(acc == X && (c->efer >> 11 & 1)) << 4;
        bool w = true, u = true, nx = false;
        for (int shift = 39;; shift -= 9) {
            p = gpa(table + (va >> shift & 0x1ff) * 8, 8);
            if (!p || !((e = *p) & 1)) {
                c->cr2 = va;
                fault(c, XPF, true, err);
            }
            w &= e >> 1 & 1, u &= e >> 2 & 1, nx |= e >> 63;
            if (shift == 12 || (shift < 39 && (e & 0x80))) {
                span = (1ull << shift) - 1;
                break;
            }
            if (!(e & 0x20)) *p = e | 0x20;
            table = e & ADDR;
        }
        if (!(c->efer >> 11 & 1)) nx = false;
        if ((c->user && !u) || (acc == W && !w && (c->user || (c->cr0 >> 16 & 1))) || (acc == X && (nx || (!c->user && u && (c->cr4 >> 20 & 1))))) {
            c->cr2 = va;
            fault(c, XPF, true, err | 1);
        }
        if (!(e & 0x20) || (acc == W && !(e & 0x40))) *p = e | 0x20 | (acc == W ? 0x40 : 0); /* accessed, dirty */
        pa = ((e & ADDR & ~span) | (va & span)) & ~0xfffull;
    }
    t->pa = pa, t->host = gpa(pa, PAGE);
    t->tag = t->host ? (va & ~0xfffull) | 1 : 0, t->add = (uint64_t)t->host - (va & ~0xfffull);
    if (acc == W && jit_code && t->host && jit_code[(uint64_t)(t->host - ram) >> 12]) jit_page((uint64_t)(t->host - ram) >> 12);
}
static inline Tlb *tlb(Cpu *c, uint64_t va, int acc)
{
    Tlb *t = &c->tlb[c->user][acc][va >> 12 & (TLB_N - 1)];
    if (__builtin_expect(t->tag != ((va & ~0xfffull) | 1), 0)) tlb_fill(c, va, acc, t);
    return t;
}
static uint64_t mmio(Cpu *c, uint64_t pa, bool write, int n, uint64_t v)
{
    if (!apic_mmio(c, pa, write, n, &v)) {
        pthread_mutex_lock(&dev_lock);
        io_mmio(pa, write, n, &v);
        pthread_mutex_unlock(&dev_lock);
    }
    return v & MASK(n);
}
static inline uint64_t load(const uint8_t *p, int n)
{
    uint16_t a;
    uint32_t b;
    uint64_t q;
    switch (n) {
    case 1: return *p;
    case 2: memcpy(&a, p, 2); return a;
    case 4: memcpy(&b, p, 4); return b;
    default: memcpy(&q, p, 8); return q;
    }
}
static inline void store(uint8_t *p, int n, uint64_t v)
{
    switch (n) {
    case 1: *p = (uint8_t)v; break;
    case 2: memcpy(p, &v, 2); break;
    case 4: memcpy(p, &v, 4); break;
    default: memcpy(p, &v, 8); break;
    }
}
uint64_t mem_rd(Cpu *c, uint64_t va, int n)
{
    if (__builtin_expect((va & 0xfff) + (unsigned)n <= PAGE, 1)) {
        Tlb *t = tlb(c, va, R);
        return t->host ? load(t->host + (va & 0xfff), n) : mmio(c, t->pa | (va & 0xfff), false, n, 0);
    }
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v |= mem_rd(c, va + (unsigned)i, 1) << (8 * i);
    return v;
}
void mem_wr(Cpu *c, uint64_t va, int n, uint64_t v)
{
    if (__builtin_expect((va & 0xfff) + (unsigned)n <= PAGE, 1)) {
        Tlb *t = tlb(c, va, W);
        if (t->host)
            store(t->host + (va & 0xfff), n, v);
        else
            mmio(c, t->pa | (va & 0xfff), true, n, v);
        return;
    }
    tlb(c, va, W), tlb(c, va + (unsigned)n - 1, W); /* both pages, before either is changed */
    for (int i = 0; i < n; i++) mem_wr(c, va + (unsigned)i, 1, v >> (8 * i));
}
void mem_get(Cpu *c, uint64_t va, void *buf, int n)
{
    for (int done = 0; done < n;) {
        int k = (int)MIN((uint64_t)(n - done), PAGE - ((va + (unsigned)done) & 0xfff));
        Tlb *t = tlb(c, va + (unsigned)done, R);
        if (t->host)
            memcpy((uint8_t *)buf + done, t->host + ((va + (unsigned)done) & 0xfff), (size_t)k);
        else
            for (int i = 0; i < k; i++) ((uint8_t *)buf)[done + i] = (uint8_t)mem_rd(c, va + (unsigned)(done + i), 1);
        done += k;
    }
}
void mem_put(Cpu *c, uint64_t va, const void *buf, int n)
{
    tlb(c, va, W), tlb(c, va + (unsigned)n - 1, W);
    for (int done = 0; done < n;) {
        int k = (int)MIN((uint64_t)(n - done), PAGE - ((va + (unsigned)done) & 0xfff));
        Tlb *t = tlb(c, va + (unsigned)done, W);
        if (t->host)
            memcpy(t->host + ((va + (unsigned)done) & 0xfff), (const uint8_t *)buf + done, (size_t)k);
        else
            for (int i = 0; i < k; i++) mem_wr(c, va + (unsigned)(done + i), 1, ((const uint8_t *)buf)[done + i]);
        done += k;
    }
}
/* The processor's own reads and writes (descriptor tables, the stack an interrupt switches to) have the kernel's rights
   whoever was running; a fault on the way puts c->user right again where it lands. */
static uint64_t sys_rd(Cpu *c, uint64_t va, int n)
{
    bool u = c->user;
    c->user = false;
    uint64_t v = mem_rd(c, va, n);
    c->user = u;
    return v;
}
static inline uint64_t lin(Cpu *c, int seg, uint64_t off) /* a linear address */
{
    if (c->mode == 64) return seg >= FS ? off + c->seg[seg].base : off;
    return (uint32_t)(c->seg[seg].base + off);
}

/* The instruction's bytes. */
static void code_at(D *d, uint64_t ip)
{
    Cpu *c = d->c;
    uint64_t at = lin(c, CS, ip);
    Tlb *t = tlb(c, at, X);
    if (!t->host) cpu_dead(c, "it is running where there is no memory");
    d->p = d->p0 = t->host + (at & 0xfff), d->end = t->host + PAGE, d->ip0 = ip;
}
uint8_t fetch8(D *d)
{
    if (__builtin_expect(d->p == d->end, 0)) code_at(d, NEXT(d));
    return *d->p++;
}
static inline uint32_t fetch16(D *d)
{
    uint32_t v = fetch8(d);
    return v | (uint32_t)fetch8(d) << 8;
}
static inline uint32_t fetch32(D *d)
{
    uint32_t v;
    if (__builtin_expect(d->end - d->p >= 4, 1)) {
        memcpy(&v, d->p, 4);
        d->p += 4;
        return v;
    }
    v = fetch16(d);
    return v | fetch16(d) << 16;
}
static inline uint64_t fetch64(D *d)
{
    uint64_t v = fetch32(d);
    return v | (uint64_t)fetch32(d) << 32;
}
static inline uint64_t immz(D *d) { return d->osz == 2 ? (uint64_t)(int16_t)fetch16(d) : (uint64_t)(int32_t)fetch32(d); } /* 16 or 32 bits, sign-extended */

/* Registers by size. The byte registers 4 to 7 are ah, ch, dh, bh unless the instruction has a REX prefix. */
static inline uint8_t *reg8(D *d, int i) { return i >= 4 && i < 8 && !d->rex ? (uint8_t *)&d->c->r[i - 4] + 1 : (uint8_t *)&d->c->r[i]; }
uint64_t reg_get(D *d, int i, int sz)
{
    switch (sz) {
    case 1: return *reg8(d, i);
    case 2: return (uint16_t)d->c->r[i];
    case 4: return (uint32_t)d->c->r[i];
    default: return d->c->r[i];
    }
}
void reg_set(D *d, int i, int sz, uint64_t v)
{
    switch (sz) {
    case 1: *reg8(d, i) = (uint8_t)v; break;
    case 2: d->c->r[i] = (d->c->r[i] & ~0xffffull) | (uint16_t)v; break;
    case 4: d->c->r[i] = (uint32_t)v; break;
    default: d->c->r[i] = v; break;
    }
}
/* How many bytes of immediate follow the ModRM bytes: an address relative to rip counts from the instruction's end. */
static int trailing(D *d, uint8_t modrm)
{
    switch (d->op) {
    case 0x80: case 0x83: case 0xc0: case 0xc1: case 0xc6: case 0x6b: case 0x1a4: case 0x1ac: case 0x1ba:
    case 0x170: case 0x171: case 0x172: case 0x173: case 0x1c2: case 0x1c4: case 0x1c5: case 0x1c6: return 1;
    case 0x81: case 0x69: case 0xc7: return d->osz == 2 ? 2 : 4;
    case 0xf6: return (modrm >> 3 & 6) == 0;
    case 0xf7: return (modrm >> 3 & 6) == 0 ? (d->osz == 2 ? 2 : 4) : 0;
    }
    return d->op >> 8 == 3;
}
void modrm(D *d)
{
    Cpu *c = d->c;
    uint8_t b = fetch8(d);
    d->mod = b >> 6, d->reg = (uint8_t)((b >> 3 & 7) | (d->rex & 4) << 1), d->rm = (uint8_t)((b & 7) | (d->rex & 1) << 3);
    if (d->mod == 3) return;
    uint64_t a;
    int seg = DS, rm = b & 7;
    if (d->asz == 2) {
        static const uint8_t r1[8] = {3, 3, 5, 5, 6, 7, 5, 3}, r2[8] = {6, 7, 6, 7, 16, 16, 16, 16};
        if (rm == 6 && d->mod == 0)
            a = fetch16(d);
        else {
            a = c->r[r1[rm]] + (r2[rm] < 16 ? c->r[r2[rm]] : 0);
            if (r1[rm] == 5) seg = SS;
            if (d->mod == 1) a += (uint64_t)(int8_t)fetch8(d);
            if (d->mod == 2) a += fetch16(d);
        }
        a &= 0xffff;
    } else {
        if (rm == 4) {
            uint8_t sib = fetch8(d);
            int idx = (sib >> 3 & 7) | (d->rex & 2) << 2, base = (sib & 7) | (d->rex & 1) << 3;
            a = idx == 4 ? 0 : c->r[idx] << (sib >> 6);
            if ((sib & 7) == 5 && d->mod == 0)
                a += (uint64_t)(int32_t)fetch32(d);
            else {
                a += c->r[base];
                if (base == 4 || base == 5) seg = SS;
                d->spbase = base == 4;
            }
        } else if (rm == 5 && d->mod == 0) {
            a = (uint64_t)(int32_t)fetch32(d);
            if (c->mode == 64) a += NEXT(d) + (unsigned)trailing(d, b);
        } else {
            a = c->r[d->rm];
            if (rm == 5) seg = SS;
        }
        if (d->mod == 1) a += (uint64_t)(int8_t)fetch8(d);
        if (d->mod == 2) a += (uint64_t)(int32_t)fetch32(d);
        if (d->asz == 4) a = (uint32_t)a;
    }
    d->off = a, d->ea = lin(c, d->seg != NOSEG ? d->seg : seg, a);
}
static inline uint64_t rm_get(D *d, int sz) { return d->mod == 3 ? reg_get(d, d->rm, sz) : mem_rd(d->c, d->ea, sz); }
static inline uint64_t rmw_get(D *d, int sz) /* an operand that will be written back: no fault once this has returned */
{
    if (d->mod == 3) return reg_get(d, d->rm, sz);
    tlb(d->c, d->ea, W);
    if (((d->ea & 0xfff) + (unsigned)sz) > PAGE) tlb(d->c, d->ea + (unsigned)sz - 1, W);
    return mem_rd(d->c, d->ea, sz);
}
static inline void rm_set(D *d, int sz, uint64_t v)
{
    if (d->mod == 3)
        reg_set(d, d->rm, sz, v);
    else
        mem_wr(d->c, d->ea, sz, v);
}
static inline uint64_t sp_lin(Cpu *c, uint64_t sp) { return c->mode == 64 ? sp : (uint32_t)(c->seg[SS].base + (uint32_t)sp); }
static void push(Cpu *c, uint64_t v, int sz)
{
    uint64_t sp = c->r[4] - (unsigned)sz;
    mem_wr(c, sp_lin(c, sp), sz, v);
    c->r[4] = c->mode == 64 ? sp : (uint32_t)sp;
}
static uint64_t pop(Cpu *c, int sz)
{
    uint64_t v = mem_rd(c, sp_lin(c, c->r[4]), sz);
    c->r[4] = c->mode == 64 ? c->r[4] + (unsigned)sz : (uint32_t)(c->r[4] + (unsigned)sz);
    return v;
}

/* Arithmetic and its flags. */
static inline uint64_t szp(uint64_t r, int sz) { return (r ? 0 : ZF) | (r >> (sz * 8 - 1) & 1 ? SF : 0) | (__builtin_parity((uint8_t)r) ? 0 : PF); }
static uint64_t alu(Cpu *c, int op, uint64_t a, uint64_t b, int sz) /* add or adc sbb and sub xor cmp */
{
    uint64_t m = MASK(sz), top = 1ull << (sz * 8 - 1), cin = c->rflags & CF, r, f = 0;
    a &= m, b &= m;
    switch (op) {
    case 0: case 2:
        r = (a + b + (op == 2 ? cin : 0)) & m;
        f = (((a & b) | ((a | b) & ~r)) & top ? CF : 0) | (((a ^ r) & (b ^ r)) & top ? OF : 0) | ((a ^ b ^ r) & AF);
        break;
    case 3: case 5: case 7:
        r = (a - b - (op == 3 ? cin : 0)) & m;
        f = (((~a & b) | ((~a | b) & r)) & top ? CF : 0) | (((a ^ b) & (a ^ r)) & top ? OF : 0) | ((a ^ b ^ r) & AF);
        break;
    case 1: r = a | b; break;
    case 4: r = a & b; break;
    default: r = a ^ b; break;
    }
    FLAGS(c, ARITH, f | szp(r, sz));
    return r;
}
static uint64_t incdec(Cpu *c, uint64_t a, bool dec, int sz) /* as add and sub of one, with the carry left alone */
{
    uint64_t cf = c->rflags & CF, r = alu(c, dec ? 5 : 0, a, 1, sz);
    FLAGS(c, CF, cf);
    return r;
}
static uint64_t shift(Cpu *c, int op, uint64_t a, unsigned n, int sz) /* rol ror rcl rcr shl shr shl sar */
{
    unsigned bits = (unsigned)sz * 8;
    uint64_t m = MASK(sz), top = 1ull << (bits - 1), r = a &= m, cf = c->rflags & CF, of = 0;
    if (!(n &= sz == 8 ? 63 : 31)) return a;
    switch (op) {
    case 0:
        if ((n %= bits)) r = ((a << n) | (a >> (bits - n))) & m;
        cf = r & 1, of = (r & top ? 1 : 0) ^ cf;
        break;
    case 1:
        if ((n %= bits)) r = ((a >> n) | (a << (bits - n))) & m;
        cf = r & top ? 1 : 0, of = cf ^ (r & top >> 1 ? 1 : 0);
        break;
    case 2:
        for (n %= bits + 1; n; n--) {
            uint64_t out = r & top ? 1 : 0;
            r = ((r << 1) | cf) & m, cf = out;
        }
        of = (r & top ? 1 : 0) ^ cf;
        break;
    case 3:
        of = (a & top ? 1 : 0) ^ cf;
        for (n %= bits + 1; n; n--) {
            uint64_t out = r & 1;
            r = (r >> 1) | (cf ? top : 0), cf = out;
        }
        break;
    case 4: case 6:
        r = (a << n) & m, cf = n <= bits ? a >> (bits - n) & 1 : 0, of = (r & top ? 1 : 0) ^ cf;
        break;
    case 5: r = a >> n, cf = a >> (n - 1) & 1, of = a & top ? 1 : 0; break;
    default: {
        int64_t s = (int64_t)(a << (64 - bits)) >> (64 - bits);
        r = (uint64_t)(s >> n) & m, cf = (uint64_t)(s >> (n - 1)) & 1;
    }
    }
    if (op < 4)
        FLAGS(c, CF | OF, (cf ? CF : 0) | (of ? OF : 0));
    else
        FLAGS(c, ARITH, (cf ? CF : 0) | (of ? OF : 0) | szp(r, sz));
    return r;
}
static uint64_t shiftd(Cpu *c, bool right, uint64_t a, uint64_t b, unsigned n, int sz) /* shld, shrd: b's bits come in */
{
    unsigned bits = (unsigned)sz * 8;
    uint64_t m = MASK(sz), top = 1ull << (bits - 1), r, cf;
    a &= m, b &= m;
    if (!(n &= sz == 8 ? 63 : 31)) return a;
    if (n > bits) n -= bits; /* 16 bits by more than 16: the result is not defined; this is what one processor gives */
    if (right)
        r = ((a >> n) | (b << (bits - n))) & m, cf = a >> (n - 1) & 1;
    else
        r = ((a << n) | (b >> (bits - n))) & m, cf = a >> (bits - n) & 1;
    FLAGS(c, ARITH, (cf ? CF : 0) | ((a ^ r) & top ? OF : 0) | szp(r, sz));
    return r;
}
static void muldiv(D *d, int kind, uint64_t v, int sz) /* the one-operand forms: 4 mul, 5 imul, 6 div, 7 idiv */
{
    Cpu *c = d->c;
    unsigned bits = (unsigned)sz * 8;
    uint64_t m = MASK(sz), lo, hi;
    if (kind < 6) {
        unsigned __int128 p;
        bool over;
        if (kind == 4) {
            p = (unsigned __int128)(c->r[0] & m) * (v & m);
            over = (p >> bits) != 0;
        } else {
            __int128 s = (__int128)(int64_t)((c->r[0] & m) << (64 - bits)) * (int64_t)((v & m) << (64 - bits)) >> (2 * (64 - bits));
            p = (unsigned __int128)s;
            over = s != (__int128)((int64_t)((uint64_t)s << (64 - bits)) >> (64 - bits));
        }
        lo = (uint64_t)p & m, hi = (uint64_t)(p >> bits) & m;
        FLAGS(c, ARITH, (over ? CF | OF : 0) | szp(lo, sz));
    } else {
        unsigned __int128 n = sz == 1 ? (c->r[0] & 0xffff) : ((unsigned __int128)(c->r[2] & m) << bits) | (c->r[0] & m), q, r;
        v &= m;
        if (!v) fault(c, XDE, false, 0);
        if (kind == 6) {
            q = n / v, r = n % v;
            if (q > m) fault(c, XDE, false, 0);
        } else {
            bool nn = n >> (2 * bits - 1) & 1, nv = v >> (bits - 1) & 1;
            unsigned __int128 an = nn ? (~n + 1) & (((unsigned __int128)1 << (2 * bits - 1) << 1) - 1) : n;
            uint64_t av = nv ? (~v + 1) & m : v;
            q = an / av, r = an % av;
            if (q > (unsigned __int128)(m >> 1) + (nn != nv)) fault(c, XDE, false, 0);
            if (nn != nv) q = ~q + 1;
            if (nn) r = ~r + 1;
        }
        lo = (uint64_t)q & m, hi = (uint64_t)r & m;
    }
    if (sz == 1)
        c->r[0] = (c->r[0] & ~0xffffull) | hi << 8 | lo;
    else
        reg_set(d, 0, sz, lo), reg_set(d, 2, sz, hi);
}
static uint64_t imul2(Cpu *c, uint64_t a, uint64_t b, int sz) /* the truncating forms */
{
    unsigned sh = 64 - (unsigned)sz * 8;
    __int128 s = (__int128)((int64_t)(a << sh) >> sh) * ((int64_t)(b << sh) >> sh);
    uint64_t r = (uint64_t)s & MASK(sz);
    FLAGS(c, ARITH, (s != (__int128)((int64_t)(r << sh) >> sh) ? CF | OF : 0) | szp(r, sz));
    return r;
}
void cpu_flags(Cpu *c)
{
    uint64_t k = c->lz_op & 0xff;
    int sz = (int)(c->lz_op >> 8);
    if (!k) return;
    c->lz_op = 0;
    if (k <= LZ_DEC)
        incdec(c, c->lz_a, k == LZ_DEC, sz);
    else if (k < LZ_SHIFT)
        FLAGS(c, CF, c->lz_c & 1), alu(c, (int)(k - LZ_ALU), c->lz_a, c->lz_b, sz);
    else if (k < LZ_IMUL)
        shift(c, (int)(k - LZ_SHIFT), c->lz_a, (unsigned)c->lz_b, sz);
    else
        imul2(c, c->lz_a, c->lz_b, sz);
}
uint64_t cpu_shift(Cpu *c, uint64_t a, uint64_t n, uint64_t k) { return shift(c, (int)(k & 7), a, (unsigned)n, (int)(k >> 8)); }
static inline bool cond(Cpu *c, int cc)
{
    uint64_t f = c->rflags;
    bool r;
    switch (cc >> 1) {
    case 0: r = f & OF; break;
    case 1: r = f & CF; break;
    case 2: r = f & ZF; break;
    case 3: r = f & (CF | ZF); break;
    case 4: r = f & SF; break;
    case 5: r = f & PF; break;
    case 6: r = !(f & SF) != !(f & OF); break;
    default: r = (f & ZF) || !(f & SF) != !(f & OF); break;
    }
    return r ^ (cc & 1);
}

/* Segments, and the transfers that change privilege. */
static void set_cpl(Cpu *c, int cpl) { c->cpl = cpl, c->user = cpl == 3; }
static uint64_t descriptor(Cpu *c, uint16_t sel)
{
    if ((sel & 4) || (sel | 7u) > c->gdtr.limit) fault(c, XGP, true, sel & ~3u);
    return sys_rd(c, c->gdtr.base + (sel & ~7u), 8);
}
static void seg_set(Cpu *c, int s, uint16_t sel, uint64_t e)
{
    uint32_t limit = (uint32_t)((e & 0xffff) | (e >> 32 & 0xf0000));
    c->seg[s] = (Seg){.sel = sel, .base = (e >> 16 & 0xffffff) | (e >> 56 << 24), .limit = e >> 55 & 1 ? limit << 12 | 0xfff : limit, .attr = (uint16_t)(e >> 40)};
}
static void seg_load(Cpu *c, int s, uint16_t sel) /* a data segment register */
{
    if (!(c->cr0 & 1)) {
        c->seg[s] = (Seg){.sel = sel, .base = (uint64_t)sel << 4, .limit = 0xffff};
        return;
    }
    if (!(sel & ~3u)) {
        if (s == SS && (c->mode != 64 || c->cpl == 3)) fault(c, XGP, true, 0);
        c->seg[s] = (Seg){.sel = sel};
        return;
    }
    uint64_t e = descriptor(c, sel);
    if (!(e >> 44 & 1) || ((e >> 43 & 1) && !(e >> 41 & 1))) fault(c, XGP, true, sel & ~3u); /* a system segment, or code nobody may read */
    if (!(e >> 47 & 1)) fault(c, s == SS ? XSS : XNP, true, sel & ~3u);
    seg_set(c, s, sel, e);
}
static void cs_load(Cpu *c, uint16_t sel) /* by a far jump or return; the privilege level is the caller's to set */
{
    if (!(c->cr0 & 1)) {
        c->seg[CS] = (Seg){.sel = sel, .base = (uint64_t)sel << 4, .limit = 0xffff};
        c->mode = 16;
        return;
    }
    uint64_t e = descriptor(c, sel);
    if (!(sel & ~3u) || (e >> 43 & 3) != 3) fault(c, XGP, true, sel & ~3u);
    if (!(e >> 47 & 1)) fault(c, XNP, true, sel & ~3u);
    seg_set(c, CS, sel, e);
    c->mode = (c->efer >> 10 & 1) && (e >> 53 & 1) ? 64 : e >> 54 & 1 ? 32 : 16;
}
/* An interrupt or fault goes to the guest's handler: the entry in its interrupt table says where, and on which stack. */
static void deliver(Cpu *c, int vec, bool has_err, uint32_t err, bool soft, uint64_t ret)
{
    if (c->mode != 64) cpu_dead(c, "a fault or an interrupt outside long mode, which this processor does not deliver");
    c->user = false;
    uint32_t bad = (uint32_t)vec * 8 + 2 + !soft;
    if ((uint32_t)vec * 16 + 15 > c->idtr.limit) fault(c, XGP, true, bad);
    uint64_t lo = mem_rd(c, c->idtr.base + (unsigned)vec * 16, 8), hi = mem_rd(c, c->idtr.base + (unsigned)vec * 16 + 8, 8);
    unsigned type = lo >> 40 & 0x1f, ist = lo >> 32 & 7;
    if ((type != 0xe && type != 0xf) || (soft && (int)(lo >> 45 & 3) < c->cpl)) fault(c, XGP, true, bad);
    if (!(lo >> 47 & 1)) fault(c, XNP, true, bad);
    uint16_t sel = (uint16_t)(lo >> 16);
    uint64_t e = descriptor(c, sel), sp = c->r[4];
    int cpl = e >> 45 & 3;
    if ((e >> 43 & 3) != 3 || !(e >> 53 & 1) || cpl > c->cpl) fault(c, XGP, true, sel & ~3u);
    if (ist)
        sp = mem_rd(c, c->tr.base + 0x24 + 8 * (ist - 1), 8);
    else if (cpl < c->cpl)
        sp = mem_rd(c, c->tr.base + 4 + 8 * (unsigned)cpl, 8);
    sp &= ~0xfull;
    uint64_t frame[6] = {err, ret, c->seg[CS].sel, c->rflags, c->r[4], c->seg[SS].sel};
    int n = has_err ? 6 : 5;
    mem_put(c, sp - 8 * (unsigned)n, frame + 6 - n, 8 * n);
    c->r[4] = sp - 8 * (unsigned)n;
    if (cpl != c->cpl) c->seg[SS] = (Seg){.sel = (uint16_t)cpl};
    seg_set(c, CS, (uint16_t)((sel & ~3u) | (unsigned)cpl), e);
    set_cpl(c, cpl);
    c->rflags &= ~(uint64_t)(TF | NT | RF | VM | (type == 0xe ? IF : 0));
    c->rip = hi << 32 | (lo >> 32 & 0xffff0000) | (lo & 0xffff);
    c->halted = false;
}
static void iret(D *d)
{
    Cpu *c = d->c;
    if (c->mode != 64 || d->osz != 8) cpu_unimplemented(d);
    uint64_t f[5];
    mem_get(c, c->r[4], f, sizeof f); /* rip, cs, rflags, rsp, ss */
    uint16_t cs = (uint16_t)f[1], ss = (uint16_t)f[4];
    int cpl = cs & 3;
    if (!(cs & ~3u) || cpl < c->cpl) fault(c, XGP, true, cs & ~3u);
    uint64_t e = descriptor(c, cs), es = 0;
    if ((e >> 43 & 3) != 3 || !(e >> 47 & 1) || (int)(e >> 45 & 3) != cpl) fault(c, XGP, true, cs & ~3u);
    if (!(e >> 53 & 1)) cpu_dead(c, "a return to 32-bit code: this processor runs only 64-bit programs");
    if ((uint64_t)((int64_t)f[0] >> 47) + 1 > 1) fault(c, XGP, true, 0);
    if (ss & ~3u) {
        es = descriptor(c, ss);
        if ((ss & 3) != cpl || (es >> 43 & 3) != 2 || !(es >> 41 & 1) || (int)(es >> 45 & 3) != cpl) fault(c, XGP, true, ss & ~3u);
    } else if (cpl == 3)
        fault(c, XGP, true, 0);
    uint64_t mask = ARITH | TF | DF | NT | RF | AC | ID | (c->cpl == 0 ? IF | IOPL : (int)(c->rflags >> 12 & 3) >= c->cpl ? IF : 0);
    c->rflags = (c->rflags & ~mask) | (f[2] & mask) | 2;
    seg_set(c, CS, cs, e);
    if (ss & ~3u)
        seg_set(c, SS, ss, es);
    else
        c->seg[SS] = (Seg){.sel = ss};
    if (cpl > c->cpl)
        for (int s = ES; s <= GS; s++) /* what the outer code may not have, it does not keep */
            if (s != CS && s != SS && (c->seg[s].sel & ~3u) && (c->seg[s].attr >> 5 & 3) < cpl) c->seg[s].sel = 0;
    c->r[4] = f[3], c->rip = f[0];
    set_cpl(c, cpl);
    c->nmi_masked = false;
}

/* What the processor says of itself. */
static void cpuid(Cpu *c, uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    static const char brand[48] = "microemu's own x86-64 processor";
    uint32_t shift = 0;
    while ((1 << shift) < opts.ncpu) shift++;
    r[0] = r[1] = r[2] = r[3] = 0;
    switch (leaf) {
    case 0: r[0] = 0x15, memcpy(&r[1], "micr", 4), memcpy(&r[3], "oemu", 4), memcpy(&r[2], " cpu", 4); break;
    case 1:
        r[0] = 0x663;
        r[1] = c->apic.id << 24 | (uint32_t)MIN(opts.ncpu, 255) << 16 | 8 << 8;
        /* SSE3, SSSE3, FMA, CMPXCHG16B, SSE4.1, SSE4.2, x2APIC, MOVBE, POPCNT, TSC deadline, XSAVE, AVX, F16C, RDRAND; a guest */
        r[2] = 1 << 0 | 1 << 9 | 1 << 12 | 1 << 13 | 1 << 19 | 1 << 20 | 1 << 21 | 1 << 22 | 1 << 23 | 1 << 24 | 1 << 26 | (uint32_t)(c->cr4 >> 18 & 1) << 27 |
               1 << 28 | 1 << 29 | 1 << 30 | 1u << 31;
        /* FPU, PSE, TSC, MSR, PAE, CX8, APIC, PGE, CMOV, PAT, CLFLUSH, MMX (said, for the baseline's sake; not there), FXSR, SSE, SSE2 */
        r[3] = 1 << 0 | 1 << 3 | 1 << 4 | 1 << 5 | 1 << 6 | 1 << 8 | 1 << 9 | 1 << 13 | 1 << 15 | 1 << 16 | 1 << 19 | 1 << 23 | 1 << 24 | 1 << 25 | 1 << 26 |
               (uint32_t)(opts.ncpu > 1) << 28;
        break;
    case 7:
        if (sub) break;
        r[1] = 1 << 0 | 1 << 3 | 1 << 5 | 1 << 7 | 1 << 8 | 1 << 9 | 1 << 18 | 1 << 19 | 1 << 23 | 1 << 24; /* FSGSBASE BMI1 AVX2 SMEP BMI2 ERMS RDSEED ADX CLFLUSHOPT CLWB */
        r[2] = 1 << 2 | 1 << 22; /* UMIP, RDPID */
        r[3] = 1 << 4;           /* fast short rep movs */
        break;
    case 0xb:
        r[3] = c->apic.id;
        if (sub == 0) r[1] = 1, r[2] = 0x100;
        if (sub == 1) r[0] = shift, r[1] = (uint32_t)opts.ncpu, r[2] = 0x201;
        if (sub > 1) r[2] = sub;
        break;
    case 0xd:
        if (sub == 0) r[0] = 7, r[1] = c->xcr0 & 4 ? 832 : 576, r[2] = 832;
        if (sub == 1) r[0] = 1; /* XSAVEOPT */
        if (sub == 2) r[0] = 256, r[1] = 576;
        break;
    case 0x15: r[0] = 1, r[1] = 1, r[2] = (uint32_t)CLOCK_HZ; break;
    case 0x40000000: r[0] = 0x40000010, memcpy(&r[1], "micr", 4), memcpy(&r[2], "oemu", 4); break;
    case 0x40000010: r[0] = r[1] = (uint32_t)(CLOCK_HZ / 1000); break; /* the counter's and the APIC timer's rates, in kHz */
    case 0x80000000: r[0] = 0x80000008; break;
    case 0x80000001: r[2] = 1 << 0 | 1 << 5 | 1 << 8, r[3] = 1 << 11 | 1 << 20 | 1 << 26 | 1 << 27 | 1 << 29; break; /* LAHF LZCNT PREFETCHW; SYSCALL NX 1G RDTSCP LM */
    case 0x80000002: case 0x80000003: case 0x80000004: memcpy(r, brand + (leaf - 0x80000002) * 16, 16); break;
    case 0x80000007: r[3] = 1 << 8; break; /* the counter never changes its rate */
    case 0x80000008: r[0] = 48 << 8 | 40; break;
    }
    if (opts.desk) desk_cpuid(c->apic.id, leaf, sub, r); /* the same processor under a real one's name, and without what that one lacks */
}
static uint64_t msr_rd(Cpu *c, uint32_t i)
{
    switch (i) {
    case 0x10: return clock_now(c);
    case 0x1b: return c->apic_base;
    case 0x3a: case 0x3b: case 0x8b: case 0xfe: case 0x17a: case 0x17b: case 0x2ff: case 0x400 ... 0x417: return 0;
    case 0x179: return 6; /* six banks of machine-check registers, which never have anything to say */
    case 0x277: return c->pat;
    case 0x6e0: return c->apic.tsc_deadline;
    case 0xc0000080: return c->efer;
    case 0xc0000081: return c->star;
    case 0xc0000082: return c->lstar;
    case 0xc0000083: return c->cstar;
    case 0xc0000084: return c->fmask;
    case 0xc0000100: return c->seg[FS].base;
    case 0xc0000101: return c->seg[GS].base;
    case 0xc0000102: return c->kgs_base;
    case 0xc0000103: return c->tsc_aux;
    }
    if (i >= 0x800 && i < 0x900 && (c->apic_base >> 10 & 1)) return apic_read(c, (i - 0x800) << 4);
    fault(c, XGP, true, 0);
}
static void msr_wr(Cpu *c, uint32_t i, uint64_t v)
{
    bool canon = (uint64_t)((int64_t)v >> 47) + 1 <= 1;
    switch (i) {
    case 0x10: case 0x3b: case 0x8b: case 0x79: return; /* one clock for every processor: the counter is not ours to set */
    case 0x17a: case 0x17b: case 0x400 ... 0x417: return;
    case 0x1b: c->apic_base = (c->apic_base & ~0xc00ull) | (v & 0xc00); return; /* on, and x2APIC: it does not move */
    case 0x277: c->pat = v; return;
    case 0x6e0: apic_tsc_deadline(c, v); return;
    case 0xc0000080:
        if (v & ~0xd01ull) break;
        c->efer = (v & ~0x400ull) | (c->efer & 0x400);
        tlb_flush(c);
        return;
    case 0xc0000081: c->star = v; return;
    case 0xc0000082: c->lstar = v; return;
    case 0xc0000083: c->cstar = v; return;
    case 0xc0000084: c->fmask = v; return;
    case 0xc0000100: if (!canon) break; c->seg[FS].base = v; return;
    case 0xc0000101: if (!canon) break; c->seg[GS].base = v; return;
    case 0xc0000102: if (!canon) break; c->kgs_base = v; return;
    case 0xc0000103: c->tsc_aux = (uint32_t)v; return;
    }
    if (i >= 0x800 && i < 0x900 && (c->apic_base >> 10 & 1)) {
        apic_write(c, (i - 0x800) << 4, v);
        return;
    }
    fault(c, XGP, true, 0);
}
static void cr_write(Cpu *c, int n, uint64_t v)
{
    switch (n) {
    case 0:
        if ((v >> 31 & 1) && !(c->cr0 >> 31 & 1) && (c->efer >> 8 & 1)) {
            if (!(c->cr4 >> 5 & 1)) fault(c, XGP, true, 0);
            c->efer |= 0x400; /* long mode is on from here */
        }
        if (!(v >> 31 & 1)) c->efer &= ~0x400ull;
        c->cr0 = v | 0x10;
        break;
    case 2: c->cr2 = v; return;
    case 3: c->cr3 = v & ~(1ull << 63); break;
    case 4:
        if (v & ~0x150fffull) fault(c, XGP, true, 0);
        c->cr4 = v;
        break;
    case 8: c->apic.tpr = (v & 15) << 4, apic_eval(c); return;
    default: fault(c, XUD, false, 0);
    }
    tlb_flush(c);
}
static uint64_t random64(void) /* rdrand and rdseed: the host's randomness, or with -warp the same numbers every run */
{
    static uint64_t s;
    if (!s) {
        FILE *f = opts.warp ? nullptr : fopen("/dev/urandom", "rb");
        if (!f || fread(&s, sizeof s, 1, f) != 1 || !s) s = 0x9e3779b97f4a7c15;
        if (f) fclose(f);
    }
    s ^= s >> 12, s ^= s << 25, s ^= s >> 27;
    return s * 0x2545f4914f6cdd1d;
}
static void port(Cpu *c, uint16_t p, bool out, int n, uint64_t *v)
{
    if (c->cpl > (int)(c->rflags >> 12 & 3)) fault(c, XGP, true, 0);
    uint32_t data = out ? (uint32_t)*v : 0xffffffff;
    pthread_mutex_lock(&dev_lock);
    io_port(p, out, n, &data);
    pthread_mutex_unlock(&dev_lock);
    if (!out) *v = data & MASK(n);
}

/* movs, cmps, stos, lods, scas, alone or repeated. Each round is complete in itself, so a fault or an interrupt between
   two finds the registers saying how far it got; a long repeat gives way after a while and is taken up again. */
static inline void adv(Cpu *c, int reg, int64_t step, int asz)
{
    if (asz == 8)
        c->r[reg] += (uint64_t)step;
    else if (asz == 4)
        c->r[reg] = (uint32_t)(c->r[reg] + (uint64_t)step);
    else
        c->r[reg] = (c->r[reg] & ~0xffffull) | (uint16_t)(c->r[reg] + (uint64_t)step);
}
static void string(D *d, int kind, int sz)
{
    Cpu *c = d->c;
    uint64_t am = MASK(d->asz), n = d->rep ? c->r[1] & am : 1;
    int64_t step = c->rflags & DF ? -sz : sz;
    int sseg = d->seg == NOSEG ? DS : d->seg;
    if (!n) return;
    if (d->rep && step > 0 && d->asz == 8 && (kind == 0xa4 || kind == 0xaa)) { /* forward copies and fills: a page's worth at once */
        uint64_t si = lin(c, sseg, c->r[6]), di = c->r[7], k = MIN(n * (unsigned)sz, PAGE - (di & 0xfff));
        if (kind == 0xa4) k = MIN(k, PAGE - (si & 0xfff));
        k -= k % (unsigned)sz;
        uint8_t *to = k ? tlb(c, di, W)->host : nullptr, *from = k && kind == 0xa4 ? tlb(c, si, R)->host : nullptr;
        if (to && kind == 0xaa) {
            if (sz == 1)
                memset(to + (di & 0xfff), (int)(c->r[0] & 0xff), k);
            else
                for (uint64_t i = 0; i < k; i += (unsigned)sz) store(to + (di & 0xfff) + i, sz, c->r[0]);
        } else if (to && from && di - si >= k && si - di >= k)
            memcpy(to + (di & 0xfff), from + (si & 0xfff), k);
        else
            k = 0;
        if (k) {
            if (kind == 0xa4) c->r[6] += k;
            c->r[7] += k, c->r[1] -= k / (unsigned)sz;
            d->again = c->r[1] != 0;
            return;
        }
    }
    for (int round = 0; round < 256; round++) {
        uint64_t si = lin(c, sseg, c->r[6] & am), di = lin(c, ES, c->r[7] & am);
        switch (kind) {
        case 0xa4: mem_wr(c, di, sz, mem_rd(c, si, sz)); adv(c, 6, step, d->asz), adv(c, 7, step, d->asz); break;
        case 0xa6: {
            uint64_t a = mem_rd(c, si, sz), b = mem_rd(c, di, sz);
            alu(c, 7, a, b, sz);
            adv(c, 6, step, d->asz), adv(c, 7, step, d->asz);
            break;
        }
        case 0xaa: mem_wr(c, di, sz, c->r[0]); adv(c, 7, step, d->asz); break;
        case 0xac: reg_set(d, 0, sz, mem_rd(c, si, sz)); adv(c, 6, step, d->asz); break;
        default: alu(c, 7, c->r[0], mem_rd(c, di, sz), sz); adv(c, 7, step, d->asz); break;
        }
        if (!d->rep) return;
        adv(c, 1, -1, d->asz);
        if (!--n) return;
        if ((kind == 0xa6 || kind == 0xae) && !(c->rflags & ZF) == (d->rep == 0xf3)) return;
    }
    d->again = 1;
}
static uint32_t crc32c(uint32_t crc, uint64_t v, int n)
{
    for (int i = 0; i < n * 8; i++, v >>= 1) crc = (crc >> 1) ^ (((crc ^ (uint32_t)v) & 1) ? 0x82f63b78 : 0);
    return crc;
}
static uint64_t deposit(uint64_t v, uint64_t mask, bool extract)
{
    uint64_t r = 0;
    for (unsigned k = 0; mask; mask &= mask - 1, k++) {
        uint64_t bit = mask & -mask;
        if (extract)
            r |= (v & bit ? 1ull : 0) << k;
        else
            r |= v >> k & 1 ? bit : 0;
    }
    return r;
}

void cpu_unimplemented(D *d)
{
    Cpu *c = d->c;
    if (c->bare) longjmp(*(jmp_buf *)c->jb, 0x101);
    char why[160];
    int n = snprintf(why, sizeof why, "an instruction this processor does not have yet:");
    D at = {.c = c};
    code_at(&at, c->rip);
    for (int i = 0; i < 12 && at.p < at.end; i++) n += snprintf(why + n, sizeof why - (size_t)n, " %02x", *at.p++);
    cpu_dead(c, why);
}

/* One instruction. */
static void exec(Cpu *c)
{
    D d = {.c = c, .seg = NOSEG};
    int dsz = c->mode == 16 ? 2 : 4, sz;
    uint64_t a, b, r, target = 0;
    bool taken = false;
    uint8_t byte;
    c->trail[c->ntrail++ % countof(c->trail)] = c->rip;
    code_at(&d, c->rip);
    d.osz = (uint8_t)dsz, d.asz = (uint8_t)(c->mode / 8);
    for (;;) {
        switch ((byte = fetch8(&d))) {
        case 0x66: d.p66 = 1, d.osz = dsz == 2 ? 4 : 2; continue;
        case 0x67: d.asz = c->mode == 64 ? 4 : c->mode == 32 ? 2 : 4; continue;
        case 0xf0: d.lock = 1; continue;
        case 0xf2: case 0xf3: d.rep = byte; continue;
        case 0x26: d.seg = ES; continue;
        case 0x2e: d.seg = CS; continue;
        case 0x36: d.seg = SS; continue;
        case 0x3e: d.seg = DS; continue;
        case 0x64: d.seg = FS; continue;
        case 0x65: d.seg = GS; continue;
        }
        break;
    }
    if (c->mode == 64 && (byte & 0xf0) == 0x40) {
        d.rex = byte;
        if (byte & 8) d.osz = 8;
        byte = fetch8(&d);
    }
    unsigned op = byte;
    if (byte == 0x0f) {
        byte = fetch8(&d), op = 0x100u | byte;
        if (byte == 0x38) op = 0x200u | fetch8(&d);
        if (byte == 0x3a) op = 0x300u | fetch8(&d);
    } else if ((byte == 0xc4 || byte == 0xc5) && c->mode == 64) { /* VEX: the prefixes, folded into two or three bytes */
        uint8_t b1 = fetch8(&d), b2 = b1;
        unsigned map = 1;
        if (byte == 0xc4) b2 = fetch8(&d), map = b1 & 0x1f, d.rex = (uint8_t)((~b1 >> 5 & 7) | (b2 >> 7) << 3);
        else d.rex = ~b1 >> 5 & 4;
        if (d.p66 || d.rep || d.lock || map < 1 || map > 3) fault(c, XUD, false, 0);
        d.vex = 1, d.vv = ~b2 >> 3 & 15, d.vl = b2 >> 2 & 1, d.p66 = (b2 & 3) == 1, d.rep = (b2 & 3) == 2 ? 0xf3 : (b2 & 3) == 3 ? 0xf2 : 0;
        d.osz = d.rex & 8 ? 8 : 4;
        op = map << 8 | fetch8(&d);
    }
    d.op = (uint16_t)op;
    int ssz = c->mode == 64 ? (d.osz == 2 ? 2 : 8) : d.osz; /* a stack slot */
    int pp = d.rep == 0xf3 ? 2 : d.rep == 0xf2 ? 3 : d.p66;

    if (op < 0x40 && (op & 7) < 6) { /* the eight two-operand arithmetic instructions, six shapes each */
        int k = (int)op >> 3;
        sz = op & 1 ? d.osz : 1;
        switch (op & 7) {
        case 0: case 1:
            modrm(&d);
            r = alu(c, k, k == 7 ? rm_get(&d, sz) : rmw_get(&d, sz), reg_get(&d, d.reg, sz), sz);
            if (k != 7) rm_set(&d, sz, r);
            break;
        case 2: case 3:
            modrm(&d);
            b = rm_get(&d, sz);
            r = alu(c, k, reg_get(&d, d.reg, sz), b, sz);
            if (k != 7) reg_set(&d, d.reg, sz, r);
            break;
        default:
            b = sz == 1 ? fetch8(&d) : immz(&d);
            r = alu(c, k, c->r[0], b, sz);
            if (k != 7) reg_set(&d, 0, sz, r);
        }
        goto done;
    }
    if (d.vex && !(op == 0x2f2 || op == 0x2f3 || (op >= 0x2f5 && op <= 0x2f7) || op == 0x3f0)) goto vector;
    switch (op) {
    case 0x40 ... 0x4f: /* 32-bit code only: in 64-bit code these bytes are the REX prefix */
        reg_set(&d, (int)op & 7, d.osz, incdec(c, reg_get(&d, (int)op & 7, d.osz), op & 8, d.osz));
        break;
    case 0x50 ... 0x57: push(c, c->r[(op & 7) | (d.rex & 1) << 3], ssz); break;
    case 0x58 ... 0x5f: a = pop(c, ssz); reg_set(&d, (int)((op & 7) | (d.rex & 1) << 3), ssz, a); break;
    case 0x63:
        modrm(&d);
        a = rm_get(&d, d.osz == 8 ? 4 : d.osz);
        reg_set(&d, d.reg, d.osz, d.osz == 8 ? (uint64_t)(int32_t)a : a);
        break;
    case 0x68: push(c, immz(&d), ssz); break;
    case 0x6a: push(c, (uint64_t)(int8_t)fetch8(&d), ssz); break;
    case 0x69: case 0x6b:
        modrm(&d);
        a = rm_get(&d, d.osz);
        b = op == 0x69 ? immz(&d) : (uint64_t)(int8_t)fetch8(&d);
        reg_set(&d, d.reg, d.osz, imul2(c, a, b, d.osz));
        break;
    case 0x70 ... 0x7f:
        a = (uint64_t)(int8_t)fetch8(&d);
        if (cond(c, (int)op & 15)) taken = true, target = NEXT(&d) + a;
        break;
    case 0x80: case 0x81: case 0x83: {
        sz = op == 0x80 ? 1 : d.osz;
        modrm(&d);
        int k = d.reg & 7;
        a = k == 7 ? rm_get(&d, sz) : rmw_get(&d, sz);
        b = op == 0x81 ? immz(&d) : (uint64_t)(int8_t)fetch8(&d);
        r = alu(c, k, a, b, sz);
        if (k != 7) rm_set(&d, sz, r);
        break;
    }
    case 0x84: case 0x85:
        sz = op & 1 ? d.osz : 1;
        modrm(&d);
        alu(c, 4, rm_get(&d, sz), reg_get(&d, d.reg, sz), sz);
        break;
    case 0x86: case 0x87:
        sz = op & 1 ? d.osz : 1;
        modrm(&d);
        a = rmw_get(&d, sz), b = reg_get(&d, d.reg, sz);
        reg_set(&d, d.reg, sz, a), rm_set(&d, sz, b);
        break;
    case 0x88: case 0x89:
        sz = op & 1 ? d.osz : 1;
        modrm(&d);
        rm_set(&d, sz, reg_get(&d, d.reg, sz));
        break;
    case 0x8a: case 0x8b:
        sz = op & 1 ? d.osz : 1;
        modrm(&d);
        reg_set(&d, d.reg, sz, rm_get(&d, sz));
        break;
    case 0x8c:
        modrm(&d);
        if ((d.reg & 7) > GS) fault(c, XUD, false, 0);
        rm_set(&d, d.mod == 3 ? d.osz : 2, c->seg[d.reg & 7].sel);
        break;
    case 0x8d:
        modrm(&d);
        if (d.mod == 3) fault(c, XUD, false, 0);
        reg_set(&d, d.reg, d.osz, d.off);
        break;
    case 0x8e:
        modrm(&d);
        if ((d.reg & 7) > GS || (d.reg & 7) == CS) fault(c, XUD, false, 0);
        seg_load(c, d.reg & 7, (uint16_t)rm_get(&d, 2));
        if ((d.reg & 7) == SS) c->shadow = true;
        break;
    case 0x8f:
        modrm(&d);
        if (d.spbase) d.ea += (unsigned)ssz; /* an address by rsp is by rsp as the pop leaves it */
        a = mem_rd(c, sp_lin(c, c->r[4]), ssz);
        rm_set(&d, ssz, a);
        if (d.mod != 3 || (d.rm & 15) != 4) c->r[4] += (unsigned)ssz;
        break;
    case 0x90:
        if (d.rep == 0xf3) c->turn -= c->left, c->left = 0; /* pause: whoever it waits for gets the processor's time */
        else if (d.rex & 1) a = reg_get(&d, 0, d.osz), b = reg_get(&d, 8, d.osz), reg_set(&d, 0, d.osz, b), reg_set(&d, 8, d.osz, a);
        break;
    case 0x91 ... 0x97: {
        int i = (int)((op & 7) | (d.rex & 1) << 3);
        a = reg_get(&d, 0, d.osz), b = reg_get(&d, i, d.osz);
        reg_set(&d, 0, d.osz, b), reg_set(&d, i, d.osz, a);
        break;
    }
    case 0x98: /* cbw, cwde, cdqe */
        if (d.osz == 2) reg_set(&d, 0, 2, (uint64_t)(int8_t)c->r[0]);
        else if (d.osz == 4) reg_set(&d, 0, 4, (uint64_t)(int16_t)c->r[0]);
        else c->r[0] = (uint64_t)(int32_t)c->r[0];
        break;
    case 0x99: /* cwd, cdq, cqo */
        reg_set(&d, 2, d.osz, c->r[0] >> (d.osz * 8 - 1) & 1 ? ~0ull : 0);
        break;
    case 0x9b: break; /* fwait */
    case 0x9c: push(c, c->rflags & ~(uint64_t)(RF | VM), ssz); break;
    case 0x9d: {
        uint64_t mask = ARITH | TF | DF | NT | AC | ID | (c->cpl == 0 ? IF | IOPL : (int)(c->rflags >> 12 & 3) >= c->cpl ? IF : 0);
        if (ssz == 2) mask &= 0xffff;
        a = pop(c, ssz);
        c->rflags = (c->rflags & ~mask) | (a & mask) | 2;
        break;
    }
    case 0x9e: FLAGS(c, CF | PF | AF | ZF | SF, c->r[0] >> 8 & (CF | PF | AF | ZF | SF)); break;
    case 0x9f: c->r[0] = (c->r[0] & ~0xff00ull) | ((c->rflags & (CF | PF | AF | ZF | SF)) | 2) << 8; break;
    case 0xa0 ... 0xa3: {
        sz = op & 1 ? d.osz : 1;
        a = d.asz == 8 ? fetch64(&d) : d.asz == 4 ? fetch32(&d) : fetch16(&d);
        a = lin(c, d.seg == NOSEG ? DS : d.seg, a);
        if (op < 0xa2) reg_set(&d, 0, sz, mem_rd(c, a, sz));
        else mem_wr(c, a, sz, c->r[0]);
        break;
    }
    case 0xa4 ... 0xa7: case 0xaa ... 0xaf: string(&d, (int)op & 0xfe, op & 1 ? d.osz : 1); break;
    case 0xa8: alu(c, 4, c->r[0], fetch8(&d), 1); break;
    case 0xa9: alu(c, 4, c->r[0], immz(&d), d.osz); break;
    case 0xb0 ... 0xb7: reg_set(&d, (int)((op & 7) | (d.rex & 1) << 3), 1, fetch8(&d)); break;
    case 0xb8 ... 0xbf:
        a = d.osz == 8 ? fetch64(&d) : d.osz == 4 ? fetch32(&d) : fetch16(&d);
        reg_set(&d, (int)((op & 7) | (d.rex & 1) << 3), d.osz, a);
        break;
    case 0xc0: case 0xc1: case 0xd0 ... 0xd3:
        sz = op & 1 ? d.osz : 1;
        modrm(&d);
        a = rmw_get(&d, sz);
        b = op < 0xd0 ? fetch8(&d) : op < 0xd2 ? 1 : c->r[1];
        rm_set(&d, sz, shift(c, d.reg & 7, a, (unsigned)b, sz));
        break;
    case 0xc2: case 0xc3:
        b = op == 0xc2 ? fetch16(&d) : 0;
        target = pop(c, ssz), taken = true;
        c->r[4] += b;
        break;
    case 0xc6: case 0xc7:
        sz = op & 1 ? d.osz : 1;
        modrm(&d);
        if (d.reg & 7) fault(c, XUD, false, 0);
        rm_set(&d, sz, sz == 1 ? fetch8(&d) : immz(&d));
        break;
    case 0xc8: { /* enter, without the nesting nobody uses */
        a = fetch16(&d);
        if (fetch8(&d) & 31) cpu_unimplemented(&d);
        push(c, c->r[5], ssz);
        c->r[5] = c->r[4], c->r[4] -= a;
        break;
    }
    case 0xc9:
        a = mem_rd(c, sp_lin(c, c->r[5]), ssz);
        c->r[4] = c->r[5] + (unsigned)ssz;
        reg_set(&d, 5, ssz, a);
        break;
    case 0xcb: { /* a far return to the same privilege */
        uint64_t f[2] = {0, 0};
        sz = d.osz;
        f[0] = mem_rd(c, sp_lin(c, c->r[4]), sz), f[1] = mem_rd(c, sp_lin(c, c->r[4] + (unsigned)sz), sz);
        if ((c->cr0 & 1) && (int)(f[1] & 3) != c->cpl) cpu_unimplemented(&d);
        cs_load(c, (uint16_t)f[1]);
        c->r[4] += 2 * (unsigned)sz;
        target = f[0], taken = true;
        break;
    }
    case 0xcc: case 0xcd: {
        int vec = op == 0xcc ? XBP : fetch8(&d);
        if (c->bare) longjmp(*(jmp_buf *)c->jb, vec + 1);
        deliver(c, vec, false, 0, true, NEXT(&d));
        return;
    }
    case 0xcf: iret(&d); return;
    case 0xd7: reg_set(&d, 0, 1, mem_rd(c, lin(c, d.seg == NOSEG ? DS : d.seg, (c->r[3] + (c->r[0] & 0xff)) & MASK(d.asz)), 1)); break;
    case 0xd8 ... 0xdf: x87_op(&d); break;
    case 0xe0 ... 0xe3: { /* loopne, loope, loop, jrcxz */
        a = (uint64_t)(int8_t)fetch8(&d);
        if (op != 0xe3) adv(c, 1, -1, d.asz);
        bool zero = !(c->r[1] & MASK(d.asz));
        if (op == 0xe3 ? zero : !zero && (op == 0xe2 || !(c->rflags & ZF) == (op == 0xe0))) taken = true, target = NEXT(&d) + a;
        break;
    }
    case 0xe4 ... 0xe7: case 0xec ... 0xef: {
        sz = op & 1 ? (d.osz == 2 ? 2 : 4) : 1;
        uint16_t p = op & 8 ? (uint16_t)c->r[2] : fetch8(&d);
        a = c->r[0];
        port(c, p, op & 2, sz, &a);
        if (!(op & 2)) reg_set(&d, 0, sz, a);
        break;
    }
    case 0xe8: case 0xe9:
        a = c->mode == 64 || d.osz == 4 ? (uint64_t)(int32_t)fetch32(&d) : (uint64_t)(int16_t)fetch16(&d);
        if (op == 0xe8) push(c, NEXT(&d), ssz == 2 && c->mode == 64 ? 8 : ssz);
        taken = true, target = NEXT(&d) + a;
        break;
    case 0xeb: a = (uint64_t)(int8_t)fetch8(&d), taken = true, target = NEXT(&d) + a; break;
    case 0xf4:
        PRIV(c);
        c->halted = true;
        break;
    case 0xf5: c->rflags ^= CF; break;
    case 0xf6: case 0xf7:
        sz = op & 1 ? d.osz : 1;
        modrm(&d);
        switch (d.reg & 7) {
        case 0: case 1: a = rm_get(&d, sz), alu(c, 4, a, sz == 1 ? fetch8(&d) : immz(&d), sz); break;
        case 2: rm_set(&d, sz, ~rmw_get(&d, sz)); break;
        case 3: {
            a = rmw_get(&d, sz);
            r = alu(c, 5, 0, a, sz);
            rm_set(&d, sz, r);
            break;
        }
        default: muldiv(&d, d.reg & 7, rm_get(&d, sz), sz);
        }
        break;
    case 0xf8: c->rflags &= ~(uint64_t)CF; break;
    case 0xf9: c->rflags |= CF; break;
    case 0xfa: case 0xfb:
        if (c->cpl > (int)(c->rflags >> 12 & 3)) fault(c, XGP, true, 0);
        if (op == 0xfb && !(c->rflags & IF)) c->shadow = true; /* not until one more instruction is done */
        FLAGS(c, IF, op == 0xfb ? IF : 0);
        break;
    case 0xfc: c->rflags &= ~(uint64_t)DF; break;
    case 0xfd: c->rflags |= DF; break;
    case 0xfe: case 0xff:
        sz = op & 1 ? d.osz : 1;
        modrm(&d);
        switch (d.reg & 7) {
        case 0: case 1:
            a = rmw_get(&d, sz);
            rm_set(&d, sz, incdec(c, a, d.reg & 1, sz));
            break;
        case 2: case 4:
            if (op == 0xfe) fault(c, XUD, false, 0);
            a = rm_get(&d, c->mode == 64 ? 8 : d.osz);
            if ((d.reg & 7) == 2) push(c, NEXT(&d), c->mode == 64 ? 8 : d.osz);
            taken = true, target = a;
            break;
        case 5: { /* a far jump through memory: the address, then the segment */
            if (op == 0xfe || d.mod == 3) fault(c, XUD, false, 0);
            a = mem_rd(c, d.ea, d.osz), b = mem_rd(c, d.ea + d.osz, 2);
            cs_load(c, (uint16_t)b);
            taken = true, target = a;
            break;
        }
        case 6:
            if (op == 0xfe) fault(c, XUD, false, 0);
            push(c, rm_get(&d, ssz), ssz);
            break;
        default: fault(c, XUD, false, 0);
        }
        break;

    case 0x100: /* the task and descriptor-table registers */
        modrm(&d);
        switch (d.reg & 7) {
        case 0: case 1:
            if (c->cpl && (c->cr4 >> 11 & 1)) fault(c, XGP, true, 0);
            rm_set(&d, d.mod == 3 ? d.osz : 2, d.reg & 1 ? c->tr.sel : c->ldtr.sel);
            break;
        case 2: PRIV(c); c->ldtr.sel = (uint16_t)rm_get(&d, 2); break;
        case 3: {
            PRIV(c);
            uint16_t sel = (uint16_t)rm_get(&d, 2);
            uint64_t e = descriptor(c, sel), hi = c->mode == 64 ? sys_rd(c, c->gdtr.base + (sel & ~7u) + 8, 8) : 0;
            if ((e >> 40 & 0x1d) != 9) fault(c, XGP, true, sel & ~3u);
            c->tr = (Seg){.sel = sel, .base = ((e >> 16 & 0xffffff) | (e >> 56 << 24)) | hi << 32, .limit = e & 0xffff};
            break;
        }
        default: cpu_unimplemented(&d);
        }
        break;
    case 0x101:
        modrm(&d);
        if (d.mod == 3) {
            switch (((d.reg & 7) << 3) | (d.rm & 7)) {
            case 0x10: /* xgetbv */
                if (!(c->cr4 >> 18 & 1)) fault(c, XUD, false, 0);
                if ((uint32_t)c->r[1]) fault(c, XGP, true, 0);
                c->r[0] = (uint32_t)c->xcr0, c->r[2] = c->xcr0 >> 32;
                break;
            case 0x11: /* xsetbv */
                if (!(c->cr4 >> 18 & 1)) fault(c, XUD, false, 0);
                PRIV(c);
                a = c->r[2] << 32 | (uint32_t)c->r[0];
                if ((uint32_t)c->r[1] || !(a & 1) || (a & ~7ull) || (a & 6) == 4) fault(c, XGP, true, 0);
                c->xcr0 = a;
                break;
            case 0x38: /* swapgs */
                if (c->mode != 64) fault(c, XUD, false, 0);
                PRIV(c);
                a = c->seg[GS].base, c->seg[GS].base = c->kgs_base, c->kgs_base = a;
                break;
            case 0x39: a = clock_now(c), c->r[0] = (uint32_t)a, c->r[2] = a >> 32, c->r[1] = c->tsc_aux; break; /* rdtscp */
            default: fault(c, XUD, false, 0);
            }
            break;
        }
        switch (d.reg & 7) {
        case 0: case 1: {
            if (c->cpl && (c->cr4 >> 11 & 1)) fault(c, XGP, true, 0);
            Seg *t = d.reg & 1 ? &c->idtr : &c->gdtr;
            uint8_t buf[10];
            memcpy(buf, &t->limit, 2), memcpy(buf + 2, &t->base, 8);
            mem_put(c, d.ea, buf, c->mode == 64 ? 10 : 6);
            break;
        }
        case 2: case 3: {
            PRIV(c);
            Seg *t = d.reg & 1 ? &c->idtr : &c->gdtr;
            t->limit = (uint32_t)mem_rd(c, d.ea, 2);
            t->base = c->mode == 64 ? mem_rd(c, d.ea + 2, 8) : mem_rd(c, d.ea + 2, 4) & (d.osz == 2 ? 0xffffff : 0xffffffff);
            break;
        }
        case 4:
            if (c->cpl && (c->cr4 >> 11 & 1)) fault(c, XGP, true, 0);
            mem_wr(c, d.ea, 2, c->cr0);
            break;
        case 7:
            PRIV(c);
            for (int u = 0; u < 2; u++)
                for (int k = 0; k < 3; k++) c->tlb[u][k][d.ea >> 12 & (TLB_N - 1)].tag = 0;
            break;
        default: cpu_unimplemented(&d);
        }
        break;
    case 0x105: /* syscall */
        if (c->mode != 64 || !(c->efer & 1)) fault(c, XUD, false, 0);
        if (c->bare) longjmp(*(jmp_buf *)c->jb, 0x102);
        c->r[1] = NEXT(&d), c->r[11] = c->rflags & ~(uint64_t)RF;
        c->rflags = (c->rflags & ~c->fmask & ~(uint64_t)RF) | 2;
        c->seg[CS] = (Seg){.sel = (uint16_t)(c->star >> 32 & 0xfffc), .limit = 0xffffffff, .attr = 0xa09b};
        c->seg[SS] = (Seg){.sel = (uint16_t)((c->star >> 32 & 0xfffc) + 8), .limit = 0xffffffff, .attr = 0xc093};
        set_cpl(c, 0);
        c->rip = c->lstar;
        return;
    case 0x107: /* sysret */
        if (c->mode != 64 || !(c->efer & 1)) fault(c, XUD, false, 0);
        PRIV(c);
        if (d.osz != 8) cpu_unimplemented(&d);
        if ((uint64_t)((int64_t)c->r[1] >> 47) + 1 > 1) fault(c, XGP, true, 0);
        c->rflags = (c->r[11] & 0x3c7fd7) | 2;
        c->seg[CS] = (Seg){.sel = (uint16_t)((c->star >> 48) + 16) | 3, .limit = 0xffffffff, .attr = 0xa0fb};
        c->seg[SS] = (Seg){.sel = (uint16_t)((c->star >> 48) + 8) | 3, .limit = 0xffffffff, .attr = 0xc0f3};
        set_cpl(c, 3);
        c->rip = c->r[1];
        return;
    case 0x106: PRIV(c); c->cr0 &= ~8ull; break;    /* clts */
    case 0x108: case 0x109: PRIV(c); break;          /* invd, wbinvd: there are no caches */
    case 0x10b: case 0x1b9: case 0x1ff: fault(c, XUD, false, 0);
    case 0x10d: case 0x118 ... 0x11f: modrm(&d); break; /* prefetches and the long no-ops, endbr64 among them */
    case 0x120: case 0x122: {
        PRIV(c);
        byte = fetch8(&d);
        int n = (byte >> 3 & 7) | (d.rex & 4) << 1, i = (byte & 7) | (d.rex & 1) << 3;
        if (op == 0x122) cr_write(c, n, c->r[i]);
        else if (n == 0 || n == 2 || n == 3 || n == 4 || n == 8) c->r[i] = n == 0 ? c->cr0 : n == 2 ? c->cr2 : n == 3 ? c->cr3 : n == 4 ? c->cr4 : c->apic.tpr >> 4;
        else fault(c, XUD, false, 0);
        break;
    }
    case 0x121: case 0x123: { /* the debug registers: kept, and nothing more */
        PRIV(c);
        byte = fetch8(&d);
        if (op == 0x123) c->dr[byte >> 3 & 7] = c->r[(byte & 7) | (d.rex & 1) << 3];
        else c->r[(byte & 7) | (d.rex & 1) << 3] = c->dr[byte >> 3 & 7];
        break;
    }
    case 0x130: PRIV(c); msr_wr(c, (uint32_t)c->r[1], c->r[2] << 32 | (uint32_t)c->r[0]); break;
    case 0x131: a = clock_now(c), c->r[0] = (uint32_t)a, c->r[2] = a >> 32; break;
    case 0x132: PRIV(c); a = msr_rd(c, (uint32_t)c->r[1]), c->r[0] = (uint32_t)a, c->r[2] = a >> 32; break;
    case 0x140 ... 0x14f:
        modrm(&d);
        a = rm_get(&d, d.osz);
        reg_set(&d, d.reg, d.osz, cond(c, (int)op & 15) ? a : reg_get(&d, d.reg, d.osz));
        break;
    case 0x180 ... 0x18f:
        a = c->mode == 64 || d.osz == 4 ? (uint64_t)(int32_t)fetch32(&d) : (uint64_t)(int16_t)fetch16(&d);
        if (cond(c, (int)op & 15)) taken = true, target = NEXT(&d) + a;
        break;
    case 0x190 ... 0x19f: modrm(&d); rm_set(&d, 1, cond(c, (int)op & 15)); break;
    case 0x1a0: case 0x1a8: push(c, c->seg[op == 0x1a0 ? FS : GS].sel, ssz); break;
    case 0x1a1: case 0x1a9: a = mem_rd(c, sp_lin(c, c->r[4]), ssz); seg_load(c, op == 0x1a1 ? FS : GS, (uint16_t)a); c->r[4] += (unsigned)ssz; break;
    case 0x1a2: {
        uint32_t out[4];
        cpuid(c, (uint32_t)c->r[0], (uint32_t)c->r[1], out);
        c->r[0] = out[0], c->r[3] = out[1], c->r[1] = out[2], c->r[2] = out[3];
        break;
    }
    case 0x1a3: case 0x1ab: case 0x1b3: case 0x1bb: case 0x1ba: { /* bt, bts, btr, btc */
        unsigned bits = (unsigned)d.osz * 8;
        int k;
        modrm(&d);
        if (op == 0x1ba) {
            if ((k = (d.reg & 7) - 4) < 0) fault(c, XUD, false, 0);
            b = fetch8(&d) & (bits - 1);
        } else {
            k = (int)(op >> 3 & 3);
            b = reg_get(&d, d.reg, d.osz);
            if (d.mod != 3) d.ea += (uint64_t)(((int64_t)(b << (64 - bits)) >> (64 - bits)) >> __builtin_ctz(bits)) * d.osz; /* the bit may be far from the address */
            b &= bits - 1;
        }
        a = k ? rmw_get(&d, d.osz) : rm_get(&d, d.osz);
        FLAGS(c, CF, a >> b & 1);
        if (k) rm_set(&d, d.osz, k == 1 ? a | 1ull << b : k == 2 ? a & ~(1ull << b) : a ^ 1ull << b);
        break;
    }
    case 0x1a4: case 0x1a5: case 0x1ac: case 0x1ad:
        modrm(&d);
        a = rmw_get(&d, d.osz);
        b = op & 1 ? c->r[1] : fetch8(&d);
        rm_set(&d, d.osz, shiftd(c, op & 8, a, reg_get(&d, d.reg, d.osz), (unsigned)b, d.osz));
        break;
    case 0x1ae:
        modrm(&d);
        if (d.mod != 3) {
            if (d.p66 || (d.reg & 7) == 7) break; /* clflush and its kin: no caches */
            fpstate_op(&d);
        } else if (d.rep == 0xf3 && (d.reg & 7) < 4) { /* rdfsbase, rdgsbase, wrfsbase, wrgsbase */
            if (c->mode != 64 || !(c->cr4 >> 16 & 1)) fault(c, XUD, false, 0);
            Seg *s = &c->seg[d.reg & 1 ? GS : FS];
            a = reg_get(&d, d.rm, d.osz);
            if (!(d.reg & 2)) reg_set(&d, d.rm, d.osz, s->base);
            else if ((uint64_t)((int64_t)a >> 47) + 1 > 1) fault(c, XGP, true, 0);
            else s->base = a;
        } else if ((d.reg & 7) < 5)
            fault(c, XUD, false, 0); /* lfence, mfence, sfence need nothing here */
        break;
    case 0x1af: modrm(&d); a = rm_get(&d, d.osz); reg_set(&d, d.reg, d.osz, imul2(c, reg_get(&d, d.reg, d.osz), a, d.osz)); break;
    case 0x1b0: case 0x1b1:
        sz = op & 1 ? d.osz : 1;
        modrm(&d);
        a = rmw_get(&d, sz);
        alu(c, 7, c->r[0], a, sz);
        if (c->rflags & ZF) rm_set(&d, sz, reg_get(&d, d.reg, sz));
        else reg_set(&d, 0, sz, a);
        break;
    case 0x1b6: case 0x1b7: case 0x1be: case 0x1bf:
        sz = op & 1 ? 2 : 1;
        modrm(&d);
        a = rm_get(&d, sz);
        if (op & 8) a = sz == 1 ? (uint64_t)(int8_t)a : (uint64_t)(int16_t)a;
        reg_set(&d, d.reg, d.osz, a);
        break;
    case 0x1b8: /* popcnt */
        if (d.rep != 0xf3) fault(c, XUD, false, 0);
        modrm(&d);
        a = rm_get(&d, d.osz);
        reg_set(&d, d.reg, d.osz, (uint64_t)__builtin_popcountll(a));
        FLAGS(c, ARITH, a ? 0 : ZF);
        break;
    case 0x1bc: case 0x1bd: { /* bsf, bsr; with F3 tzcnt, lzcnt */
        unsigned bits = (unsigned)d.osz * 8;
        modrm(&d);
        a = rm_get(&d, d.osz);
        if (d.rep == 0xf3) {
            r = !a ? bits : op & 1 ? (unsigned)__builtin_clzll(a) - (64 - bits) : (unsigned)__builtin_ctzll(a);
            FLAGS(c, CF | ZF, (a ? 0 : CF) | (r ? 0 : ZF));
            reg_set(&d, d.reg, d.osz, r);
        } else {
            FLAGS(c, ARITH, (a ? 0 : ZF) | (a ? 0 : PF));
            if (a) reg_set(&d, d.reg, d.osz, op & 1 ? 63 - (unsigned)__builtin_clzll(a) : (unsigned)__builtin_ctzll(a));
        }
        break;
    }
    case 0x1c0: case 0x1c1:
        sz = op & 1 ? d.osz : 1;
        modrm(&d);
        a = rmw_get(&d, sz), b = reg_get(&d, d.reg, sz);
        r = alu(c, 0, a, b, sz);
        reg_set(&d, d.reg, sz, a), rm_set(&d, sz, r);
        break;
    case 0x1c3: modrm(&d); mem_wr(c, d.ea, d.osz, reg_get(&d, d.reg, d.osz)); break; /* movnti */
    case 0x1c7:
        modrm(&d);
        if (d.mod == 3) {
            if ((d.reg & 7) < 6) fault(c, XUD, false, 0);
            reg_set(&d, d.rm, d.osz, d.rep == 0xf3 ? c->tsc_aux : random64()); /* rdpid; rdrand, rdseed */
            if (d.rep != 0xf3) FLAGS(c, ARITH, CF);
        } else if ((d.reg & 7) == 1) { /* cmpxchg8b, cmpxchg16b */
            sz = d.osz == 8 ? 8 : 4;
            if (sz == 8 && (d.ea & 15)) fault(c, XGP, true, 0);
            uint64_t m = MASK(sz), v[2];
            tlb(c, d.ea, W), tlb(c, d.ea + 2 * (unsigned)sz - 1, W);
            v[0] = mem_rd(c, d.ea, sz), v[1] = mem_rd(c, d.ea + (unsigned)sz, sz);
            if (v[0] == (c->r[0] & m) && v[1] == (c->r[2] & m)) {
                mem_wr(c, d.ea, sz, c->r[3]), mem_wr(c, d.ea + (unsigned)sz, sz, c->r[1]);
                c->rflags |= ZF;
            } else {
                reg_set(&d, 0, sz, v[0]), reg_set(&d, 2, sz, v[1]);
                c->rflags &= ~(uint64_t)ZF;
            }
        } else
            fault(c, XUD, false, 0);
        break;
    case 0x1c8 ... 0x1cf: {
        int i = (int)((op & 7) | (d.rex & 1) << 3);
        c->r[i] = d.osz == 8 ? __builtin_bswap64(c->r[i]) : __builtin_bswap32((uint32_t)c->r[i]);
        break;
    }
    case 0x2f0: case 0x2f1: /* movbe; with F2 crc32 */
        modrm(&d);
        if (d.rep == 0xf2) {
            sz = op & 1 ? d.osz : 1;
            a = rm_get(&d, sz);
            reg_set(&d, d.reg, d.osz == 8 ? 8 : 4, crc32c((uint32_t)c->r[d.reg], a, sz));
        } else {
            if (d.mod == 3) fault(c, XUD, false, 0);
            a = op & 1 ? reg_get(&d, d.reg, d.osz) : mem_rd(c, d.ea, d.osz);
            a = d.osz == 8 ? __builtin_bswap64(a) : d.osz == 4 ? __builtin_bswap32((uint32_t)a) : __builtin_bswap16((uint16_t)a);
            if (op & 1) mem_wr(c, d.ea, d.osz, a);
            else reg_set(&d, d.reg, d.osz, a);
        }
        break;
    case 0x2f2: case 0x2f3: case 0x2f5: case 0x2f6: case 0x2f7: case 0x3f0: { /* the bit-manipulation instructions */
        unsigned bits = d.osz == 8 ? 64 : 32;
        uint64_t m = MASK(d.osz), v;
        modrm(&d);
        if (!d.vex) {
            if (op != 0x2f6 || !pp || pp == 3) goto vector;
            sz = d.rex & 8 ? 8 : 4; /* adcx, adox: an add through one flag only */
            uint64_t flag = pp == 1 ? CF : OF, cin = c->rflags & flag ? 1 : 0;
            a = reg_get(&d, d.reg, sz), b = rm_get(&d, sz);
            unsigned __int128 s = (unsigned __int128)a + b + cin;
            reg_set(&d, d.reg, sz, (uint64_t)s);
            FLAGS(c, flag, s >> (sz * 8) & 1 ? flag : 0);
            break;
        }
        sz = d.osz, v = rm_get(&d, sz), a = reg_get(&d, d.vv, sz);
        switch (op << 4 | (unsigned)pp) {
        case 0x2f20: r = ~a & v; FLAGS(c, ARITH, szp(r, sz) & ~(uint64_t)PF); reg_set(&d, d.reg, sz, r); break; /* andn */
        case 0x2f30:
            switch (d.reg & 7) {
            case 1: r = v & (v - 1); break;  /* blsr */
            case 2: r = v ^ (v - 1); break;  /* blsmsk */
            case 3: r = v & (~v + 1); break; /* blsi */
            default: fault(c, XUD, false, 0);
            }
            r &= m;
            FLAGS(c, ARITH, (szp(r, sz) & ~(uint64_t)PF) | (((d.reg & 7) == 3) == (v != 0) ? CF : 0));
            reg_set(&d, d.vv, sz, r);
            break;
        case 0x2f50: /* bzhi */
            b = a & 0xff;
            r = b < bits ? v & ((1ull << b) - 1) : v;
            FLAGS(c, ARITH, (szp(r, sz) & ~(uint64_t)PF) | (b >= bits ? CF : 0));
            reg_set(&d, d.reg, sz, r);
            break;
        case 0x2f52: reg_set(&d, d.reg, sz, deposit(a, v, true)); break;  /* pext */
        case 0x2f53: reg_set(&d, d.reg, sz, deposit(a, v, false)); break; /* pdep */
        case 0x2f63: { /* mulx */
            unsigned __int128 p = (unsigned __int128)(c->r[2] & m) * v;
            reg_set(&d, d.vv, sz, (uint64_t)p), reg_set(&d, d.reg, sz, (uint64_t)(p >> bits));
            break;
        }
        case 0x2f70: { /* bextr */
            unsigned start = a & 0xff, len = a >> 8 & 0xff;
            r = start < bits ? v >> start : 0;
            if (len < 64) r &= (1ull << len) - 1;
            FLAGS(c, ARITH, r ? 0 : ZF);
            reg_set(&d, d.reg, sz, r);
            break;
        }
        case 0x2f71: reg_set(&d, d.reg, sz, v << (a & (bits - 1))); break;                                                    /* shlx */
        case 0x2f72: reg_set(&d, d.reg, sz, (uint64_t)((int64_t)(v << (64 - bits)) >> (64 - bits) >> (a & (bits - 1)))); break; /* sarx */
        case 0x2f73: reg_set(&d, d.reg, sz, v >> (a & (bits - 1))); break;                                                    /* shrx */
        case 0x3f03: b = fetch8(&d) & (bits - 1); reg_set(&d, d.reg, sz, b ? v >> b | v << (bits - b) : v); break;            /* rorx */
        default: fault(c, XUD, false, 0);
        }
        break;
    }
    case 0x06: case 0x07: case 0x0e: case 0x16: case 0x17: case 0x1e: case 0x1f: case 0x27: case 0x2f: case 0x37: case 0x3f:
    case 0x60: case 0x61: case 0x62: case 0x82: case 0x9a: case 0xce: case 0xd4: case 0xd5: case 0xd6: case 0xea:
        if (c->mode == 64) fault(c, XUD, false, 0); /* gone from 64-bit code; 62 would be AVX-512, which this is not */
        cpu_unimplemented(&d);
    default:
    vector:
        if (op < 0x100 || !vec_op(&d)) cpu_unimplemented(&d);
    }
done:
    if (d.again) return;
    c->rip = taken ? target : NEXT(&d);
    if (c->mode != 64) c->rip &= c->mode == 32 ? 0xffffffff : 0xffff;
}

void cpu_reset(Cpu *c)
{
    int id = c->id;
    bool bare = c->bare;
    void *jb = c->jb;
    memset(c, 0, sizeof *c);
    c->id = id, c->bare = bare, c->jb = jb;
    c->rflags = 2, c->rip = 0xfff0, c->cr0 = 0x60000010, c->mode = 16, c->xcr0 = 1, c->pat = 0x0007040600070406;
    c->seg[CS] = (Seg){.sel = 0xf000, .base = 0xffff0000, .limit = 0xffff};
    c->apic_base = LAPIC_BASE | 1 << 11 | (id ? 0 : 1 << 8);
    c->apic.id = apic_id_of(id), c->apic.svr = 0xff;
    for (unsigned i = 0; i < countof(c->apic.lvt); i++) c->apic.lvt[i] = 1 << 16;
    fp_reset(c);
}
void cpu_start(Cpu *c, unsigned vec)
{
    c->seg[CS] = (Seg){.sel = (uint16_t)(vec << 8), .base = (uint64_t)vec << 12, .limit = 0xffff};
    c->rip = 0, c->wait_sipi = false, c->halted = false;
}

int cpu_run(Cpu *c, int64_t n)
{
    jmp_buf jb;
    c->jb = &jb;
    c->turn = c->left = n;
    int v = setjmp(jb);
    if (v) { /* a fault: to the guest's handler, at the instruction that could not finish */
        c->user = c->cpl == 3;
        if (c->bare) return v - 1;
        if (c->delivering == 2) cpu_dead(c, "the guest faulted with no way to handle it (triple fault)");
        int vec = v - 1;
        if (c->delivering++) vec = XDF, c->fault_has_err = true, c->fault_err = 0;
        deliver(c, vec, c->fault_has_err, c->fault_err, false, c->rip);
        c->delivering = 0;
    }
    while (c->left > 0) {
        bool shadow = c->shadow;
        int k = 1;
        c->shadow = false;
        if (c->nmi_pending && !c->nmi_masked) {
            c->nmi_pending = false, c->nmi_masked = true;
            deliver(c, 2, false, 0, false, c->rip);
        } else if (c->irq && (c->rflags & IF) && !shadow)
            deliver(c, apic_ack(c), false, 0, false, c->rip);
        if (jit_code && c->mode == 64) { /* translated code as far as it goes; then the interpreter, for as many as it says */
            k = jit_run(c);
            cpu_flags(c);
        }
        for (; k > 0 && c->left > 0 && !c->halted; k--) {
            c->left--;
            exec(c);
            if (c->shadow || c->nmi_pending || (c->irq && (c->rflags & IF))) break; /* (what the top of this loop is there for) */
        }
        if (c->halted) break;
    }
    c->jb = nullptr;
    return -1;
}
