/* What stands around the interpreter's processors, and with KVM is the host kernel's to provide: each processor's local
   APIC and its timer, the I/O APICs the PC's interrupt lines come in through, the clock, and the loop that gives every
   processor its turn.

   One host thread runs all the processors, a turn of a few thousand instructions each. Time is counted, not measured:
   the clock, which is also the time-stamp counter, moves one tick for every instruction any processor executes, at a
   billion ticks a second. So a run does not depend on how fast the host is, and with no input from outside it is the
   same run every time. When every processor has halted the clock jumps to the next timer: after waiting that long for
   real, or at once with -warp. */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "emu.h"

#define QUANTUM 20000 /* instructions in a turn */
static uint64_t vclock, ran_total; /* the clock at the start of the running turn; instructions run, for -count */
static Cpu *running;               /* whose turn it is, or was last */
static bool timers_moved = true;   /* a timer was set since timers() last looked at them all */

uint64_t clock_now(Cpu *c) { return vclock + (uint64_t)(c->turn - c->left); }
uint64_t emu_now(void) { return running ? clock_now(running) : vclock; }
void clock_cut(Cpu *c, uint64_t until)
{
    uint64_t now = clock_now(c);
    int64_t room = until > now ? (int64_t)MIN(until - now, (uint64_t)QUANTUM) : 0;
    if (c->left > room) c->turn -= c->left - room, c->left = room;
}

/* The local APIC. */
static void ioapic_eoi(unsigned vec);
static int top(const uint32_t *v) /* the highest vector set, or -1 */
{
    for (int i = 7; i >= 0; i--)
        if (v[i]) return i * 32 + 31 - __builtin_clz(v[i]);
    return -1;
}
void apic_eval(Cpu *c)
{
    Lapic *a = &c->apic;
    int irr = top(a->irr), isr = top(a->isr);
    c->irq = (a->svr >> 8 & 1) && irr >= 0 && (irr & 0xf0) > MAX((int)(a->tpr & 0xf0), isr < 0 ? 0 : isr & 0xf0);
}
static void apic_raise(Cpu *c, unsigned vec, bool level)
{
    Lapic *a = &c->apic;
    if (vec < 16) {
        a->esr |= 0x40; /* not a vector an interrupt may have */
        return;
    }
    a->irr[vec >> 5] |= 1u << (vec & 31);
    if (level) a->tmr[vec >> 5] |= 1u << (vec & 31);
    else a->tmr[vec >> 5] &= ~(1u << (vec & 31));
    apic_eval(c);
}
int apic_ack(Cpu *c)
{
    Lapic *a = &c->apic;
    int vec = top(a->irr);
    a->irr[vec >> 5] &= ~(1u << (vec & 31)), a->isr[vec >> 5] |= 1u << (vec & 31);
    apic_eval(c);
    return vec;
}
static uint64_t divide(const Lapic *a)
{
    unsigned d = (a->tdcr & 3) | (a->tdcr >> 1 & 4);
    return d == 7 ? 1 : 2u << d;
}
static void ipi(Cpu *from, uint32_t lo, uint32_t dest)
{
    unsigned mode = lo >> 8 & 7, shorthand = lo >> 18 & 3, vec = lo & 0xff;
    bool x2 = from->apic_base >> 10 & 1;
    for (int i = 0; i < opts.ncpu; i++) {
        Cpu *c = &cpus[i];
        if (shorthand == 1 ? c != from : shorthand == 3 ? c == from : shorthand == 0 && dest != c->apic.id && dest != (x2 ? 0xffffffff : 0xff)) continue;
        switch (mode) {
        case 0: case 1: apic_raise(c, vec, false); break;
        case 4: c->nmi_pending = true; break;
        case 5: /* INIT: back to the beginning, and waiting to be told where to start; the old "de-assert" form means nothing */
            if (!(lo >> 14 & 1) && (lo >> 15 & 1)) break;
            cpu_reset(c);
            c->wait_sipi = true, timers_moved = true;
            break;
        case 6:
            if (c->wait_sipi) cpu_start(c, vec);
            break;
        }
    }
}
uint64_t apic_read(Cpu *c, uint32_t reg)
{
    Lapic *a = &c->apic;
    bool x2 = c->apic_base >> 10 & 1;
    int isr;
    switch (reg) {
    case 0x20: return x2 ? a->id : a->id << 24;
    case 0x30: return opts.desk ? 0x80050010 : 0x50014; /* version 14h, six local vector entries; or what AMD's says */
    case 0x80: return a->tpr;
    case 0xa0: return isr = top(a->isr), (uint64_t)MAX((int)(a->tpr & 0xf0), isr < 0 ? 0 : isr & 0xf0);
    case 0xd0: return x2 ? (a->id >> 4) << 16 | 1u << (a->id & 15) : 0;
    case 0xe0: return 0xffffffff;
    case 0xf0: return a->svr;
    case 0x100 ... 0x170: return a->isr[(reg - 0x100) >> 4];
    case 0x180 ... 0x1f0: return a->tmr[(reg - 0x180) >> 4];
    case 0x200 ... 0x270: return a->irr[(reg - 0x200) >> 4];
    case 0x280: return a->esr;
    case 0x2f0: return a->lvt[6];
    case 0x310: return a->icr_hi;
    case 0x320 ... 0x370: return a->lvt[(reg - 0x320) >> 4];
    case 0x380: return a->ticr;
    case 0x390: {
        uint64_t gone = (clock_now(c) - a->start) / divide(a);
        if (!a->ticr || (a->lvt[0] >> 17 & 3) == 2) return 0;
        return a->lvt[0] >> 17 & 1 ? a->ticr - gone % a->ticr : gone >= a->ticr ? 0 : a->ticr - gone;
    }
    case 0x3e0: return a->tdcr;
    }
    return 0; /* the interrupt command register too: what it sends has always arrived */
}
void apic_write(Cpu *c, uint32_t reg, uint64_t v)
{
    Lapic *a = &c->apic;
    bool x2 = c->apic_base >> 10 & 1;
    switch (reg) {
    case 0x80: a->tpr = v & 0xff, apic_eval(c); break;
    case 0xb0: { /* end of interrupt: the one in service is done */
        int vec = top(a->isr);
        if (vec < 0) break;
        a->isr[vec >> 5] &= ~(1u << (vec & 31));
        if (a->tmr[vec >> 5] >> (vec & 31) & 1) ioapic_eoi((unsigned)vec);
        apic_eval(c);
        break;
    }
    case 0xf0: a->svr = v & 0x1ff, apic_eval(c); break;
    case 0x280: a->esr = 0; break;
    case 0x300: ipi(c, (uint32_t)v, x2 ? (uint32_t)(v >> 32) : a->icr_hi >> 24); break;
    case 0x310: a->icr_hi = (uint32_t)v; break;
    case 0x2f0: a->lvt[6] = (uint32_t)v; break;
    case 0x320 ... 0x370:
        if (reg == 0x320 && ((a->lvt[0] ^ v) >> 17 & 3)) a->deadline = 0, a->tsc_deadline = 0, timers_moved = true; /* another kind of timer: the old one is off */
        a->lvt[(reg - 0x320) >> 4] = (uint32_t)v;
        break;
    case 0x380:
        a->ticr = (uint32_t)v, a->start = clock_now(c);
        if ((a->lvt[0] >> 17 & 3) == 2) break;
        a->deadline = a->ticr ? a->start + a->ticr * divide(a) : 0, timers_moved = true;
        if (a->deadline) clock_cut(c, a->deadline);
        break;
    case 0x3e0: a->tdcr = v & 0xb; break;
    case 0x3f0:
        if (x2) apic_raise(c, v & 0xff, false);
        break;
    }
}
void apic_tsc_deadline(Cpu *c, uint64_t tsc)
{
    Lapic *a = &c->apic;
    if ((a->lvt[0] >> 17 & 3) != 2) return;
    a->tsc_deadline = a->deadline = tsc, timers_moved = true; /* 0 is "none" for both */
    if (tsc) clock_cut(c, tsc);
}
/* Fires the timers that are due; returns when the next one is. It is asked before every turn, and a processor that
   waits for another with "pause" hands its turn on at once, so mostly nothing is due and nothing was set since the
   last look: then the answer is the last one, and no timer is looked at. */
static uint64_t timers(void)
{
    static uint64_t soonest, dev_next; /* dev_next: when a device next has something to do by the clock */
    uint64_t next = UINT64_MAX;
    if (!timers_moved && vclock < soonest) return soonest;
    timers_moved = false;
    if (dev_next <= vclock) {
        pthread_mutex_lock(&dev_lock);
        dev_next = pc_due(vclock);
        pthread_mutex_unlock(&dev_lock);
    }
    for (int i = 0; i < opts.ncpu; i++) {
        Cpu *c = &cpus[i];
        Lapic *a = &c->apic;
        if (a->deadline && a->deadline <= vclock) {
            unsigned mode = a->lvt[0] >> 17 & 3;
            if (mode == 1 && a->ticr) a->start = a->deadline, a->deadline += a->ticr * divide(a);
            else a->deadline = a->tsc_deadline = 0;
            if (!(a->lvt[0] >> 16 & 1)) apic_raise(c, a->lvt[0] & 0xff, false);
        }
        if (a->deadline) next = MIN(next, a->deadline);
    }
    return soonest = MIN(next, dev_next);
}

/* The I/O APICs: lines in, each with an entry saying which vector it is and which processor gets it. The small PC has
   one, of twenty-four lines; the desk machine a second, whose lines are numbered on from the first's. */
typedef struct {
    uint64_t base;
    uint32_t id, first, pins, sel; /* first: its first line's number among all the machine's */
    uint64_t entry[32];
    bool line[32];
} Ioapic;
static Ioapic ios[2] = {{.base = IOAPIC_BASE, .pins = 24}, {.base = IOAPIC_BASE + 0x1000, .id = 33, .first = 24, .pins = 32}};
static int nio = 1;
static void ioapic_service(Ioapic *o, unsigned pin)
{
    uint64_t e = o->entry[pin];
    bool level = e >> 15 & 1;
    int cpu = cpu_of_apic((uint32_t)(e >> 56));
    if ((e >> 16 & 1) || !o->line[pin] || (level && (e >> 14 & 1)) || cpu < 0) return;
    if (level) o->entry[pin] |= 1 << 14; /* nothing more from this line until its handler says it is done */
    apic_raise(&cpus[cpu], e & 0xff, level);
}
static void ioapic_line(unsigned irq, bool level)
{
    for (Ioapic *o = ios; o < ios + nio; o++) {
        unsigned pin = irq - o->first;
        if (irq < o->first || pin >= o->pins) continue;
        bool was = o->line[pin];
        o->line[pin] = level;
        if (level && (!was || (o->entry[pin] >> 15 & 1))) ioapic_service(o, pin);
    }
}
static void ioapic_eoi(unsigned vec)
{
    for (Ioapic *o = ios; o < ios + nio; o++)
        for (unsigned pin = 0; pin < o->pins; pin++)
            if ((o->entry[pin] & 0xff) == vec && (o->entry[pin] >> 14 & 1)) o->entry[pin] &= ~(1ull << 14), ioapic_service(o, pin);
}
static uint32_t ioapic_reg(Ioapic *o, uint32_t reg, bool write, uint32_t v)
{
    if (reg >= 0x10 && reg < 0x10 + 2 * o->pins) {
        unsigned pin = (reg - 0x10) / 2, half = reg & 1;
        if (write) {
            uint64_t keep = o->entry[pin] & (1 << 14);
            o->entry[pin] = half ? (o->entry[pin] & 0xffffffff) | (uint64_t)v << 32 : (o->entry[pin] & ~0xffffffffull) | (v & ~(1u << 14 | 1u << 12)) | keep;
            if (o->entry[pin] >> 15 & 1) ioapic_service(o, pin); /* a level line that was waiting behind its mask */
        }
        return (uint32_t)(o->entry[pin] >> (half ? 32 : 0));
    }
    return reg == 0 ? o->id << 24 : reg == 1 ? (o->pins - 1) << 16 | (opts.desk ? 0x21 : 0x20) : 0; /* its id; its version and how many entries */
}
bool apic_mmio(Cpu *c, uint64_t pa, bool write, int n, uint64_t *v)
{
    if ((pa & ~0xfffull) == LAPIC_BASE) {
        if ((c->apic_base >> 10 & 3) != 2) { /* off, or in x2APIC mode: not in memory */
            if (!write) *v = ~0ull;
        } else if (write)
            apic_write(c, pa & 0xff0, (uint32_t)*v);
        else
            *v = (uint32_t)apic_read(c, pa & 0xff0) >> 8 * (pa & 3);
        return true;
    }
    for (Ioapic *o = ios; o < ios + nio; o++) {
        if ((pa & ~0xfffull) != o->base) continue;
        if ((pa & 0xff) == 0) {
            if (write) o->sel = (uint32_t)*v & 0xff;
            else *v = o->sel;
        } else if ((pa & 0xff) == 0x10) {
            uint32_t r = ioapic_reg(o, o->sel, write, (uint32_t)*v);
            if (!write) *v = r;
        } else if ((pa & 0xff) == 0x40 && write) /* "that vector's handler is done", said here instead of at the local APIC */
            ioapic_eoi((uint32_t)*v & 0xff);
        else if (!write)
            *v = 0;
        (void)n;
        return true;
    }
    return false;
}

/* Interrupts from the devices. Our own thread's go straight in; another thread's (the keyboard's) wait in a queue for
   the loop below to take, and wake it if every processor is idle. */
typedef struct {
    bool msi, level;
    int irq;
    uint64_t addr;
    uint32_t data;
    void (*fn)(void *); /* not an interrupt: something to do here, where the guest's memory is ours to touch */
    void *arg;
} Ext;
static pthread_mutex_t ext_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ext_cond;
static Ext ext[1024];
static int ext_n;
static atomic_bool ext_some, started;
static pthread_t emu_thread;
static void ext_do(Ext e)
{
    if (e.fn) {
        pthread_mutex_lock(&dev_lock);
        e.fn(e.arg);
        pthread_mutex_unlock(&dev_lock);
        return;
    }
    if (!e.msi) {
        if (e.irq >= 0) ioapic_line((unsigned)e.irq, e.level);
        return;
    }
    int cpu = cpu_of_apic(e.addr >> 12 & 0xff);
    if (cpu >= 0 && (e.data >> 8 & 6) == 0) apic_raise(&cpus[cpu], e.data & 0xff, false);
}
static void ext_take(Ext e)
{
    if (atomic_load(&started) && pthread_equal(pthread_self(), emu_thread)) {
        ext_do(e);
        return;
    }
    pthread_mutex_lock(&ext_lock);
    if (ext_n < (int)countof(ext)) ext[ext_n++] = e;
    atomic_store(&ext_some, true);
    pthread_cond_signal(&ext_cond);
    pthread_mutex_unlock(&ext_lock);
}
void emu_msi(uint64_t addr, uint32_t data) { ext_take((Ext){.msi = true, .addr = addr, .data = data}); }
void emu_line(int irq, bool level) { ext_take((Ext){.irq = irq, .level = level}); }
void emu_call(void (*fn)(void *), void *arg) { ext_take((Ext){.fn = fn, .arg = arg}); }
static void ext_drain(void)
{
    static Ext mine[countof(ext)];
    if (!atomic_load(&ext_some)) return;
    pthread_mutex_lock(&ext_lock);
    int n = ext_n;
    memcpy(mine, ext, (size_t)n * sizeof ext[0]);
    ext_n = 0, atomic_store(&ext_some, false);
    pthread_mutex_unlock(&ext_lock);
    for (int i = 0; i < n; i++) ext_do(mine[i]);
}
static uint64_t ns_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
static void idle(uint64_t next) /* nothing to run until a timer (at next) or something from outside */
{
    bool stopped = true;
    for (int i = 0; i < opts.ncpu; i++)
        if (!cpus[i].wait_sipi && (cpus[i].rflags & IF)) stopped = false;
    if (stopped) die("every processor has halted with interrupts off: the guest has stopped");
    if (opts.warp && next != UINT64_MAX) {
        vclock = MAX(vclock, next);
        return;
    }
    uint64_t t0 = ns_now(), until = next == UINT64_MAX ? 0 : t0 + (next - vclock);
    struct timespec ts = {.tv_sec = (time_t)(until / 1000000000), .tv_nsec = (long)(until % 1000000000)};
    pthread_mutex_lock(&ext_lock);
    if (!ext_n) {
        if (until) pthread_cond_timedwait(&ext_cond, &ext_lock, &ts);
        else pthread_cond_wait(&ext_cond, &ext_lock);
    }
    pthread_mutex_unlock(&ext_lock);
    if (!opts.warp) vclock = MIN(next, vclock + (ns_now() - t0));
}
static uint64_t began;
static void count(void)
{
    double s = (double)(ns_now() - began) / 1e9;
    fprintf(stderr, "microemu: %llu instructions in %.2f s, %.1f million a second; the guest's clock says %.2f s\n", (unsigned long long)ran_total, s,
            (double)ran_total / 1e6 / s, (double)vclock / 1e9);
    if (opts.jit) jit_stats();
}

void emu_run(void)
{
    pthread_condattr_t ca;
    pthread_condattr_init(&ca), pthread_condattr_setclock(&ca, CLOCK_MONOTONIC), pthread_cond_init(&ext_cond, &ca);
    emu_thread = pthread_self(), atomic_store(&started, true);
    if (!(cpus = calloc((size_t)opts.ncpu, sizeof *cpus))) die("no memory for the processors");
    for (int i = 0; i < opts.ncpu; i++) cpus[i].id = i, cpu_reset(&cpus[i]), cpus[i].wait_sipi = i != 0;
    if (opts.desk) nio = 2, ios[0].id = 32;
    for (Ioapic *o = ios; o < ios + nio; o++)
        for (unsigned pin = 0; pin < o->pins; pin++) o->entry[pin] = 1 << 16;
    if (opts.jit && !jit_init()) die("-jit: this microemu was built without the translator (make MICROC=DIR, where microc is)");
    /* the first processor: in long mode already, on the page tables boot.c built, at the kernel's entry; the others wait,
       as on a real machine, for it to start them */
    Entry en = boot_micros(true);
    Cpu *c = &cpus[0];
    c->cr0 = 0x80050033, c->cr3 = en.cr3, c->cr4 = 0x20, c->efer = 0xd00, c->mode = 64;
    c->seg[CS] = (Seg){.sel = 0x08, .limit = 0xffffffff, .attr = 0xa09b};
    c->seg[ES] = c->seg[SS] = c->seg[DS] = c->seg[FS] = c->seg[GS] = (Seg){.sel = 0x10, .limit = 0xffffffff, .attr = 0xc093};
    c->rip = en.rip, c->r[7] = en.rdi;
    began = ns_now();
    if (opts.count) atexit(count);
    for (;;) {
        bool ran = false;
        uint64_t next = UINT64_MAX;
        for (int i = 0; i < opts.ncpu; i++) {
            c = &cpus[i];
            ext_drain();
            next = timers();
            if (c->wait_sipi) continue;
            if (c->halted) {
                if (!(c->irq && (c->rflags & IF)) && !c->nmi_pending) continue;
                c->halted = false;
            }
            running = c;
            cpu_run(c, (int64_t)MIN(next - vclock, (uint64_t)QUANTUM));
            vclock += (uint64_t)(c->turn - c->left), ran_total += (uint64_t)(c->turn - c->left);
            c->turn = c->left = 0;
            ran = true;
        }
        if (!ran) idle(next);
    }
}
