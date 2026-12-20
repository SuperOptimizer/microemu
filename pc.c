/* What a PC has besides its processors and buses, and a kernel written for real machines goes looking for: the HPET,
   ACPI's power-management timer, its event and control registers with the power button and the way to turn the
   machine off, the 8254 timer, the clock with a battery, and the ports that restart the machine. They are where the
   desk workstation has them (desk.c; boot.c's FADT and HPET table say so), and only that machine has them.

   All of them tell the time from the guest's own clock, so a kernel that measures its time-stamp counter against any
   of them finds the same rate. None of the timers interrupts yet: they are counters to be read. The power button is
   pressed by -button; it sets its status bit, and raises ACPI's interrupt if the guest asked for that. */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "emu.h"

#define NS 1000000000ull
static uint64_t ticks(uint64_t ns, uint64_t hz) { return (uint64_t)((unsigned __int128)ns * hz / NS); } /* how many of a clock's in that long */

/* The HPET. Its counter is 32 bits wide, as that machine's is, and is running when the kernel gets it. */
#define HPET_FS 69841279ull /* femtoseconds a tick: 14.318 MHz */
static struct {
    uint64_t config, status, base; /* base: what the counter read when it was last started or set */
    uint64_t since;                /* ... and when that was */
    uint64_t timer[3][2];          /* each comparator's configuration and value: kept, and that is all */
} hpet = {.config = 1};
static uint32_t hpet_count(void)
{
    return (uint32_t)(hpet.base + (hpet.config & 1 ? (uint64_t)((unsigned __int128)(time_now() - hpet.since) * 1000000 / HPET_FS) : 0));
}
static uint64_t hpet_reg(uint64_t off, bool write, uint64_t v, uint64_t mask) /* a 64-bit register; mask: the bits of it being written */
{
    uint64_t *r = nullptr, old;
    switch (off) {
    case 0x00: return HPET_FS << 32 | 0x1022ull << 16 | 0x8201; /* AMD's; it can stand in for the 8254 and the clock's interrupts; three comparators, 32 bits */
    case 0x10:
        old = hpet.config;
        if (write) {
            hpet.base = hpet_count(), hpet.since = time_now(); /* (a counter that is stopped keeps what it had) */
            hpet.config = (old & ~mask) | (v & mask & 3);
        }
        return old;
    case 0x20:
        if (write) hpet.status &= ~(v & mask);
        return hpet.status;
    case 0xf0:
        if (write) hpet.base = ((hpet_count() & ~mask) | (v & mask)) & 0xffffffff, hpet.since = time_now();
        return hpet_count();
    case 0x100: case 0x120: case 0x140: r = &hpet.timer[(off - 0x100) / 0x20][0]; break;
    case 0x108: case 0x128: case 0x148: r = &hpet.timer[(off - 0x100) / 0x20][1]; break;
    default: return 0;
    }
    old = *r;
    if (write) *r = (old & ~mask) | (v & mask & (off & 8 ? 0xffffffff : 0x7f4e)); /* a comparator of 32 bits; of the configuration, what software may set */
    return off & 8 ? old : old | 0x30; /* each can be periodic, and is 32 bits wide; none is wired to an interrupt we raise */
}
bool pc_mmio(uint64_t addr, bool write, int size, void *data)
{
    if (!opts.desk || addr < HPET_BASE || addr >= HPET_BASE + 0x400) return false;
    uint64_t off = (addr - HPET_BASE) & ~7ull, shift = (addr & 7) * 8, v = 0, mask = (size == 8 ? ~0ull : (1ull << size * 8) - 1) << shift;
    if (write) memcpy(&v, data, (size_t)size);
    v = hpet_reg(off, write, v << shift, mask) >> shift;
    if (!write) memcpy(data, &v, (size_t)size);
    return true;
}

/* ACPI's fixed hardware: the event block (status, then enable) at 0x800, the control register at 0x804, the timer
   at 0x808; the port that asks firmware for ACPI mode (0xb2), which here is a bit flipped. The kernel is handed the
   machine with that mode off, so that it has to ask. */
enum { PM1_EVT = 0x800, PM1_CNT = 0x804, PM_TMR = 0x808, GPE0 = 0x820, SMI_CMD = 0xb2 };
enum { TMR_STS = 1 << 0, GBL_STS = 1 << 5, PWRBTN = 1 << 8, WAK_STS = 1 << 15, SCI_EN = 1, SLP_TYP_S5 = 5, SLP_EN = 1 << 13 };
enum { SCI = 9 }; /* ACPI's interrupt line */
enum { RESTARTED = 122 }; /* our exit status when the guest restarts the machine */
static uint16_t pm1_sts, pm1_en, pm1_cnt;
static bool sci;
static void sci_line(void)
{
    bool now = (pm1_cnt & SCI_EN) && (pm1_sts & pm1_en & (TMR_STS | GBL_STS | PWRBTN));
    if (now != sci) irq_line(SCI, sci = now);
}
[[noreturn]] static void restart(void)
{
    fflush(stdout);
    fprintf(stderr, "microemu: the guest restarted the machine, which is where this one ends\n");
    guest_exit(RESTARTED);
}
uint64_t pc_due(uint64_t now)
{
    static bool pressed;
    if (!opts.desk || !opts.button || pressed) return UINT64_MAX;
    if (now < (uint64_t)opts.button * NS) return (uint64_t)opts.button * NS;
    pressed = true;
    pm1_sts |= PWRBTN, sci_line();
    return UINT64_MAX;
}

/* The 8254: three counters at 1.193182 MHz. Each counts down from what was written to it: once (mode 0), or round and
   round (the others). Counter 2's gate is bit 0 of port 0x61, and it counts only while that is on. */
#define PIT_HZ 1193182ull
static struct {
    uint32_t reload;  /* 0x10000 for a written 0 */
    uint16_t latch, half;
    uint8_t mode, access; /* access: 1 low byte, 2 high byte, 3 low then high */
    bool latched, second, gate; /* second: the next byte read or written is the high one */
    uint64_t since, held; /* when the count started; how far it had gone when the gate stopped it */
} pit[3] = {{.reload = 0x10000, .mode = 3, .access = 3, .gate = true}, {.reload = 0x10000, .mode = 2, .access = 3, .gate = true}, {.reload = 0x10000, .mode = 3, .access = 3}};
static uint64_t pit_gone(int i) { return pit[i].gate ? pit[i].held + ticks(time_now() - pit[i].since, PIT_HZ) : pit[i].held; }
static uint16_t pit_count(int i)
{
    uint64_t gone = pit_gone(i);
    return (uint16_t)(pit[i].mode == 0 ? pit[i].reload - gone : pit[i].reload - gone % pit[i].reload); /* once: on through 0 and round from ffff */
}
static uint32_t pit_port(unsigned reg, bool out, uint32_t v)
{
    if (reg == 3) { /* the command: which counter, how its two bytes are passed, its mode; or "latch": hold the count to be read */
        int i = v >> 6 & 3;
        if (!out || i == 3) return 0xff;
        if (!(v >> 4 & 3)) {
            if (!pit[i].latched) pit[i].latch = pit_count(i), pit[i].latched = true;
        } else
            pit[i].access = v >> 4 & 3, pit[i].mode = v >> 1 & 7 & (v >> 1 & 2 ? 3 : 7), pit[i].second = false;
        return 0;
    }
    int i = (int)reg;
    bool high = pit[i].access == 2 || (pit[i].access == 3 && pit[i].second);
    if (pit[i].access == 3) pit[i].second = !pit[i].second;
    if (out) {
        if (!high) pit[i].half = (uint16_t)(v & 0xff);
        if (high || pit[i].access == 1) { /* the value is whole: the count starts from it now */
            uint16_t n = (uint16_t)(pit[i].access == 1 ? v & 0xff : pit[i].access == 2 ? v << 8 : (v << 8 | pit[i].half));
            pit[i].reload = n ? n : 0x10000, pit[i].since = time_now(), pit[i].held = 0;
        }
        return 0;
    }
    uint16_t n = pit[i].latched ? pit[i].latch : pit_count(i);
    if (high || pit[i].access != 3) pit[i].latched = false;
    return high ? n >> 8 : n & 0xff;
}
static uint32_t port61(bool out, uint32_t v) /* the speaker's port: counter 2's gate, and whether its output is high */
{
    if (out) {
        bool gate = v & 1;
        if (gate != pit[2].gate) pit[2].held = gate ? (pit[2].mode == 0 ? pit[2].held : 0) : pit_gone(2), pit[2].since = time_now(), pit[2].gate = gate;
        return 0;
    }
    uint64_t gone = pit_gone(2);
    bool high = pit[2].mode == 0 ? gone >= pit[2].reload : gone % pit[2].reload < (pit[2].reload + 1) / 2;
    return (pit[2].gate ? 1 : 0) | (high ? 0x20 : 0);
}

/* The clock with a battery: the date and time of day in the CMOS memory's first bytes, in BCD and 24 hours, the
   century in byte 0x32 (the FADT says where). It is the host's clock when the machine starts plus the guest's own
   time since; with -warp it starts at the same moment every run, the first of January 2026, so that a run repeats. */
static uint8_t cmos_index;
static uint8_t bcd(int v) { return (uint8_t)(v / 10 << 4 | v % 10); }
static uint8_t cmos(void)
{
    static time_t began;
    if (!began) began = opts.warp ? 1767225600 : time(nullptr);
    time_t now = began + (time_t)(time_now() / NS);
    struct tm t;
    gmtime_r(&now, &t);
    switch (cmos_index & 0x7f) {
    case 0x00: return bcd(t.tm_sec);
    case 0x02: return bcd(t.tm_min);
    case 0x04: return bcd(t.tm_hour);
    case 0x06: return bcd(t.tm_wday + 1);
    case 0x07: return bcd(t.tm_mday);
    case 0x08: return bcd(t.tm_mon + 1);
    case 0x09: return bcd(t.tm_year % 100);
    case 0x0a: return 0x26; /* its 32768 Hz crystal; never in the middle of an update */
    case 0x0b: return 0x02; /* 24 hours, BCD, no interrupts */
    case 0x0d: return 0x80; /* the battery is good */
    case 0x32: return bcd((t.tm_year + 1900) / 100);
    }
    return 0;
}

bool pc_port(uint16_t port, bool out, int size, uint32_t *v)
{
    if (!opts.desk) return false;
    uint32_t in = 0;
    switch (port) {
    case 0x20: case 0x21: case 0xa0: case 0xa1: in = port & 1 ? 0xff : 0; break; /* the 8259s: masked, and they stay so */
    case 0x40 ... 0x43: in = pit_port(port - 0x40u, out, *v); break;
    case 0x61: in = port61(out, *v); break;
    case 0x64:
        if (out && (*v & 0xff) == 0xfe) restart(); /* the keyboard controller's reset line; of the controller itself there is none */
        in = 0xff;
        break;
    case 0x70:
        if (out) cmos_index = (uint8_t)*v;
        in = 0xff;
        break;
    case 0x71: in = cmos(); break;
    case 0x80: break; /* where firmware posts its progress */
    case SMI_CMD:
        if (out && (*v & 0xff) == 0xa0) pm1_cnt |= SCI_EN, sci_line(); /* ACPI mode on, off, and (the FADT's reset register) start again */
        if (out && (*v & 0xff) == 0xa1) pm1_cnt &= (uint16_t)~SCI_EN, sci_line();
        if (out && (*v & 0xff) == 0xbe) restart();
        break;
    case 0xcf9:
        if (out && (*v & 6) == 6) restart(); /* the chipset's reset register */
        break;
    case PM1_EVT ... PM1_EVT + 3: { /* status, where writing a one clears the bit; then enable */
        unsigned at = (port - PM1_EVT) * 8u;
        uint32_t both = pm1_sts | (uint32_t)pm1_en << 16, w = *v << at, m = (size == 4 ? ~0u : (1u << size * 8) - 1) << at;
        if (out) pm1_sts &= (uint16_t)~(w & m), pm1_en = (uint16_t)((pm1_en & ~(m >> 16)) | (w & m) >> 16), sci_line();
        in = both >> at;
        break;
    }
    case PM1_CNT: case PM1_CNT + 1:
        if (out) {
            uint32_t w = port == PM1_CNT ? (size == 1 ? (pm1_cnt & 0xff00u) | (*v & 0xff) : *v & 0xffff) : (pm1_cnt & 0xffu) | (*v & 0xff) << 8;
            pm1_cnt = (uint16_t)((w & ~(uint32_t)(SLP_EN | SCI_EN)) | (pm1_cnt & SCI_EN)); /* the mode is firmware's to change; "sleep now" is never read back */
            if ((w & SLP_EN) && (w >> 10 & 7) == SLP_TYP_S5) guest_exit(0); /* off */
        }
        in = port == PM1_CNT ? pm1_cnt : pm1_cnt >> 8;
        break;
    case PM_TMR ... PM_TMR + 3: in = (uint32_t)ticks(time_now(), 3579545) >> (port - PM_TMR) * 8u; break; /* 32 bits at 3.579545 MHz */
    case GPE0 ... GPE0 + 7: break; /* general-purpose events: none */
    default: return false;
    }
    if (!out) *v = in;
    return true;
}
