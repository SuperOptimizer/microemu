/* The interpreter's floating-point and vector half: x87, SSE to SSE4.2, AVX, AVX2, FMA and F16C, and the instructions
   that save and restore all of it. The arithmetic is the host's own, done under the guest's rounding mode, and what
   it raised goes into the guest's status flags; nothing is ever delivered as a fault (a guest that unmasks
   floating-point exceptions gets none). Denormals-are-zero and flush-to-zero are the host's own too, where that has them (x86-64;
   elsewhere they are accepted and ignored).

   Not here, and stopping the machine if met: MMX, the horizontal adds, the dot products, the masked moves, the
   gathers, binary-coded decimal. x87 goes through the host's long double, so its transcendental functions (fsin,
   fyl2x and theirs) are the host library's: right to the last bit or two, not bit for bit a real processor's. */
#include <fenv.h>
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef __x86_64__
#include <xmmintrin.h>
#endif
#include "emu.h"

#pragma STDC FENV_ACCESS ON
#define UD(c) fault((c), XUD, false, 0)
#define K(op, pp) ((op) * 4 + (pp))
#define LANES(l) for (int l = 0; l < n; l += 16)

static const int host_rc[4] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
static int host_now; /* the host's rounding mode, as we last left it: a fault can leave an instruction between the two below */
static unsigned host_tiny; /* and what it does with tiny numbers: MXCSR's bits 6 (a denormal operand is zero) and 15 (such a result is zero) */
#define TINY 0x8040u
static void fp_begin(int rc, uint32_t mxcsr)
{
    if (rc != host_now) fesetround(host_rc[host_now = rc]);
    feclearexcept(FE_ALL_EXCEPT);
#ifdef __x86_64__
    if ((mxcsr & TINY) != host_tiny) host_tiny = mxcsr & TINY, _mm_setcsr((_mm_getcsr() & ~TINY) | host_tiny);
#else
    (void)mxcsr, (void)host_tiny;
#endif
}
static uint32_t fp_end(void) /* what the arithmetic raised, as MXCSR's (and the x87 status word's) low bits */
{
    int e = fetestexcept(FE_ALL_EXCEPT);
    return (e & FE_INVALID ? 1u : 0) | (e & FE_DIVBYZERO ? 4u : 0) | (e & FE_OVERFLOW ? 8u : 0) | (e & FE_UNDERFLOW ? 0x10u : 0) | (e & FE_INEXACT ? 0x20u : 0);
}
#define SSE_BEGIN(c) fp_begin((int)((c)->mxcsr >> 13 & 3), (c)->mxcsr)
#define SSE_END(c) ((c)->mxcsr |= fp_end())
static void daz(const Cpu *c, Vec *v, bool wide) /* the operand as it counts, for what only looks at it: denormals are zero, if the guest wants that */
{
    if (!(c->mxcsr & 0x40)) return;
    for (int i = 0; wide && i < 4; i++) if (!(v->q[i] & 0x7ff0000000000000)) v->q[i] &= 1ull << 63;
    for (int i = 0; !wide && i < 8; i++) if (!(v->d[i] & 0x7f800000)) v->d[i] &= 1u << 31;
}
static bool snan32f(uint32_t v) { return (v & 0x7fc00000) == 0x7f800000 && (v & 0x3fffff); }
static bool qnan32f(uint32_t v) { return (v & 0x7fc00000) == 0x7fc00000; }
static bool snan64f(uint64_t v) { return (v & 0x7ff8000000000000) == 0x7ff0000000000000 && (v & 0x7ffffffffffff); }
static bool qnan64f(uint64_t v) { return (v & 0x7ff8000000000000) == 0x7ff8000000000000; }

static void src(D *d, Vec *b, int n) /* the r/m operand: a register, or n bytes of memory */
{
    if (d->mod == 3) {
        *b = d->c->v[d->rm];
        return;
    }
    memset(b, 0, sizeof *b);
    mem_get(d->c, d->ea, b, n);
}
static void aligned(D *d, int n)
{
    if (d->mod != 3 && (d->ea & (unsigned)(n - 1))) fault(d->c, XGP, true, 0);
}
static void put(D *d, const Vec *r, int n) /* a result into the reg operand; an AVX instruction clears what is above it */
{
    Vec *to = &d->c->v[d->reg];
    memcpy(to, r, (size_t)n);
    if (d->vex && n < 32) memset(to->b + n, 0, (size_t)(32 - n));
}
static void putrm(D *d, const Vec *r, int n) /* into the r/m operand */
{
    if (d->mod != 3) {
        mem_put(d->c, d->ea, r, n);
        return;
    }
    Vec *to = &d->c->v[d->rm];
    memcpy(to, r, (size_t)n);
    if (d->vex && n < 32) memset(to->b + n, 0, (size_t)(32 - n));
}
static inline int sat(int64_t v, int64_t lo, int64_t hi) { return (int)(v < lo ? lo : v > hi ? hi : v); }
static void unpack(Vec *r, const Vec *a, const Vec *b, int n, int esz, bool high)
{
    LANES(l)
        for (int i = 0; i < 8 / esz; i++) {
            int from = l + (i + (high ? 8 / esz : 0)) * esz;
            memcpy(r->b + l + 2 * i * esz, a->b + from, (size_t)esz), memcpy(r->b + l + (2 * i + 1) * esz, b->b + from, (size_t)esz);
        }
}
static void vshift(Vec *r, const Vec *a, int n, int esz, int kind, uint64_t count) /* kind: 0 left, 1 right, 2 right keeping the sign */
{
    unsigned bits = (unsigned)esz * 8;
    for (int i = 0; i < n / esz; i++) {
        uint64_t v = esz == 2 ? a->w[i] : esz == 4 ? a->d[i] : a->q[i];
        int64_t s = esz == 2 ? a->sw[i] : esz == 4 ? a->sd[i] : a->sq[i];
        v = kind == 2 ? (uint64_t)(s >> MIN(count, bits - 1)) : count >= bits ? 0 : kind ? v >> count : v << count;
        if (esz == 2) r->w[i] = (uint16_t)v;
        else if (esz == 4) r->d[i] = (uint32_t)v;
        else r->q[i] = v;
    }
}
/* The integer instructions of the shape "every element of a with the same element of b". */
#define EACH(f, e) do { for (int i = 0; i < n / (int)sizeof a->f[0]; i++) r->f[i] = (__typeof__(r->f[0]))(e); return true; } while (0)
#define A(f) a->f[i]
#define B(f) b->f[i]
static bool int_op(unsigned op, int w, Vec *r, const Vec *a, const Vec *b, int n)
{
    switch (op) {
    case 0x160: case 0x161: case 0x162: case 0x16c: unpack(r, a, b, n, op == 0x16c ? 8 : 1 << (op & 3), false); return true;
    case 0x168: case 0x169: case 0x16a: case 0x16d: unpack(r, a, b, n, op == 0x16d ? 8 : 1 << (op & 3), true); return true;
    case 0x163: case 0x167: /* packsswb, packuswb */
        LANES(l)
            for (int i = 0; i < 8; i++) {
                r->b[l + i] = (uint8_t)sat(a->sw[l / 2 + i], op == 0x163 ? -128 : 0, op == 0x163 ? 127 : 255);
                r->b[l + 8 + i] = (uint8_t)sat(b->sw[l / 2 + i], op == 0x163 ? -128 : 0, op == 0x163 ? 127 : 255);
            }
        return true;
    case 0x16b: case 0x22b: /* packssdw, packusdw */
        LANES(l)
            for (int i = 0; i < 4; i++) {
                r->w[l / 2 + i] = (uint16_t)sat(a->sd[l / 4 + i], op == 0x16b ? -32768 : 0, op == 0x16b ? 32767 : 65535);
                r->w[l / 2 + 4 + i] = (uint16_t)sat(b->sd[l / 4 + i], op == 0x16b ? -32768 : 0, op == 0x16b ? 32767 : 65535);
            }
        return true;
    case 0x164: EACH(sb, -(A(sb) > B(sb)));
    case 0x165: EACH(sw, -(A(sw) > B(sw)));
    case 0x166: EACH(sd, -(A(sd) > B(sd)));
    case 0x237: EACH(sq, -(int64_t)(A(sq) > B(sq)));
    case 0x174: EACH(sb, -(A(b) == B(b)));
    case 0x175: EACH(sw, -(A(w) == B(w)));
    case 0x176: EACH(sd, -(A(d) == B(d)));
    case 0x229: EACH(sq, -(int64_t)(A(q) == B(q)));
    case 0x1fc: EACH(b, A(b) + B(b));
    case 0x1fd: EACH(w, A(w) + B(w));
    case 0x1fe: EACH(d, A(d) + B(d));
    case 0x1d4: EACH(q, A(q) + B(q));
    case 0x1f8: EACH(b, A(b) - B(b));
    case 0x1f9: EACH(w, A(w) - B(w));
    case 0x1fa: EACH(d, A(d) - B(d));
    case 0x1fb: EACH(q, A(q) - B(q));
    case 0x1dc: EACH(b, sat(A(b) + B(b), 0, 255));
    case 0x1dd: EACH(w, sat(A(w) + B(w), 0, 65535));
    case 0x1d8: EACH(b, sat(A(b) - B(b), 0, 255));
    case 0x1d9: EACH(w, sat(A(w) - B(w), 0, 65535));
    case 0x1ec: EACH(sb, sat(A(sb) + B(sb), -128, 127));
    case 0x1ed: EACH(sw, sat(A(sw) + B(sw), -32768, 32767));
    case 0x1e8: EACH(sb, sat(A(sb) - B(sb), -128, 127));
    case 0x1e9: EACH(sw, sat(A(sw) - B(sw), -32768, 32767));
    case 0x1da: EACH(b, MIN(A(b), B(b)));
    case 0x1de: EACH(b, MAX(A(b), B(b)));
    case 0x1ea: EACH(sw, MIN(A(sw), B(sw)));
    case 0x1ee: EACH(sw, MAX(A(sw), B(sw)));
    case 0x238: EACH(sb, MIN(A(sb), B(sb)));
    case 0x239: EACH(sd, MIN(A(sd), B(sd)));
    case 0x23a: EACH(w, MIN(A(w), B(w)));
    case 0x23b: EACH(d, MIN(A(d), B(d)));
    case 0x23c: EACH(sb, MAX(A(sb), B(sb)));
    case 0x23d: EACH(sd, MAX(A(sd), B(sd)));
    case 0x23e: EACH(w, MAX(A(w), B(w)));
    case 0x23f: EACH(d, MAX(A(d), B(d)));
    case 0x1db: EACH(q, A(q) & B(q));
    case 0x1df: EACH(q, ~A(q) & B(q));
    case 0x1eb: EACH(q, A(q) | B(q));
    case 0x1ef: EACH(q, A(q) ^ B(q));
    case 0x1e0: EACH(b, (A(b) + B(b) + 1) >> 1);
    case 0x1e3: EACH(w, (A(w) + B(w) + 1) >> 1);
    case 0x1d5: EACH(w, A(sw) * B(sw));
    case 0x240: EACH(d, (uint32_t)A(d) * B(d));
    case 0x1e4: EACH(w, (uint32_t)A(w) * B(w) >> 16);
    case 0x1e5: EACH(w, A(sw) * B(sw) >> 16);
    case 0x20b: EACH(sw, ((A(sw) * B(sw) >> 14) + 1) >> 1);
    case 0x1f4: EACH(q, (uint64_t)a->d[2 * i] * b->d[2 * i]);
    case 0x228: EACH(sq, (int64_t)a->sd[2 * i] * b->sd[2 * i]);
    case 0x1f5: EACH(sd, (int64_t)a->sw[2 * i] * b->sw[2 * i] + (int64_t)a->sw[2 * i + 1] * b->sw[2 * i + 1]);
    case 0x204: EACH(sw, sat(a->b[2 * i] * b->sb[2 * i] + a->b[2 * i + 1] * b->sb[2 * i + 1], -32768, 32767));
    case 0x208: EACH(sb, B(sb) < 0 ? -A(sb) : B(sb) ? A(sb) : 0);
    case 0x209: EACH(sw, B(sw) < 0 ? -A(sw) : B(sw) ? A(sw) : 0);
    case 0x20a: EACH(sd, B(sd) < 0 ? -(int64_t)A(sd) : B(sd) ? A(sd) : 0);
    case 0x21c: EACH(sb, B(sb) < 0 ? -B(sb) : B(sb));
    case 0x21d: EACH(sw, B(sw) < 0 ? -B(sw) : B(sw));
    case 0x21e: EACH(sd, B(sd) < 0 ? -(int64_t)B(sd) : B(sd));
    case 0x1f6: /* psadbw */
        for (int i = 0; i < n / 8; i++) {
            unsigned sum = 0;
            for (int j = 0; j < 8; j++) sum += (unsigned)abs(a->b[8 * i + j] - b->b[8 * i + j]);
            r->q[i] = sum;
        }
        return true;
    case 0x200: /* pshufb */
        LANES(l)
            for (int i = 0; i < 16; i++) r->b[l + i] = b->b[l + i] & 0x80 ? 0 : a->b[l + (b->b[l + i] & 15)];
        return true;
    case 0x1d1: case 0x1d2: case 0x1d3: vshift(r, a, n, 1 << (op & 3), 1, b->q[0]); return true;
    case 0x1e1: case 0x1e2: vshift(r, a, n, 1 << (op & 3), 2, b->q[0]); return true;
    case 0x1f1: case 0x1f2: case 0x1f3: vshift(r, a, n, 1 << (op & 3), 0, b->q[0]); return true;
    case 0x245: case 0x246: case 0x247: /* the shifts by a count for each element */
        for (int i = 0; i < n / (w ? 8 : 4); i++) {
            Vec one = {0}, out;
            if (w) one.q[0] = a->q[i];
            else one.d[0] = a->d[i];
            vshift(&out, &one, w ? 8 : 4, w ? 8 : 4, op == 0x245 ? 1 : op == 0x246 ? 2 : 0, w ? b->q[i] : b->d[i]);
            if (w) r->q[i] = out.q[0];
            else r->d[i] = out.d[0];
        }
        return true;
    }
    return false;
}

static inline bool snan32(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return (u & 0x7fc00000) == 0x7f800000 && (u & 0x3fffff);
}
static inline bool snan64(double f)
{
    uint64_t u;
    memcpy(&u, &f, 8);
    return (u & 0x7ff8000000000000) == 0x7ff0000000000000 && (u & 0x7ffffffffffff);
}
/* add, mul, sub, min, div, max, sqrt and the two reciprocals: packed or scalar (pp 2, 3), single or double (pp odd). */
static bool fp_arith(unsigned op, int pp, const Vec *a, const Vec *b, Vec *r, int n)
{
    int count = pp >= 2 ? 1 : n / (pp & 1 ? 8 : 4);
    *r = *a;
    for (int i = 0; i < count; i++) {
        if (pp & 1) {
            double x = a->g[i], y = b->g[i];
            switch (op) {
            case 0x151: r->g[i] = sqrt(y); break;
            case 0x158: r->g[i] = x + y; break;
            case 0x159: r->g[i] = x * y; break;
            case 0x15c: r->g[i] = x - y; break;
            case 0x15d: r->g[i] = x < y ? x : y; break;
            case 0x15e: r->g[i] = x / y; break;
            case 0x15f: r->g[i] = x > y ? x : y; break;
            default: return false;
            }
        } else {
            float x = a->f[i], y = b->f[i];
            switch (op) {
            case 0x151: r->f[i] = sqrtf(y); break;
            case 0x152: r->f[i] = 1 / sqrtf(y); break; /* a real one is a 12-bit estimate; this is the exact value */
            case 0x153: r->f[i] = 1 / y; break;
            case 0x158: r->f[i] = x + y; break;
            case 0x159: r->f[i] = x * y; break;
            case 0x15c: r->f[i] = x - y; break;
            case 0x15d: r->f[i] = x < y ? x : y; break;
            case 0x15e: r->f[i] = x / y; break;
            case 0x15f: r->f[i] = x > y ? x : y; break;
            default: return false;
            }
        }
    }
    return true;
}
static bool fp_cmp(Cpu *c, double x, double y, bool snan, int pred)
{
    static const uint8_t when[16] = {2, 1, 3, 8, 13, 14, 12, 7, 10, 9, 11, 0, 5, 6, 4, 15}; /* bits: less, equal, greater, unordered */
    bool un = isunordered(x, y);
    int rel = un ? 8 : x < y ? 1 : x == y ? 2 : 4;
    static const uint16_t loud = 0x6666; /* the predicates that mind a quiet NaN, in their first sixteen */
    if (un && (snan || ((loud >> (pred & 15) & 1) != (pred >> 4 & 1)))) c->mxcsr |= 1;
    return when[pred & 15] & rel;
}
static int64_t fp_int(Cpu *c, double v, bool chop, bool wide)
{
    double t = chop ? trunc(v) : nearbyint(v); /* (neither says "inexact" itself: out of range, the processor does not) */
    if (wide ? !(t >= -0x1p63 && t < 0x1p63) : !(t >= -0x1p31 && t < 0x1p31)) {
        c->mxcsr |= 1;
        return wide ? INT64_MIN : INT32_MIN;
    }
    if (t != v) c->mxcsr |= 0x20;
    return (int64_t)t;
}
static double fp_round(double v, int imm, bool single)
{
    switch (imm & 4 ? 4 : imm & 3) {
    case 0: return single ? roundevenf((float)v) : roundeven(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    case 3: return trunc(v);
    default: return single ? nearbyintf((float)v) : nearbyint(v);
    }
}
/* The string comparisons of SSE4.2, four instructions of one shape. a is the register (the set, the ranges, or the
   string looked for), b the string looked through. */
static void strcmp4(D *d, const Vec *a, const Vec *b, uint8_t imm)
{
    Cpu *c = d->c;
    bool wide = imm & 1, sign = imm & 2, index = d->op & 1, implicit = d->op & 2;
    int upper = wide ? 8 : 16, la = upper, lb = upper;
    int32_t ea[16], eb[16];
    for (int i = 0; i < upper; i++) {
        ea[i] = wide ? (sign ? a->sw[i] : a->w[i]) : (sign ? a->sb[i] : a->b[i]);
        eb[i] = wide ? (sign ? b->sw[i] : b->w[i]) : (sign ? b->sb[i] : b->b[i]);
    }
    if (implicit) {
        for (la = 0; la < upper && ea[la]; la++) {}
        for (lb = 0; lb < upper && eb[lb]; lb++) {}
    } else {
        int64_t x = d->osz == 8 ? (int64_t)c->r[0] : (int32_t)c->r[0], y = d->osz == 8 ? (int64_t)c->r[2] : (int32_t)c->r[2];
        la = (int)MIN(x < 0 ? -x : x, upper), lb = (int)MIN(y < 0 ? -y : y, upper);
    }
    uint32_t res = 0, all = (1u << upper) - 1;
    for (int j = 0; j < upper; j++) {
        bool hit = false;
        switch (imm >> 2 & 3) {
        case 0:
            for (int i = 0; i < la && j < lb; i++) hit |= eb[j] == ea[i];
            break;
        case 1:
            for (int i = 0; i + 1 < la && j < lb; i += 2) hit |= eb[j] >= ea[i] && eb[j] <= ea[i + 1];
            break;
        case 2: hit = j >= la || j >= lb ? j >= la && j >= lb : ea[j] == eb[j]; break;
        default:
            hit = true;
            for (int i = 0; i < la && i + j < upper && hit; i++) hit = i + j < lb && ea[i] == eb[i + j]; /* what would run off the end counts as found */
        }
        res |= (uint32_t)hit << j;
    }
    if (imm & 0x10) res ^= imm & 0x20 ? (1u << lb) - 1 : all;
    if (index)
        c->r[1] = !res ? (unsigned)upper : imm & 0x40 ? 31 - (unsigned)__builtin_clz(res) : (unsigned)__builtin_ctz(res);
    else {
        Vec m = {0};
        if (!(imm & 0x40)) m.d[0] = res;
        else
            for (int i = 0; i < upper; i++)
                if (wide) m.w[i] = res >> i & 1 ? 0xffff : 0;
                else m.b[i] = res >> i & 1 ? 0xff : 0;
        memcpy(&c->v[0], &m, 16);
        if (d->vex) memset(c->v[0].b + 16, 0, 16);
    }
    c->rflags = (c->rflags & ~(uint64_t)(CF | PF | AF | ZF | SF | OF)) | (res ? CF : 0) | (lb < upper ? ZF : 0) | (la < upper ? SF : 0) | (res & 1 ? OF : 0);
}

bool vec_op(D *d)
{
    Cpu *c = d->c;
    unsigned op = d->op;
    int pp = d->rep == 0xf3 ? 2 : d->rep == 0xf2 ? 3 : d->p66, n = d->vex && d->vl ? 32 : 16, w = d->rex >> 3 & 1;
    uint8_t imm;
    Vec a, b, r = {0};
    if (!(c->cr4 >> 9 & 1) || (c->cr0 & 4) || (d->vex && (!(c->cr4 >> 18 & 1) || (c->xcr0 & 6) != 6))) UD(c);
    if (c->cr0 & 8) fault(c, XNM, false, 0);
    if (op == 0x177) { /* emms; vzeroupper, vzeroall */
        if (!d->vex) c->ftw = 0;
        else
            for (int i = 0; i < 16; i++) memset(c->v[i].b + (d->vl ? 0 : 16), 0, d->vl ? 32 : 16);
        return true;
    }
    modrm(d);
    if (op == 0x1ae) { /* ldmxcsr and stmxcsr in their AVX spelling */
        if (d->mod == 3 || (d->reg & 6) != 2) UD(c);
        fpstate_op(d);
        return true;
    }
    a = d->vex ? c->v[d->vv] : c->v[d->reg];

    if (op >= 0x151 && op <= 0x15f && op != 0x15a && op != 0x15b) {
        if (op >= 0x154 && op <= 0x157) { /* and, andn, or, xor: the bits, whatever they mean */
            if (pp > 1) return false;
            src(d, &b, n);
            for (int i = 0; i < n / 8; i++) r.q[i] = op == 0x154 ? a.q[i] & b.q[i] : op == 0x155 ? ~a.q[i] & b.q[i] : op == 0x156 ? a.q[i] | b.q[i] : a.q[i] ^ b.q[i];
            put(d, &r, n);
            return true;
        }
        if (!d->vex && pp < 2) aligned(d, 16);
        src(d, &b, pp == 2 ? 4 : pp == 3 ? 8 : n);
        SSE_BEGIN(c);
        Vec x = a, y = b;
        if (op == 0x15d || op == 0x15f) daz(c, &x, pp & 1), daz(c, &y, pp & 1);
        bool ok = fp_arith(op, pp, &x, &y, &r, n);
        if (ok && pp >= 2) memcpy(r.b + (pp == 2 ? 4 : 8), a.b + (pp == 2 ? 4 : 8), (size_t)(pp == 2 ? 12 : 8)); /* (what is above a scalar is as it was) */
        SSE_END(c);
        if (ok) put(d, &r, pp >= 2 ? 16 : n);
        return ok;
    }
    if (d->vex && op >= 0x296 && op <= 0x2bf && (op & 15) >= 6 && pp == 1) { /* fused multiply-add, in its thirty-odd spellings */
        int order = (int)(op >> 4 & 3), kind = (int)(op & 15); /* order: 1 is 132, 2 is 213, 3 is 231 */
        bool scalar = kind >= 8 && (kind & 1);
        src(d, &b, scalar ? (w ? 8 : 4) : n);
        Vec o1 = c->v[d->reg];
        r = o1;
        SSE_BEGIN(c);
        for (int i = 0; i < (scalar ? 1 : n / (w ? 8 : 4)); i++) {
            uint64_t p1 = w ? o1.q[i] : o1.d[i], p2 = w ? a.q[i] : a.d[i], p3 = w ? b.q[i] : b.d[i], t[3]; /* t: x * y + z */
            if (order == 1) t[0] = p1, t[1] = p3, t[2] = p2;
            else if (order == 2) t[0] = p2, t[1] = p1, t[2] = p3;
            else t[0] = p2, t[1] = p3, t[2] = p1;
            /* a NaN among them is the answer as it stands, made quiet: the first of x, y and z, and no sign is turned */
            int nan = -1;
            for (int k = 2; k >= 0; k--)
                if (w ? snan64f(t[k]) || qnan64f(t[k]) : snan32f((uint32_t)t[k]) || qnan32f((uint32_t)t[k])) {
                    nan = k;
                    if (w ? snan64f(t[k]) : snan32f((uint32_t)t[k])) c->mxcsr |= 1;
                }
            if (nan >= 0) {
                if (w) r.q[i] = t[nan] | 1ull << 51;
                else r.d[i] = (uint32_t)t[nan] | 1u << 22;
                continue;
            }
            bool negmul = kind >= 12, sub = kind < 8 ? (kind == 6) == !(i & 1) : kind & 2;
            if (kind >= 12) sub = kind >= 14;
            if (w) {
                double x, y, z;
                memcpy(&x, &t[0], 8), memcpy(&y, &t[1], 8), memcpy(&z, &t[2], 8);
                r.g[i] = fma(negmul ? -x : x, y, sub ? -z : z);
            } else {
                float x, y, z;
                memcpy(&x, &t[0], 4), memcpy(&y, &t[1], 4), memcpy(&z, &t[2], 4);
                r.f[i] = fmaf(negmul ? -x : x, y, sub ? -z : z);
            }
        }
        SSE_END(c);
        put(d, &r, scalar ? 16 : n);
        return true;
    }

    switch (K(op, (unsigned)pp)) {
    case K(0x110, 0): case K(0x110, 1): case K(0x16f, 2): case K(0x1f0, 3): /* movups, movupd, movdqu, lddqu */
        src(d, &b, n), put(d, &b, n);
        return true;
    case K(0x128, 0): case K(0x128, 1): case K(0x16f, 1): case K(0x22a, 1): /* movaps, movapd, movdqa, movntdqa */
        aligned(d, n), src(d, &b, n), put(d, &b, n);
        return true;
    case K(0x111, 0): case K(0x111, 1): case K(0x17f, 2): putrm(d, &c->v[d->reg], n); return true;
    case K(0x129, 0): case K(0x129, 1): case K(0x17f, 1): case K(0x12b, 0): case K(0x12b, 1): case K(0x1e7, 1):
        aligned(d, n), putrm(d, &c->v[d->reg], n);
        return true;
    case K(0x110, 2): case K(0x110, 3): /* movss, movsd to a register */
        if (d->mod == 3) r = a, memcpy(&r, &c->v[d->rm], pp == 2 ? 4 : 8);
        else mem_get(c, d->ea, &r, pp == 2 ? 4 : 8);
        put(d, &r, 16);
        return true;
    case K(0x111, 2): case K(0x111, 3):
        if (d->mod != 3) {
            mem_put(c, d->ea, &c->v[d->reg], pp == 2 ? 4 : 8);
            return true;
        }
        r = d->vex ? a : c->v[d->rm];
        memcpy(&r, &c->v[d->reg], pp == 2 ? 4 : 8);
        putrm(d, &r, 16);
        return true;
    case K(0x112, 0): case K(0x112, 1): case K(0x116, 0): case K(0x116, 1): /* movlps, movhlps, movlpd; movhps, movlhps, movhpd */
        if (d->mod == 3 && pp) UD(c);
        r = a;
        r.q[op == 0x116] = d->mod == 3 ? c->v[d->rm].q[op != 0x116] : mem_rd(c, d->ea, 8);
        put(d, &r, 16);
        return true;
    case K(0x113, 0): case K(0x113, 1): case K(0x117, 0): case K(0x117, 1):
        if (d->mod == 3) UD(c);
        mem_wr(c, d->ea, 8, c->v[d->reg].q[op == 0x117]);
        return true;
    case K(0x112, 3): /* movddup */
        src(d, &b, n == 16 ? 8 : 32);
        for (int i = 0; i < n / 16; i++) r.q[2 * i] = r.q[2 * i + 1] = b.q[2 * i];
        put(d, &r, n);
        return true;
    case K(0x112, 2): case K(0x116, 2): /* movsldup, movshdup */
        src(d, &b, n);
        for (int i = 0; i < n / 8; i++) r.d[2 * i] = r.d[2 * i + 1] = b.d[2 * i + (op == 0x116)];
        put(d, &r, n);
        return true;
    case K(0x114, 0): case K(0x114, 1): case K(0x115, 0): case K(0x115, 1): /* unpcklps and theirs */
        src(d, &b, n), unpack(&r, &a, &b, n, pp ? 8 : 4, op == 0x115), put(d, &r, n);
        return true;
    case K(0x16e, 1): /* movd, movq from a general register */
        r.q[0] = d->mod == 3 ? reg_get(d, d->rm, w ? 8 : 4) : mem_rd(c, d->ea, w ? 8 : 4);
        put(d, &r, 16);
        return true;
    case K(0x17e, 1):
        if (d->mod == 3) reg_set(d, d->rm, w ? 8 : 4, c->v[d->reg].q[0]);
        else mem_wr(c, d->ea, w ? 8 : 4, c->v[d->reg].q[0]);
        return true;
    case K(0x17e, 2): /* movq */
        r.q[0] = d->mod == 3 ? c->v[d->rm].q[0] : mem_rd(c, d->ea, 8);
        put(d, &r, 16);
        return true;
    case K(0x1d6, 1):
        r.q[0] = c->v[d->reg].q[0];
        if (d->mod == 3) putrm(d, &r, 16);
        else mem_wr(c, d->ea, 8, r.q[0]);
        return true;
    case K(0x150, 0): case K(0x150, 1): case K(0x1d7, 1): { /* movmskps, movmskpd, pmovmskb */
        if (d->mod != 3) UD(c);
        uint32_t m = 0;
        b = c->v[d->rm];
        for (int i = 0; i < n; i++)
            if (op == 0x1d7) m |= (uint32_t)(b.b[i] >> 7) << i;
            else if (pp && i < n / 8) m |= (uint32_t)(b.q[i] >> 63) << i;
            else if (!pp && i < n / 4) m |= (b.d[i] >> 31) << i;
        reg_set(d, d->reg, 4, m);
        return true;
    }
    case K(0x12a, 2): case K(0x12a, 3): { /* cvtsi2ss, cvtsi2sd */
        int64_t v = (int64_t)(d->mod == 3 ? reg_get(d, d->rm, w ? 8 : 4) : mem_rd(c, d->ea, w ? 8 : 4));
        if (!w) v = (int32_t)v;
        r = a;
        SSE_BEGIN(c);
        if (pp == 2) r.f[0] = (float)v;
        else r.g[0] = (double)v;
        SSE_END(c);
        put(d, &r, 16);
        return true;
    }
    case K(0x12c, 2): case K(0x12c, 3): case K(0x12d, 2): case K(0x12d, 3): { /* cvttss2si and the three like it */
        src(d, &b, pp == 2 ? 4 : 8);
        SSE_BEGIN(c);
        int64_t v = fp_int(c, pp == 2 ? b.f[0] : b.g[0], op == 0x12c, w);
        SSE_END(c);
        reg_set(d, d->reg, w ? 8 : 4, (uint64_t)v);
        return true;
    }
    case K(0x12e, 0): case K(0x12e, 1): case K(0x12f, 0): case K(0x12f, 1): { /* ucomiss, ucomisd, comiss, comisd */
        src(d, &b, pp ? 8 : 4);
        a = c->v[d->reg];
        SSE_BEGIN(c);
        double x = pp ? a.g[0] : a.f[0], y = pp ? b.g[0] : b.f[0];
        bool un = isunordered(x, y);
        if (un && (op == 0x12f || (pp ? snan64(a.g[0]) || snan64(b.g[0]) : snan32(a.f[0]) || snan32(b.f[0])))) c->mxcsr |= 1;
        c->rflags = (c->rflags & ~(uint64_t)(CF | PF | AF | ZF | SF | OF)) | (un ? ZF | PF | CF : x < y ? CF : x == y ? ZF : 0);
        return true;
    }
    case K(0x15a, 0): /* cvtps2pd */
        src(d, &b, n / 2);
        SSE_BEGIN(c);
        for (int i = 0; i < n / 8; i++) r.g[i] = b.f[i];
        SSE_END(c);
        put(d, &r, n);
        return true;
    case K(0x15a, 1): /* cvtpd2ps */
        src(d, &b, n);
        SSE_BEGIN(c);
        for (int i = 0; i < n / 8; i++) r.f[i] = (float)b.g[i];
        SSE_END(c);
        put(d, &r, 16), memset(c->v[d->reg].b + n / 2, 0, (size_t)(16 - n / 2));
        return true;
    case K(0x15a, 2): case K(0x15a, 3): /* cvtss2sd, cvtsd2ss */
        src(d, &b, pp == 2 ? 4 : 8);
        r = a;
        SSE_BEGIN(c);
        if (pp == 2) r.g[0] = b.f[0];
        else r.f[0] = (float)b.g[0];
        SSE_END(c);
        put(d, &r, 16);
        return true;
    case K(0x15b, 0): case K(0x15b, 1): case K(0x15b, 2): /* cvtdq2ps, cvtps2dq, cvttps2dq */
        src(d, &b, n);
        SSE_BEGIN(c);
        for (int i = 0; i < n / 4; i++)
            if (pp == 0) r.f[i] = (float)b.sd[i];
            else r.sd[i] = (int32_t)fp_int(c, b.f[i], pp == 2, false);
        SSE_END(c);
        put(d, &r, n);
        return true;
    case K(0x1e6, 2): /* cvtdq2pd */
        src(d, &b, n / 2);
        for (int i = 0; i < n / 8; i++) r.g[i] = b.sd[i];
        put(d, &r, n);
        return true;
    case K(0x1e6, 1): case K(0x1e6, 3): /* cvttpd2dq, cvtpd2dq */
        src(d, &b, n);
        SSE_BEGIN(c);
        for (int i = 0; i < n / 8; i++) r.sd[i] = (int32_t)fp_int(c, b.g[i], pp == 1, false);
        SSE_END(c);
        put(d, &r, 16), memset(c->v[d->reg].b + n / 2, 0, (size_t)(16 - n / 2));
        return true;
    case K(0x1c2, 0): case K(0x1c2, 1): case K(0x1c2, 2): case K(0x1c2, 3): { /* cmpps and theirs */
        src(d, &b, pp == 2 ? 4 : pp == 3 ? 8 : n);
        imm = fetch8(d) & (d->vex ? 31 : 7);
        r = a;
        SSE_BEGIN(c);
        for (int i = 0; i < (pp >= 2 ? 1 : n / (pp & 1 ? 8 : 4)); i++)
            if (pp & 1) r.q[i] = fp_cmp(c, a.g[i], b.g[i], snan64(a.g[i]) || snan64(b.g[i]), imm) ? ~0ull : 0;
            else r.d[i] = fp_cmp(c, a.f[i], b.f[i], snan32(a.f[i]) || snan32(b.f[i]), imm) ? ~0u : 0;
        put(d, &r, pp >= 2 ? 16 : n);
        return true;
    }
    case K(0x1c6, 0): case K(0x1c6, 1): /* shufps, shufpd */
        src(d, &b, n), imm = fetch8(d);
        LANES(l)
            if (pp) r.q[l / 8] = a.q[l / 8 + (imm >> (l / 8) & 1)], r.q[l / 8 + 1] = b.q[l / 8 + (imm >> (l / 8 + 1) & 1)];
            else {
                r.d[l / 4] = a.d[l / 4 + (imm & 3)], r.d[l / 4 + 1] = a.d[l / 4 + (imm >> 2 & 3)];
                r.d[l / 4 + 2] = b.d[l / 4 + (imm >> 4 & 3)], r.d[l / 4 + 3] = b.d[l / 4 + (imm >> 6)];
            }
        put(d, &r, n);
        return true;
    case K(0x170, 1): case K(0x170, 2): case K(0x170, 3): /* pshufd, pshufhw, pshuflw */
        src(d, &b, n), imm = fetch8(d);
        r = b;
        LANES(l)
            for (int i = 0; i < 4; i++)
                if (pp == 1) r.d[l / 4 + i] = b.d[l / 4 + (imm >> 2 * i & 3)];
                else r.w[l / 2 + (pp == 2 ? 4 : 0) + i] = b.w[l / 2 + (pp == 2 ? 4 : 0) + (imm >> 2 * i & 3)];
        put(d, &r, n);
        return true;
    case K(0x171, 1): case K(0x172, 1): case K(0x173, 1): { /* the shifts by a constant */
        if (d->mod != 3) UD(c);
        int esz = 1 << (op & 3), kind = d->reg & 7;
        imm = fetch8(d);
        b = c->v[d->rm];
        if (op == 0x173 && (kind == 3 || kind == 7)) { /* psrldq, pslldq: by bytes, each half of 256 bits on its own */
            LANES(l)
                for (int i = 0; i < 16; i++) {
                    int from = kind == 3 ? i + imm : i - imm;
                    r.b[l + i] = from >= 0 && from < 16 ? b.b[l + from] : 0;
                }
        } else if (kind == 2 || kind == 6 || (kind == 4 && op != 0x173))
            vshift(&r, &b, n, esz, kind == 2 ? 1 : kind == 4 ? 2 : 0, imm);
        else
            UD(c);
        Vec *to = &c->v[d->vex ? d->vv : d->rm];
        memcpy(to, &r, (size_t)n);
        if (d->vex && n < 32) memset(to->b + n, 0, (size_t)(32 - n));
        return true;
    }
    case K(0x1c4, 1): case K(0x320, 1): case K(0x322, 1): { /* pinsrw, pinsrb, pinsrd or pinsrq */
        int k = op == 0x1c4 ? 2 : op == 0x320 ? 1 : w ? 8 : 4;
        uint64_t v = d->mod == 3 ? reg_get(d, d->rm, k == 8 ? 8 : 4) : mem_rd(c, d->ea, k);
        imm = fetch8(d);
        r = a;
        memcpy(r.b + (imm & (16 / k - 1)) * k, &v, (size_t)k);
        put(d, &r, 16);
        return true;
    }
    case K(0x1c5, 1): /* pextrw to a register */
        if (d->mod != 3) UD(c);
        imm = fetch8(d);
        reg_set(d, d->reg, 4, c->v[d->rm].w[imm & 7]);
        return true;
    case K(0x314, 1): case K(0x315, 1): case K(0x316, 1): case K(0x317, 1): { /* pextrb, pextrw, pextrd or pextrq, extractps */
        int k = op == 0x314 ? 1 : op == 0x315 ? 2 : op == 0x316 && w ? 8 : 4;
        uint64_t v = 0;
        imm = fetch8(d);
        memcpy(&v, c->v[d->reg].b + (imm & (16 / k - 1)) * k, (size_t)k);
        if (d->mod == 3) reg_set(d, d->rm, k == 8 ? 8 : 4, v);
        else mem_wr(c, d->ea, k, v);
        return true;
    }
    case K(0x321, 1): /* insertps */
        imm = fetch8(d);
        r = a;
        r.d[imm >> 4 & 3] = d->mod == 3 ? c->v[d->rm].d[imm >> 6] : (uint32_t)mem_rd(c, d->ea, 4);
        for (int i = 0; i < 4; i++)
            if (imm >> i & 1) r.d[i] = 0;
        put(d, &r, 16);
        return true;
    case K(0x217, 1): { /* ptest */
        src(d, &b, n);
        a = c->v[d->reg];
        uint64_t zf = 0, cf = 0;
        for (int i = 0; i < n / 8; i++) zf |= a.q[i] & b.q[i], cf |= ~a.q[i] & b.q[i];
        c->rflags = (c->rflags & ~(uint64_t)(CF | PF | AF | ZF | SF | OF)) | (zf ? 0 : ZF) | (cf ? 0 : CF);
        return true;
    }
    case K(0x220, 1) ... K(0x225, 1): case K(0x230, 1) ... K(0x235, 1): { /* pmovsx, pmovzx */
        static const uint8_t from[6] = {1, 1, 1, 2, 2, 4}, to[6] = {2, 4, 8, 4, 8, 8};
        if (pp != 1) return false;
        int f = from[op & 7], t = to[op & 7];
        src(d, &b, n * f / t);
        for (int i = 0; i < n / t; i++) {
            int64_t v = f == 1 ? b.sb[i] : f == 2 ? b.sw[i] : b.sd[i];
            if (op & 0x10) v &= (int64_t)(f == 1 ? 0xff : f == 2 ? 0xffff : 0xffffffff);
            memcpy(r.b + i * t, &v, (size_t)t);
        }
        put(d, &r, n);
        return true;
    }
    case K(0x210, 1): case K(0x214, 1): case K(0x215, 1): case K(0x34a, 1): case K(0x34b, 1): case K(0x34c, 1): { /* the blends by a mask register */
        src(d, &b, n);
        Vec m = d->vex ? c->v[fetch8(d) >> 4] : c->v[0];
        int esz = (op & 15) == 0 || op == 0x34c ? 1 : (op & 15) == 4 || op == 0x34a ? 4 : 8;
        for (int i = 0; i < n; i += esz) memcpy(r.b + i, ((m.b[i + esz - 1] & 0x80) ? b.b : a.b) + i, (size_t)esz);
        put(d, &r, n);
        return true;
    }
    case K(0x302, 1): case K(0x30c, 1): case K(0x30d, 1): case K(0x30e, 1): { /* vpblendd, blendps, blendpd, pblendw: by a constant */
        src(d, &b, n), imm = fetch8(d);
        int esz = op == 0x30d ? 8 : op == 0x30e ? 2 : 4;
        for (int i = 0; i < n / esz; i++) memcpy(r.b + i * esz, ((imm >> (i & 7) & 1) ? b.b : a.b) + i * esz, (size_t)esz);
        put(d, &r, n);
        return true;
    }
    case K(0x30f, 1): /* palignr */
        src(d, &b, n), imm = fetch8(d);
        LANES(l)
            for (int i = 0; i < 16; i++) r.b[l + i] = i + imm < 16 ? b.b[l + i + imm] : i + imm < 32 ? a.b[l + i + imm - 16] : 0;
        put(d, &r, n);
        return true;
    case K(0x218, 1): case K(0x258, 1): case K(0x219, 1): case K(0x259, 1): case K(0x278, 1): case K(0x279, 1): { /* one element, everywhere */
        int esz = op == 0x278 ? 1 : op == 0x279 ? 2 : (op & 1) ? 8 : 4;
        src(d, &b, esz);
        for (int i = 0; i < n; i += esz) memcpy(r.b + i, b.b, (size_t)esz);
        put(d, &r, n);
        return true;
    }
    case K(0x21a, 1): case K(0x25a, 1): /* vbroadcastf128, vbroadcasti128 */
        src(d, &b, 16);
        memcpy(r.b, b.b, 16), memcpy(r.b + 16, b.b, 16);
        put(d, &r, 32);
        return true;
    case K(0x318, 1): case K(0x338, 1): /* vinsertf128, vinserti128 */
        src(d, &b, 16), imm = fetch8(d);
        r = a;
        memcpy(r.b + 16 * (imm & 1), b.b, 16);
        put(d, &r, 32);
        return true;
    case K(0x319, 1): case K(0x339, 1): /* vextractf128, vextracti128 */
        imm = fetch8(d);
        memcpy(r.b, c->v[d->reg].b + 16 * (imm & 1), 16);
        putrm(d, &r, 16);
        return true;
    case K(0x306, 1): case K(0x346, 1): /* vperm2f128, vperm2i128 */
        src(d, &b, 32), imm = fetch8(d);
        for (int h = 0; h < 2; h++)
            if (!(imm >> (4 * h + 3) & 1)) memcpy(r.b + 16 * h, ((imm >> (4 * h + 1) & 1) ? b.b : a.b) + 16 * (imm >> 4 * h & 1), 16);
        put(d, &r, 32);
        return true;
    case K(0x300, 1): case K(0x301, 1): /* vpermq, vpermpd */
        src(d, &b, 32), imm = fetch8(d);
        for (int i = 0; i < 4; i++) r.q[i] = b.q[imm >> 2 * i & 3];
        put(d, &r, 32);
        return true;
    case K(0x216, 1): case K(0x236, 1): /* vpermps, vpermd */
        src(d, &b, 32);
        for (int i = 0; i < 8; i++) r.d[i] = b.d[a.d[i] & 7];
        put(d, &r, 32);
        return true;
    case K(0x20c, 1): case K(0x20d, 1): case K(0x304, 1): case K(0x305, 1): /* vpermilps, vpermilpd: by a register, by a constant */
        src(d, &b, n), imm = op >> 8 == 3 ? fetch8(d) : 0;
        LANES(l)
            for (int i = 0; i < 4; i++)
                if (op == 0x20c) r.d[l / 4 + i] = a.d[l / 4 + (b.d[l / 4 + i] & 3)];
                else if (op == 0x304) r.d[l / 4 + i] = b.d[l / 4 + (imm >> 2 * i & 3)];
                else if (i < 2) r.q[l / 8 + i] = op == 0x20d ? a.q[l / 8 + (b.q[l / 8 + i] >> 1 & 1)] : b.q[l / 8 + (imm >> (l / 8 + i) & 1)];
        put(d, &r, n);
        return true;
    case K(0x308, 1): case K(0x309, 1): case K(0x30a, 1): case K(0x30b, 1): { /* roundps, roundpd, roundss, roundsd */
        bool dbl = op & 1, scalar = op >= 0x30a;
        src(d, &b, scalar ? (dbl ? 8 : 4) : n), imm = fetch8(d);
        r = scalar ? a : b;
        fp_begin((int)(c->mxcsr >> 13 & 3), 0), daz(c, &b, dbl); /* (it flushes no result) */
        for (int i = 0; i < (scalar ? 1 : n / (dbl ? 8 : 4)); i++)
            if (dbl) r.g[i] = fp_round(b.g[i], imm, false);
            else r.f[i] = (float)fp_round(b.f[i], imm, true);
        c->mxcsr |= fp_end() & 1; /* only "invalid": whether it was exact, a real one says and this does not */
        put(d, &r, scalar ? 16 : n);
        return true;
    }
    case K(0x360, 1): case K(0x361, 1): case K(0x362, 1): case K(0x363, 1): /* pcmpestrm, pcmpestri, pcmpistrm, pcmpistri */
        src(d, &b, 16), imm = fetch8(d);
        strcmp4(d, &c->v[d->reg], &b, imm);
        return true;
    case K(0x213, 1): /* vcvtph2ps */
        src(d, &b, n / 2);
        for (int i = 0; i < n / 4; i++) {
            _Float16 h;
            memcpy(&h, &b.w[i], 2);
            r.f[i] = (float)h;
            if ((b.w[i] & 0x7e00) == 0x7c00 && (b.w[i] & 0x1ff)) c->mxcsr |= 1; /* a signalling NaN */
        }
        put(d, &r, n);
        return true;
    case K(0x31d, 1): { /* vcvtps2ph */
        imm = fetch8(d);
        a = c->v[d->reg];
        int rc = imm & 4 ? (int)(c->mxcsr >> 13 & 3) : imm & 3;
        fp_begin(rc, 0), daz(c, &a, false); /* (it flushes no result) */
        for (int i = 0; i < n / 4; i++) {
            _Float16 h = (_Float16)a.f[i];
            memcpy(&r.w[i], &h, 2);
        }
        c->mxcsr |= fp_end();
        if (d->mod == 3) putrm(d, &r, 16);
        else mem_put(c, d->ea, &r, n / 2);
        return true;
    }
    }
    if (pp == 1) { /* what is left: the plain integer instructions */
        bool count = (op >= 0x1d1 && op <= 0x1d3) || op == 0x1e1 || op == 0x1e2 || (op >= 0x1f1 && op <= 0x1f3);
        if (!d->vex) aligned(d, 16);
        src(d, &b, count ? 16 : n);
        if (int_op(op, w, &r, &a, &b, n)) {
            put(d, &r, n);
            return true;
        }
    }
    return false;
}

/* x87. A register is kept as its ten bytes and worked on as the host's long double. */
static_assert(LDBL_MANT_DIG == 64, "x87 arithmetic here is the host's long double, which must be the x87's own format");
static long double ld(const F80 *x)
{
    long double v = 0;
    memcpy(&v, x, 10);
    return v;
}
static F80 f80(long double v)
{
    F80 x = {0};
    memcpy(&x, &v, 10);
    return x;
}
#define TOP(c) ((c)->fsw >> 11 & 7)
#define ST(c, i) ((c)->st[(TOP(c) + (unsigned)(i)) & 7])
static void fpush(Cpu *c, long double v)
{
    unsigned top = (TOP(c) - 1) & 7;
    c->fsw = (uint16_t)((c->fsw & ~0x3800) | top << 11);
    c->st[top] = f80(v), c->ftw |= (uint16_t)(1 << top);
}
static void fpop(Cpu *c)
{
    unsigned top = TOP(c);
    c->ftw &= (uint16_t)~(1 << top);
    c->fsw = (uint16_t)((c->fsw & ~0x3800) | ((top + 1) & 7) << 11);
}
static void fcompare(Cpu *c, long double x, long double y, bool flags) /* into the status word's condition bits, or into rflags */
{
    bool un = isunordered(x, y);
    if (flags)
        c->rflags = (c->rflags & ~(uint64_t)(CF | PF | AF | ZF | SF | OF)) | (un ? ZF | PF | CF : x < y ? CF : x == y ? ZF : 0);
    else
        c->fsw = (uint16_t)((c->fsw & ~0x4700) | (un ? 0x4500 : x < y ? 0x100 : x == y ? 0x4000 : 0));
}
static long double farith(int k, long double x, long double y)
{
    switch (k) {
    case 0: return x + y;
    case 1: return x * y;
    case 4: return x - y;
    case 5: return y - x;
    case 6: return x / y;
    default: return y / x;
    }
}
static int64_t fint(Cpu *c, long double v, bool chop, int bytes)
{
    long double t = chop ? truncl(v) : rintl(v), lim = bytes == 2 ? 0x1p15L : bytes == 4 ? 0x1p31L : 0x1p63L;
    if (!(t >= -lim && t < lim)) {
        c->fsw |= 1;
        return bytes == 2 ? INT16_MIN : bytes == 4 ? INT32_MIN : INT64_MIN;
    }
    return (int64_t)t;
}
static void fenv_io(D *d, uint64_t at, bool load) /* the 28 bytes fnstenv writes: control, status, tags, and where it was */
{
    Cpu *c = d->c;
    uint32_t e[7] = {0};
    if (load) {
        mem_get(c, at, e, 28);
        c->fcw = (uint16_t)e[0], c->fsw = (uint16_t)e[1], c->ftw = 0;
        for (int i = 0; i < 8; i++) c->ftw |= (uint16_t)(((e[2] >> 2 * i & 3) != 3) << i);
        return;
    }
    e[0] = 0xffff0000 | c->fcw, e[1] = 0xffff0000 | c->fsw, e[2] = 0xffff0000;
    for (int i = 0; i < 8; i++) e[2] |= (c->ftw >> i & 1 ? 0u : 3u) << 2 * i;
    mem_put(c, at, e, 28);
}
void fp_reset(Cpu *c) { c->mxcsr = 0x1f80, c->fcw = 0x37f, c->fsw = 0, c->ftw = 0; }
void x87_op(D *d)
{
    Cpu *c = d->c;
    unsigned op = d->op & 7;
    if (c->cr0 & 0xc) fault(c, XNM, false, 0);
    modrm(d);
    int k = d->reg & 7, i = d->rm & 7, rc = c->fcw >> 10 & 3;
    long double x, st0 = ld(&ST(c, 0));
    fp_begin(rc, 0);
    if (d->mod != 3) {
        uint64_t ea = d->ea;
        Vec m = {0};
        switch (op << 4 | (unsigned)k) {
        case 0x00 ... 0x07: case 0x40 ... 0x47: case 0x20 ... 0x27: case 0x60 ... 0x67: /* arithmetic with memory: float, double, 32-bit and 16-bit integers */
            mem_get(c, ea, &m, op == 0 ? 4 : op == 4 ? 8 : op == 2 ? 4 : 2);
            x = op == 0 ? m.f[0] : op == 4 ? m.g[0] : op == 2 ? m.sd[0] : m.sw[0];
            if (k == 2 || k == 3) {
                fcompare(c, st0, x, false);
                if (k == 3) fpop(c);
            } else
                ST(c, 0) = f80(farith(k, st0, x));
            break;
        case 0x10: mem_get(c, ea, &m, 4); fpush(c, m.f[0]); break;
        case 0x50: mem_get(c, ea, &m, 8); fpush(c, m.g[0]); break;
        case 0x35: { F80 t = {0}; mem_get(c, ea, &t, 10); fpush(c, ld(&t)); break; }
        case 0x30: fpush(c, (int32_t)mem_rd(c, ea, 4)); break;
        case 0x70: fpush(c, (int16_t)mem_rd(c, ea, 2)); break;
        case 0x75: fpush(c, (int64_t)mem_rd(c, ea, 8)); break;
        case 0x12: case 0x13: m.f[0] = (float)st0; mem_put(c, ea, &m, 4); if (k == 3) fpop(c); break;
        case 0x52: case 0x53: m.g[0] = (double)st0; mem_put(c, ea, &m, 8); if (k == 3) fpop(c); break;
        case 0x37: mem_put(c, ea, &ST(c, 0), 10); fpop(c); break;
        case 0x31: case 0x32: case 0x33: mem_wr(c, ea, 4, (uint64_t)fint(c, st0, k == 1, 4)); if (k != 2) fpop(c); break;
        case 0x71: case 0x72: case 0x73: mem_wr(c, ea, 2, (uint64_t)fint(c, st0, k == 1, 2)); if (k != 2) fpop(c); break;
        case 0x51: case 0x77: mem_wr(c, ea, 8, (uint64_t)fint(c, st0, k == 1, 8)); fpop(c); break;
        case 0x14: fenv_io(d, ea, true); break;
        case 0x16: fenv_io(d, ea, false); c->fcw |= 0x3f; break;
        case 0x15: c->fcw = (uint16_t)mem_rd(c, ea, 2); break;
        case 0x17: mem_wr(c, ea, 2, c->fcw); break;
        case 0x57: mem_wr(c, ea, 2, c->fsw); break;
        case 0x54: /* frstor */
            fenv_io(d, ea, true);
            for (int j = 0; j < 8; j++) mem_get(c, ea + 28 + 10 * (unsigned)j, &ST(c, j), 10);
            break;
        case 0x56: /* fnsave */
            fenv_io(d, ea, false);
            for (int j = 0; j < 8; j++) mem_put(c, ea + 28 + 10 * (unsigned)j, &ST(c, j), 10);
            c->fcw = 0x37f, c->fsw = 0, c->ftw = 0;
            break;
        default: cpu_unimplemented(d);
        }
        c->fsw |= fp_end() & 0x3d;
        return;
    }
    long double sti = ld(&ST(c, i));
    switch (op << 4 | (unsigned)k) {
    case 0x00: case 0x01: case 0x04 ... 0x07: ST(c, 0) = f80(farith(k, st0, sti)); break;
    case 0x40: case 0x41: case 0x44 ... 0x47: ST(c, i) = f80(farith(k, st0, sti)); break;
    case 0x60: case 0x61: case 0x64 ... 0x67: ST(c, i) = f80(farith(k, st0, sti)); fpop(c); break;
    case 0x02: case 0x03: fcompare(c, st0, sti, false); if (k == 3) fpop(c); break;
    case 0x54: case 0x55: fcompare(c, st0, sti, false); if (k == 5) fpop(c); break; /* fucom, fucomp */
    case 0x25: case 0x63: /* fucompp, fcompp */
        if (i != 1) cpu_unimplemented(d);
        fcompare(c, st0, sti, false), fpop(c), fpop(c);
        break;
    case 0x35: case 0x36: fcompare(c, st0, sti, true); break;             /* fucomi, fcomi */
    case 0x75: case 0x76: fcompare(c, st0, sti, true); fpop(c); break;   /* fucomip, fcomip */
    case 0x10: fpush(c, sti); break;
    case 0x11: { F80 t = ST(c, 0); ST(c, 0) = ST(c, i), ST(c, i) = t; break; }
    case 0x12: break; /* fnop */
    case 0x50: c->ftw &= (uint16_t)~(1 << ((TOP(c) + (unsigned)i) & 7)); break; /* ffree */
    case 0x52: ST(c, i) = ST(c, 0); break;
    case 0x53: ST(c, i) = ST(c, 0); fpop(c); break;
    case 0x20 ... 0x23: case 0x30 ... 0x33: { /* fcmov */
        bool yes = k == 0 ? c->rflags & CF : k == 1 ? c->rflags & ZF : k == 2 ? c->rflags & (CF | ZF) : c->rflags & PF;
        if (yes == (op == 2)) ST(c, 0) = ST(c, i);
        break;
    }
    case 0x34:
        if (i == 3) c->fcw = 0x37f, c->fsw = 0, c->ftw = 0; /* fninit */
        else if (i == 2) c->fsw &= 0x7f00;                  /* fnclex */
        break;
    case 0x74:
        if (i) cpu_unimplemented(d);
        c->r[0] = (c->r[0] & ~0xffffull) | c->fsw; /* fnstsw ax */
        break;
    case 0x14:
        if (i == 0) ST(c, 0).se ^= 0x8000;       /* fchs */
        else if (i == 1) ST(c, 0).se &= 0x7fff;  /* fabs */
        else if (i == 4) fcompare(c, st0, 0, false); /* ftst */
        else if (i == 5) { /* fxam */
            F80 t = ST(c, 0);
            unsigned e = t.se & 0x7fff, cls = !(c->ftw >> TOP(c) & 1) ? 0x4100 : e == 0x7fff ? (t.m << 1 ? 0x100 : 0x500) : e ? 0x400 : t.m ? 0x4400 : 0x4000;
            c->fsw = (uint16_t)((c->fsw & ~0x4700) | cls | (t.se >> 15 ? 0x200 : 0));
        } else
            cpu_unimplemented(d);
        break;
    case 0x15: { /* the constants */
        static const long double k7[7] = {1, 3.32192809488736234787L, 1.44269504088896340736L, 3.14159265358979323846L, 0.30102999566398119521L, 0.69314718055994530942L, 0};
        if (i > 6) cpu_unimplemented(d);
        fpush(c, k7[i]);
        break;
    }
    case 0x16:
        switch (i) {
        case 0: ST(c, 0) = f80(expm1l(st0 * 0.69314718055994530942L)); break;                 /* f2xm1 */
        case 1: ST(c, 1) = f80(ld(&ST(c, 1)) * log2l(st0)), fpop(c); break;                   /* fyl2x */
        case 2: ST(c, 0) = f80(tanl(st0)), fpush(c, 1), c->fsw &= ~0x400; break;              /* fptan */
        case 3: ST(c, 1) = f80(atan2l(ld(&ST(c, 1)), st0)), fpop(c); break;                   /* fpatan */
        case 4: { int e; long double m = frexpl(st0, &e); ST(c, 0) = f80(e - 1), fpush(c, m * 2); break; } /* fxtract */
        case 5: { /* fprem1 */
            long double y = ld(&ST(c, 1));
            int q;
            ST(c, 0) = f80(remquol(st0, y, &q));
            c->fsw = (uint16_t)((c->fsw & ~0x4700) | (q & 4 ? 0x100 : 0) | (q & 2 ? 0x4000 : 0) | (q & 1 ? 0x200 : 0));
            break;
        }
        case 6: c->fsw = (uint16_t)((c->fsw & ~0x3800) | ((TOP(c) - 1) & 7) << 11); break; /* fdecstp */
        default: c->fsw = (uint16_t)((c->fsw & ~0x3800) | ((TOP(c) + 1) & 7) << 11); break; /* fincstp */
        }
        break;
    case 0x17:
        switch (i) {
        case 0: { /* fprem */
            long double y = ld(&ST(c, 1)), q = truncl(st0 / y);
            uint64_t qi = (uint64_t)fabsl(q);
            ST(c, 0) = f80(fmodl(st0, y));
            c->fsw = (uint16_t)((c->fsw & ~0x4700) | (qi & 4 ? 0x100 : 0) | (qi & 2 ? 0x4000 : 0) | (qi & 1 ? 0x200 : 0));
            break;
        }
        case 1: ST(c, 1) = f80(ld(&ST(c, 1)) * log1pl(st0) / 0.69314718055994530942L), fpop(c); break; /* fyl2xp1 */
        case 2: ST(c, 0) = f80(sqrtl(st0)); break;
        case 3: ST(c, 0) = f80(sinl(st0)), fpush(c, cosl(st0)), c->fsw &= ~0x400; break; /* fsincos */
        case 4: ST(c, 0) = f80(rintl(st0)); break;                                       /* frndint */
        case 5: ST(c, 0) = f80(scalbnl(st0, (int)truncl(ld(&ST(c, 1))))); break;         /* fscale */
        case 6: ST(c, 0) = f80(sinl(st0)), c->fsw &= ~0x400; break;
        default: ST(c, 0) = f80(cosl(st0)), c->fsw &= ~0x400; break;
        }
        break;
    default: cpu_unimplemented(d);
    }
    c->fsw |= fp_end() & 0x3d;
}

/* fxsave's 512 bytes, which are also where xsave's image starts. */
static void fx_save(Cpu *c, uint8_t *m, bool x87, bool sse)
{
    if (x87) {
        memcpy(m, &c->fcw, 2), memcpy(m + 2, &c->fsw, 2), m[4] = (uint8_t)c->ftw, m[5] = 0, memcpy(m + 6, &c->fop, 2);
        memcpy(m + 8, &c->fip, 8), memcpy(m + 16, &c->fdp, 8);
        for (int i = 0; i < 8; i++) memset(m + 32 + 16 * i, 0, 16), memcpy(m + 32 + 16 * i, &ST(c, i), 10);
    }
    if (sse)
        for (int i = 0; i < 16; i++) memcpy(m + 160 + 16 * i, c->v[i].b, 16);
}
static void fx_load(Cpu *c, const uint8_t *m, bool x87, bool sse)
{
    if (x87) {
        memcpy(&c->fcw, m, 2), memcpy(&c->fsw, m + 2, 2), c->ftw = m[4], memcpy(&c->fop, m + 6, 2);
        memcpy(&c->fip, m + 8, 8), memcpy(&c->fdp, m + 16, 8);
        for (int i = 0; i < 8; i++) memcpy(&ST(c, i), m + 32 + 16 * i, 10);
    }
    if (sse)
        for (int i = 0; i < 16; i++) memcpy(c->v[i].b, m + 160 + 16 * i, 16);
}
#define MXCSR_MASK 0xffffu
void fpstate_op(D *d)
{
    Cpu *c = d->c;
    uint8_t m[832];
    uint32_t v;
    uint64_t ea = d->ea, rfbm = c->xcr0 & (c->r[2] << 32 | (uint32_t)c->r[0]), bv, head[8];
    int k = d->reg & 7;
    if (c->cr0 & 8) fault(c, XNM, false, 0);
    if (k >= 4 && !(c->cr4 >> 18 & 1)) UD(c);
    if (k != 2 && k != 3 && (ea & (k < 2 ? 15 : 63))) fault(c, XGP, true, 0);
    switch (k) {
    case 0: /* fxsave */
        mem_get(c, ea, m, 512); /* what it does not write stays as it was */
        fx_save(c, m, true, true);
        v = MXCSR_MASK, memcpy(m + 24, &c->mxcsr, 4), memcpy(m + 28, &v, 4);
        mem_put(c, ea, m, 512);
        break;
    case 1: /* fxrstor */
        mem_get(c, ea, m, 512);
        memcpy(&v, m + 24, 4);
        if (v & ~MXCSR_MASK) fault(c, XGP, true, 0);
        fx_load(c, m, true, true), c->mxcsr = v;
        break;
    case 2: /* ldmxcsr */
        v = (uint32_t)mem_rd(c, ea, 4);
        if (v & ~MXCSR_MASK) fault(c, XGP, true, 0);
        c->mxcsr = v;
        break;
    case 3: mem_wr(c, ea, 4, c->mxcsr); break;
    case 4: case 6: /* xsave, xsaveopt: the parts asked for and enabled, and a note of which */
        mem_get(c, ea, m, 576);
        fx_save(c, m, rfbm & 1, rfbm & 2);
        v = MXCSR_MASK;
        if (rfbm & 6) memcpy(m + 24, &c->mxcsr, 4), memcpy(m + 28, &v, 4);
        memcpy(&bv, m + 512, 8);
        bv = (bv & ~rfbm) | rfbm;
        memcpy(m + 512, &bv, 8);
        if (rfbm & 4) {
            for (int i = 0; i < 16; i++) memcpy(m + 576 + 16 * i, c->v[i].b + 16, 16);
            mem_put(c, ea + 576, m + 576, 256);
        }
        mem_put(c, ea, m, 576);
        break;
    case 5: /* xrstor: a part asked for that the image does not hold goes back to its first state */
        mem_get(c, ea, m, 576);
        memcpy(head, m + 512, 64), bv = head[0];
        if ((bv & ~c->xcr0) || head[1] || head[2]) fault(c, XGP, true, 0); /* nothing we could have written */
        memcpy(&v, m + 24, 4);
        if ((rfbm & 6) && (v & ~MXCSR_MASK)) fault(c, XGP, true, 0);
        if (rfbm & bv & 4) mem_get(c, ea + 576, m + 576, 256);
        if (rfbm & 1) {
            if (bv & 1) fx_load(c, m, true, false);
            else c->fcw = 0x37f, c->fsw = 0, c->ftw = 0;
        }
        if (rfbm & 2) {
            if (bv & 2) fx_load(c, m, false, true);
            else
                for (int i = 0; i < 16; i++) memset(c->v[i].b, 0, 16);
        }
        if (rfbm & 6) c->mxcsr = v;
        if (rfbm & 4)
            for (int i = 0; i < 16; i++) {
                if (bv & 4) memcpy(c->v[i].b + 16, m + 576 + 16 * i, 16);
                else memset(c->v[i].b + 16, 0, 16);
            }
        break;
    default: UD(c);
    }
}
