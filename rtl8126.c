/* A Realtek RTL8126, the desk machine's network card, as far as a driver needs it to be one. Realtek publishes no
   description of it; what its registers are is known from the drivers written for it, and this is that knowledge the
   other way round. Most of its 64 KiB of registers are bytes that are kept and read back, which is all the long
   start-up sequence a driver goes through asks of them. The ones that do something:
   - the command register (0x37): reset, and receive and transmit on;
   - interrupt mask and status (0x38, 0x3c; a one written to the status clears the bit), by MSI-X vector 0;
   - the two rings of 16-byte descriptors (their addresses at 0x20 and 0xe4), handed between driver and card by a
     descriptor's top bit, and the bit that says "there is something to send" (0x90);
   - the receive filter (0x44), and the gate in front of the receiver (0xf0 bit 19);
   - the windows onto two more sets of 16-bit registers, the MAC's own (0xb0) and the PHY's (0xb8), where the PHY's
     control register can switch the link off;
   - who it is (0x40), its address (0, and for good at 0x19e0), whether the link is up (0x6c), and the bits a driver
     waits for after asking the card to stop (0xd3, 0xe2), which are always as it hopes.
   A descriptor can ask for work on the frame it is of: IP's and TCP's or UDP's checksum, or that what follows TCP's
   header is cut into segments, each with the headers put right for it. Of a frame that came in, the card says whether
   it was TCP or UDP and whether the checksums were right, if a driver has switched that on (0xe0 bit 5). A driver
   that asks for something no card could do loses the frame and is told so on stderr, once.
   Its registers are its third BAR, behind one of I/O ports, as on the card.

   The cable ends in a Unix datagram socket, a frame a datagram: -net PATH binds PATH and sends to PATH.peer, where
   whoever is at the other end is bound. With no -net there is no cable: the card is there and its link is down. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include "emu.h"

enum {
    REGS = 0x10000,
    MAC0 = 0x00, MAR0 = 0x08, TX_RING = 0x20, CMD = 0x37, IMR = 0x38, ISR = 0x3c, TXCFG = 0x40, RXCFG = 0x44, PHYSTATUS = 0x6c, TXPOLL = 0x90,
    OCPDR = 0xb0, GPHY_OCP = 0xb8, MCU = 0xd3, CPLUS = 0xe0, INTR_MITIGATE = 0xe2, RX_RING = 0xe4, MISC = 0xf0, MAC0_BKP = 0x19e0,
    CMD_RESET = 0x10, CMD_RX = 0x08, CMD_TX = 0x04,
    RX_OK = 1 << 0, TX_OK = 1 << 2, RX_OVERFLOW = 1 << 4, LINK_CHG = 1 << 5,
    OWN = 1u << 31, RING_END = 1 << 30, FIRST = 1 << 29, LAST = 1 << 28,
    /* a descriptor's first word on the way out: cut it up, TCP's header being at bits 18 to 24. The second: the size of the segments from bit 18; or
       with no cutting, the checksums to do, the header being at bits 18 to 27 */
    CUT = 1 << 26, DO_IP = 1 << 29, DO_TCP = 1 << 30,
    RX_SUM = 1 << 5, /* in CPLUS */
    IS_UDP = 1 << 18, IS_TCP = 1 << 17, BAD_IP = 1 << 16, BAD_UDP = 1 << 15, BAD_TCP = 1 << 14, /* the first word on the way in */
    XID = 0x649,       /* an RTL8126A */
    BMCR = 0xa400 / 2, /* the PHY's control register, among its registers by address / 2 */
    PHYSR = 0xa434 / 2,
    MAXFRAME = 16384,
    MAXCUT = 64000, MAXSEGS = 64, /* what is to be cut up, and into how many (Linux asks for no more) */
};
#define DO_UDP (1u << 31)
typedef struct {
    PciFn *pci;
    uint8_t r[REGS];
    uint16_t ocp[0x8000], phy[0x8000];
    uint32_t isr, tx_at, rx_at;
    bool cable, link, told;
    int fd;
    struct sockaddr_un peer;
    pthread_mutex_t lock; /* the frames that have come in and the guest has not been given */
    struct {
        uint16_t len;
        uint8_t data[2048];
    } q[256];
    unsigned q_head, q_n;
} Rtl;

static uint64_t get(const uint8_t *p, int n)
{
    uint64_t v = 0;
    memcpy(&v, p, (size_t)n);
    return v;
}
static void event(Rtl *n, uint32_t bits)
{
    n->isr |= bits;
    if (n->isr & (uint32_t)get(n->r + IMR, 4)) pci_msix(n->pci, 0);
}
static void link_set(Rtl *n)
{
    bool now = n->cable && !(n->phy[BMCR] & 0x0800); /* (its "power down" bit) */
    if (now != n->link) n->link = now, event(n, LINK_CHG);
}
static uint32_t crc32(const uint8_t *p, size_t len) /* the frame check sequence that ends a frame on the wire */
{
    uint32_t c = ~0u;
    while (len--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (c & 1 ? 0xedb88320 : 0);
    }
    return ~c;
}

static uint32_t get16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; } /* as on the wire */
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static uint32_t sum(const uint8_t *p, size_t n, uint32_t s) /* the Internet checksum, before it is inverted */
{
    for (; n > 1; p += 2, n -= 2) s += get16(p);
    if (n) s += (uint32_t)p[0] << 8;
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return s;
}
/* Whether a frame is a whole IPv4 datagram of TCP's or UDP's: then where that starts, else 0. */
static size_t inner(const uint8_t *f, size_t len)
{
    if (len < 34 || get16(f + 12) != 0x0800 || f[14] >> 4 != 4 || (get16(f + 20) & 0x3fff)) return 0;
    size_t at = 14 + (f[14] & 15) * 4u, end = 14 + get16(f + 16), least = f[23] == 6 ? 20 : 8;
    return (f[23] == 6 || f[23] == 17) && at >= 34 && end <= len && at + least <= end ? at : 0;
}
static uint32_t sum_inner(const uint8_t *f, size_t at) /* 0xffff if it is right */
{
    uint32_t n = 14 + get16(f + 16) - (uint32_t)at;
    return sum(f + at, n, sum(f + 26, 8, f[23] + n));
}
static void do_sums(uint8_t *f, size_t at)
{
    uint8_t *c = f + at + (f[23] == 6 ? 16 : 6);
    put16(f + 24, 0), put16(f + 24, ~sum(f + 14, at - 14, 0));
    put16(c, 0), put16(c, ~sum_inner(f, at));
    if (f[23] == 17 && !get16(c)) put16(c, 0xffff); /* (0 would say "no checksum") */
}
/* A frame onto the cable, with what its descriptor asks for done to it. False: no card could do that. */
static bool put(Rtl *n, uint8_t *f, size_t len, uint32_t one, uint32_t two)
{
    const struct sockaddr *to = (struct sockaddr *)&n->peer;
    uint32_t sums = two & (DO_IP | DO_TCP | DO_UDP);
    if (!(one & CUT)) {
        if (sums) { /* (Linux knows of cards of this family that get it wrong in a frame of less than 60 bytes) */
            size_t at = inner(f, len);
            if (!at || at != (two >> 18 & 0x3ff) || sums != (DO_IP | (f[23] == 6 ? DO_TCP : DO_UDP)) || len < 60) return false;
            do_sums(f, at);
        }
        sendto(n->fd, f, len, MSG_DONTWAIT, to, sizeof n->peer); /* (nobody there: the frame is lost, as on a wire) */
        return true;
    }
    uint8_t s[2048];
    size_t at = inner(f, len), mss = two >> 18 & 0x7ff, head = at + (at ? f[at + 12] >> 4 : 0) * 4u;
    if (!at || f[23] != 6 || at != (one >> 18 & 0x7f) || head < at + 20 || !mss || head + mss > sizeof s || 14 + get16(f + 16) != len) return false;
    if (len <= head || len > MAXCUT || (len - head + mss - 1) / mss > MAXSEGS) return false;
    uint32_t seq = get16(f + at + 4) << 16 | get16(f + at + 6), id = get16(f + 18);
    for (size_t off = head; off < len; off += mss, id++) {
        size_t k = MIN(mss, len - off);
        uint32_t q = seq + (uint32_t)(off - head);
        memcpy(s, f, head), memcpy(s + head, f + off, k);
        put16(s + 16, (uint32_t)(head - 14 + k)), put16(s + 18, id);
        put16(s + at + 4, q >> 16), put16(s + at + 6, q);
        if (off + k < len) s[at + 13] &= (uint8_t)~9; /* FIN and PSH are the last one's */
        do_sums(s, at);
        if (sendto(n->fd, s, head + k, 0, to, sizeof n->peer) < 0) break; /* it waits for room at the other end, but not for long: they all come at once */
    }
    return true;
}
/* What the driver left in the transmit ring: each frame is one or more descriptors, the first and last marked. */
static void transmit(Rtl *n)
{
    static uint8_t frame[1 << 16];
    static uint32_t one, two; /* the words of its first descriptor */
    size_t len = 0;
    bool any = false, whole = true;
    if (!(n->r[CMD] & CMD_TX)) return;
    for (int i = 0; i < 4096; i++) {
        uint32_t *d = gpa(get(n->r + TX_RING, 8) + 16 * (uint64_t)n->tx_at, 16);
        if (!d || !(d[0] & OWN)) break;
        uint32_t l = d[0] & 0xffff;
        const void *p = gpa(d[2] | (uint64_t)d[3] << 32, l);
        if (d[0] & FIRST) len = 0, whole = true, one = d[0], two = d[1];
        if (p && len + l <= sizeof frame) memcpy(frame + len, p, l), len += l;
        else whole = false;
        if ((d[0] & LAST) && whole && len >= 14 && n->link && !put(n, frame, len, one, two) && !n->told) {
            n->told = true;
            fprintf(stderr, "\nmicroemu: the network card was asked for what it cannot do to a frame of %zu bytes (%08x %08x); it is lost\n", len, one, two);
        }
        n->tx_at = d[0] & RING_END ? 0 : n->tx_at + 1;
        d[0] &= ~OWN;
        any = true;
    }
    if (any) event(n, TX_OK);
}
/* A frame off the wire, into the next descriptor of the receive ring if the filter lets it by. */
static void receive(Rtl *n, const uint8_t *f, size_t len)
{
    static const uint8_t all[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    uint32_t cfg = (uint32_t)get(n->r + RXCFG, 4);
    bool mine = !memcmp(f, n->r + MAC0, 6), broadcast = !memcmp(f, all, 6), group = (f[0] & 1) && !broadcast;
    if (!(n->r[CMD] & CMD_RX) || (get(n->r + MISC, 4) >> 19 & 1) || !n->link) return;
    if (!((cfg & 1) || (mine && (cfg & 2)) || (group && (cfg & 4) && get(n->r + MAR0, 8)) || (broadcast && (cfg & 8)))) return;
    uint32_t *d = gpa(get(n->r + RX_RING, 8) + 16 * (uint64_t)n->rx_at, 16);
    size_t body = MAX(len, 60), total = body + 4; /* padded to the least a frame may be, and its check sequence after */
    if (!d || !(d[0] & OWN)) {
        event(n, RX_OVERFLOW);
        return;
    }
    uint8_t *p = gpa(d[2] | (uint64_t)d[3] << 32, total);
    if (!p || total > (d[0] & 0x3fff)) return;
    memcpy(p, f, len), memset(p + len, 0, body - len);
    uint32_t fcs = crc32(p, body);
    memcpy(p + body, &fcs, 4);
    jit_wrote(p, total);
    d[1] = 0;
    n->rx_at = d[0] & RING_END ? 0 : n->rx_at + 1;
    size_t at = n->r[CPLUS] & RX_SUM ? inner(p, body) : 0;
    uint32_t seen = 0;
    if (at) {
        bool tcp = p[23] == 6, unsummed = !tcp && !get16(p + at + 6);
        seen = (tcp ? IS_TCP : IS_UDP) | (sum(p + 14, at - 14, 0) != 0xffff ? BAD_IP : 0) | (!unsummed && sum_inner(p, at) != 0xffff ? tcp ? BAD_TCP : BAD_UDP : 0);
    }
    d[0] = (d[0] & RING_END) | FIRST | LAST | seen | (uint32_t)total;
    event(n, RX_OK);
}
static void deliver(void *arg) /* on the machine's thread: what the wire's thread has collected */
{
    Rtl *n = arg;
    for (;;) {
        pthread_mutex_lock(&n->lock);
        if (!n->q_n) {
            pthread_mutex_unlock(&n->lock);
            return;
        }
        unsigned i = n->q_head;
        n->q_head = (n->q_head + 1) % countof(n->q), n->q_n--;
        pthread_mutex_unlock(&n->lock);
        receive(n, n->q[i].data, n->q[i].len); /* (the slot is not reused before the queue has gone round) */
    }
}
static void *wire(void *arg)
{
    Rtl *n = arg;
    static uint8_t buf[MAXFRAME];
    for (;;) {
        ssize_t len = recv(n->fd, buf, sizeof buf, 0);
        if (len < 0 && errno == EINTR) continue;
        if (len < 0) return nullptr;
        if (len < 14 || len > (ssize_t)sizeof n->q[0].data) continue;
        pthread_mutex_lock(&n->lock);
        bool room = n->q_n < countof(n->q);
        if (room) {
            unsigned i = (n->q_head + n->q_n++) % countof(n->q);
            n->q[i].len = (uint16_t)len, memcpy(n->q[i].data, buf, (size_t)len);
        }
        pthread_mutex_unlock(&n->lock);
        if (room) on_machine(deliver, n);
    }
}

static void reset(Rtl *n)
{
    n->tx_at = n->rx_at = 0, n->isr = 0;
    memset(n->r + IMR, 0, 4);
    n->r[CMD] = 0;
}
static void wrote(Rtl *n, uint64_t off, int size, uint64_t old) /* the bytes are in place already: what follows from them */
{
    uint32_t v = (uint32_t)get(n->r + off, size);
    if (off <= CMD && CMD < off + (uint64_t)size && (n->r[CMD] & CMD_RESET)) reset(n);
    if (off < IMR + 4 && off + (uint64_t)size > IMR) event(n, 0); /* something may have been waiting behind the mask */
    if (off < ISR + 4 && off + (uint64_t)size > ISR) { /* ones clear; nothing is kept */
        uint64_t shift = (off - ISR) * 8;
        n->isr &= ~(v << shift);
        memset(n->r + off, 0, (size_t)size);
        event(n, 0);
    }
    if (off == TXPOLL) {
        n->r[TXPOLL] &= ~1;
        if (v & 1) transmit(n);
    }
    if (off == OCPDR && size == 4) { /* a MAC register: written if the top bit is set, else fetched for the read that follows */
        unsigned i = v >> 16 & 0x7fff;
        if (v >> 31) n->ocp[i] = (uint16_t)v, v &= 0x7fffffff;
        else v = n->ocp[i];
        memcpy(n->r + OCPDR, &v, 4);
    }
    if (off == GPHY_OCP && size == 4) { /* a PHY register, likewise; the top bit then says "done", low after a write and high after a read */
        unsigned i = v >> 16 & 0x7fff;
        if (v >> 31) {
            n->phy[i] = (uint16_t)v, v &= 0x7fffffff;
            if (i == BMCR) n->phy[i] &= (uint16_t)~0x8200, link_set(n); /* "reset" and "negotiate again" are done as soon as asked */
        } else
            v = 0x80000000 | (i == BMCR + 1 ? 0x7949 | (n->link ? 0x0024 : 0)   /* its status: negotiated, and the link */
                              : i == PHYSR ? (n->link ? 0x022c : 0)              /* ... and at what speed: 5 Gb/s, both ways at once */
                              : n->phy[i]);
        memcpy(n->r + GPHY_OCP, &v, 4);
    }
    if (off < MAC0_BKP + 6 && off + (uint64_t)size > MAC0_BKP) memcpy(n->r + off, &old, (size_t)size); /* the address it was made with cannot be written */
}
static void rtl_mmio(void *dev, uint64_t off, bool write, int size, void *data)
{
    Rtl *n = dev;
    if (off + (uint64_t)size > REGS) {
        if (!write) memset(data, 0xff, (size_t)size);
        return;
    }
    if (write) {
        uint64_t old = get(n->r + off, size);
        memcpy(n->r + off, data, (size_t)size);
        wrote(n, off, size, old);
        return;
    }
    uint8_t now[REGS > 0xf8 ? 0xf8 : REGS]; /* the registers that are not simply what was written, as they read this moment */
    if (off >= sizeof now) {
        memcpy(data, n->r + off, (size_t)size);
        return;
    }
    memcpy(now, n->r, sizeof now);
    uint32_t v = n->isr;
    memcpy(now + ISR, &v, 4);
    v = ((uint32_t)get(n->r + TXCFG, 4) & 0x000ff7ff) | XID << 20 | 1 << 11; /* who it is; and its transmitter has nothing left to send */
    memcpy(now + TXCFG, &v, 4);
    now[PHYSTATUS] = n->link ? 0x13 : 0;          /* up, full duplex, 1000 Mb/s */
    now[MCU] = (n->r[MCU] & 0x80) | 0x32;         /* both FIFOs empty, the link list ready */
    now[INTR_MITIGATE] |= 0x03, now[INTR_MITIGATE + 1] |= 0x01; /* ... and so says this one */
    memcpy(data, now + off, (size_t)MIN((uint64_t)size, sizeof now - off));
}

void rtl8126_add(int bdf, const char *path)
{
    static const uint8_t mac[6] = {0x02, 0x00, 0x6d, 0x65, 0x6d, 0x75};
    Rtl *n = calloc(1, sizeof *n);
    if (!n) die("no memory for the network card");
    memcpy(n->r + MAC0, mac, 6), memcpy(n->r + MAC0_BKP, mac, 6);
    n->r[MCU] = 0x80;         /* as the card comes up: its management processor's, until a driver takes it */
    n->phy[BMCR] = 0x1040;    /* negotiating */
    pthread_mutex_init(&n->lock, nullptr);
    n->pci = pci_add(bdf, 0x10ec, 0x8126, 0x020000, 2, REGS, 32, rtl_mmio, n);
    if (!path) return;
    struct sockaddr_un me = {.sun_family = AF_UNIX};
    n->peer.sun_family = AF_UNIX;
    if (strlen(path) + 6 > sizeof me.sun_path) die("-net %s: the name is too long for a socket", path);
    strcpy(me.sun_path, path), snprintf(n->peer.sun_path, sizeof n->peer.sun_path, "%s.peer", path);
    unlink(path);
    if ((n->fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0 || bind(n->fd, (struct sockaddr *)&me, sizeof me)) die("-net %s: %s", path, strerror(errno));
    struct timeval most = {.tv_usec = 100000}; /* that a segment waits (put) */
    setsockopt(n->fd, SOL_SOCKET, SO_SNDTIMEO, &most, sizeof most);
    n->cable = n->link = true;
    pthread_t th;
    if (pthread_create(&th, nullptr, wire, n)) die("no thread for the network card");
}
