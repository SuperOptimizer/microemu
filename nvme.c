/* An NVMe controller (1.2, the NVM command set) with one namespace, which is a file: 512-byte blocks, as many as the
   file holds. A command runs when the guest rings its doorbell, on that processor's thread, and has completed by the
   time the write to the doorbell returns: reads and writes go straight between the file and the guest's own pages.
   It may ask for some of the guest's memory, as a drive without its own does (the host memory buffer). It has no need of it, but
   it writes there as it works and looks whether what it wrote before is still there, and at all of it when it has to give it back. If anything
   has changed the guest has used memory it had given away: that is said on stderr, and the controller fails. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include "emu.h"

typedef struct {
    uint8_t opc, flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t rsv, mptr, prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
} Cmd; /* 64 bytes */
typedef struct {
    uint32_t result, rsv;
    uint16_t sq_head, sq_id, cid, status; /* status bit 0: the phase, which tells new entries from old */
} Cpl; /* 16 bytes */

enum {
    HOST_MEMORY = 0x0d, /* the feature */
    NQ = 17,       /* queue pairs: the admin one and 16 for I/O */
    MAXQ = 1024,   /* entries a queue */
    MDTS = 9,      /* a command moves at most 4 KiB << 9: what one page of PRPs can name */
    LBA_SHIFT = 9,
    BELLS = 0x1000,
    /* a command's status: the kind in bits 8 up, the code below */
    INVALID_OPCODE = 0x01, INVALID_FIELD = 0x02, TRANSFER_ERROR = 0x04, INVALID_NS = 0x0b, SEQUENCE_ERROR = 0x0c, LBA_RANGE = 0x80,
    CQ_INVALID = 0x100, QID_INVALID = 0x101, QSIZE_INVALID = 0x102, VECTOR_INVALID = 0x108, DELETE_INVALID = 0x10c,
    WRITE_FAULT = 0x280, READ_ERROR = 0x281,
    NO_REPLY = 0xffff, /* ours: the command stays outstanding */
};
typedef struct {
    Cmd *cmd; /* in the guest's memory; null: no such queue */
    uint32_t size, head, tail, cq;
} Sq;
typedef struct {
    Cpl *cpl;
    uint32_t size, head, tail, vec;
    uint16_t phase;
    bool irq, raise; /* interrupts wanted; one owed */
} Cq;
typedef struct {
    PciFn *pci;
    int fd, number;
    uint16_t vendor;
    const char *model;
    uint64_t nblocks;
    const Borrow *ask;
    struct {
        uint64_t *cell; /* pairs: anything, and what goes with it in that place */
        uint64_t n;     /* so many pairs */
    } *lent;            /* the guest's memory, while we have it; null: we do not */
    uint32_t nlent, lent_pages;
    uint64_t lent_list, turn;
    uint32_t cc, csts, aqa;
    uint64_t asq, acq;
    Sq sq[NQ];
    Cq cq[NQ];
} Nvme;
static const uint64_t cap = (uint64_t)(MAXQ - 1) | 1 << 16 /* queues contiguous */ | 20ull << 24 /* ready within 10 s */ | 1ull << 37; /* NVM commands; a doorbell every 4 bytes, 4 KiB pages */

/* A command's data, as the pieces of our memory that its PRPs name: how many, or -1 if any is not the guest's memory.
   The first may start inside a page; the second is the page after it, or a page listing all the rest. */
static int prps(const Cmd *c, uint64_t len, struct iovec *iov)
{
    int k = 0;
    uint64_t *list = nullptr, i = 0;
    for (uint64_t pa = c->prp1, piece; len; len -= piece) {
        piece = MIN(len, PAGE - (pa & (PAGE - 1)));
        void *p = gpa(pa, piece);
        if (!p || (k && (pa & (PAGE - 1)))) return -1;
        if (k && (char *)iov[k - 1].iov_base + iov[k - 1].iov_len == p)
            iov[k - 1].iov_len += piece; /* next to the one before, as a guest's buffers mostly are */
        else
            iov[k].iov_base = p, iov[k++].iov_len = piece;
        if (len - piece == 0) break;
        if (!list && len - piece <= PAGE) {
            pa = c->prp2;
            continue;
        }
        if (!list) list = gpa(DOWN(c->prp2, PAGE), PAGE), i = (c->prp2 & (PAGE - 1)) / 8;
        if (list && i == PAGE / 8 - 1 && len - piece > PAGE) list = gpa(DOWN(list[i], PAGE), PAGE), i = 0; /* a list's last entry: the next list */
        if (!list) return -1;
        pa = list[i++];
    }
    return k;
}
static bool transfer(int fd, struct iovec *iov, int k, uint64_t off, bool write)
{
    while (k) {
        ssize_t r = write ? pwritev(fd, iov, k, (off_t)off) : preadv(fd, iov, k, (off_t)off);
        for (int i = 0; i < k && !write; i++) jit_wrote(iov[i].iov_base, iov[i].iov_len); /* (it may have been code) */
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        off += (uint64_t)r;
        for (; k && (size_t)r >= iov->iov_len; k--, iov++) r -= (ssize_t)iov->iov_len;
        if (k) iov->iov_base = (char *)iov->iov_base + r, iov->iov_len -= (size_t)r;
    }
    return true;
}
static uint16_t reply(const Cmd *c, const void *data, uint64_t len) /* data to the guest */
{
    struct iovec iov[2];
    int k = prps(c, len, iov);
    if (k < 0) return TRANSFER_ERROR;
    for (int i = 0; i < k; data = (const char *)data + iov[i].iov_len, i++) memcpy(iov[i].iov_base, data, iov[i].iov_len), jit_wrote(iov[i].iov_base, iov[i].iov_len);
    return 0;
}

/* ---- the guest's memory, lent ---- */

static uint64_t mix(uint64_t v) { return v *= 0x9e3779b97f4a7c15, v ^= v >> 29, v *= 0xbf58476d1ce4e5b9, v ^ v >> 32; }
static bool intact(Nvme *n, uint64_t *c)
{
    if (c[1] == mix(c[0] ^ (uint64_t)c)) return true;
    fprintf(stderr, "microemu: nvme%d: the guest has written to memory that it had lent to this disk\n", n->number);
    n->csts |= 2; /* fatal */
    return false;
}
static void set(uint64_t *c, uint64_t v) { c[0] = v, c[1] = mix(v ^ (uint64_t)c); }
static void use(Nvme *n) /* a few places in it, with every command: others each time */
{
    for (int i = 0; n->lent && i < 8; i++) {
        uint64_t r = mix(++n->turn), *c = n->lent[r % n->nlent].cell + (r >> 16) % n->lent[r % n->nlent].n * 2;
        if (!intact(n, c)) return;
        set(c, r), jit_wrote((uint8_t *)c, 16);
    }
}
static void give_back(Nvme *n)
{
    bool ok = true;
    for (uint32_t i = 0; i < n->nlent; i++)
        for (uint64_t k = 0; ok && k < n->lent[i].n; k++) ok = intact(n, n->lent[i].cell + 2 * k);
    free(n->lent);
    n->lent = nullptr, n->nlent = n->lent_pages = 0;
}
static uint16_t borrow(Nvme *n, const Cmd *c)
{
    struct {
        uint64_t pa;
        uint32_t pages, rsv;
    } *list;
    if (!n->ask) return INVALID_FIELD;
    if (!(c->cdw11 & 1)) return give_back(n), 0;
    if (n->lent) return SEQUENCE_ERROR;
    uint32_t count = c->cdw15;
    uint64_t at = (c->cdw13 & ~15u) | (uint64_t)c->cdw14 << 32, sum = 0;
    if (c->cdw12 < n->ask->least || !count || count > (n->ask->pieces ? n->ask->pieces : 65536)) return INVALID_FIELD;
    if (!(list = gpa(at, count * sizeof *list))) return TRANSFER_ERROR;
    if (!(n->lent = calloc(count, sizeof *n->lent))) die("out of memory");
    for (uint32_t i = 0; i < count; i++) {
        uint64_t pa = list[i].pa, len = list[i].pages * PAGE;
        bool bad = pa & (PAGE - 1) || !len || list[i].pages < n->ask->piece || !(n->lent[i].cell = gpa(pa, len)) || (at < pa + len && pa < at + count * sizeof *list);
        for (uint32_t k = 0; k < i; k++) bad |= pa < list[k].pa + list[k].pages * PAGE && list[k].pa < pa + len;
        if (bad) return free(n->lent), n->lent = nullptr, INVALID_FIELD;
        n->lent[i].n = len / 16, sum += list[i].pages;
    }
    if (sum != c->cdw12) return free(n->lent), n->lent = nullptr, INVALID_FIELD;
    n->nlent = count, n->lent_pages = c->cdw12, n->lent_list = at;
    for (uint32_t i = 0; i < count; i++) {
        for (uint64_t k = 0; k < n->lent[i].n; k++) set(n->lent[i].cell + 2 * k, k);
        jit_wrote((uint8_t *)n->lent[i].cell, n->lent[i].n * 16);
    }
    return 0;
}

static void put(uint8_t *p, uint64_t v, int n) { memcpy(p, &v, (size_t)n); }
static void text(uint8_t *p, const char *s, size_t n) /* padded with spaces, as the standard has its strings */
{
    memset(p, ' ', n);
    memcpy(p, s, strlen(s));
}
static uint16_t identify(Nvme *n, const Cmd *c)
{
    static uint8_t d[PAGE];
    memset(d, 0, PAGE);
    switch (c->cdw10 & 0xff) {
    case 0: /* a namespace */
        if (c->nsid != 1) return INVALID_NS;
        put(d, n->nblocks, 8), put(d + 8, n->nblocks, 8), put(d + 16, n->nblocks, 8); /* size, capacity, in use */
        d[128 + 2] = LBA_SHIFT; /* its one format */
        break;
    case 1: /* the controller */
        put(d, n->vendor, 2), put(d + 2, n->vendor, 2);
        text(d + 4, "microemu0", 20), d[4 + 8] = (uint8_t)('0' + n->number), text(d + 24, n->model, 40), text(d + 64, "1", 8);
        d[77] = MDTS;
        put(d + 80, 0x10200, 4);
        d[512] = 0x66, d[513] = 0x44; /* commands of 64 bytes, completions of 16 */
        if (n->ask) put(d + 272, n->ask->want, 4), put(d + 276, n->ask->least, 4), put(d + 332, n->ask->piece, 4), put(d + 336, n->ask->pieces, 2); /* (the last two are from 1.4 on) */
        put(d + 516, 1, 4);           /* namespaces */
        d[520] = 1 << 2;              /* it knows dataset management */
        break;
    case 2: /* the namespaces in use, after a given one */
        if (c->nsid < 1) put(d, 1, 4);
        break;
    default: return INVALID_FIELD;
    }
    return reply(c, d, PAGE);
}

static uint16_t admin(Nvme *n, const Cmd *c, uint32_t *result)
{
    uint32_t id = c->cdw10 & 0xffff, size = (c->cdw10 >> 16) + 1;
    switch (c->opc) {
    case 0x06: return identify(n, c);
    case 0x09: /* set features, */
    case 0x0a: /* get features: how many queues there may be, and the guest's memory */
        if ((c->cdw10 & 0xff) == HOST_MEMORY) {
            if (c->opc == 9) return borrow(n, c);
            if (!n->ask) return INVALID_FIELD;
            uint8_t d[PAGE] = {};
            put(d, n->lent_pages, 4), put(d + 4, n->lent_list, 8), put(d + 12, n->nlent, 4);
            *result = n->lent != nullptr;
            return reply(c, d, PAGE);
        }
        if ((c->cdw10 & 0xff) != 7) return INVALID_FIELD;
        *result = (NQ - 2) << 16 | (NQ - 2);
        return 0;
    case 0x05: { /* a completion queue */
        Cq *q = &n->cq[id < NQ ? id : 0];
        if (!id || id >= NQ || q->cpl) return QID_INVALID;
        if (size < 2 || size > MAXQ) return QSIZE_INVALID;
        if (c->cdw11 >> 16 >= NQ) return VECTOR_INVALID;
        Cpl *e = c->cdw11 & 1 && !(c->prp1 & (PAGE - 1)) ? gpa(c->prp1, size * sizeof *e) : nullptr; /* one piece of memory */
        if (!e) return INVALID_FIELD;
        memset(e, 0, size * sizeof *e), jit_wrote((uint8_t *)e, size * sizeof *e);
        *q = (Cq){.cpl = e, .size = size, .vec = c->cdw11 >> 16, .phase = 1, .irq = c->cdw11 & 2};
        return 0;
    }
    case 0x01: { /* a submission queue, and the completion queue it reports to */
        Sq *q = &n->sq[id < NQ ? id : 0];
        uint32_t cq = c->cdw11 >> 16;
        if (!id || id >= NQ || q->cmd) return QID_INVALID;
        if (!cq || cq >= NQ || !n->cq[cq].cpl) return CQ_INVALID;
        if (size < 2 || size > MAXQ) return QSIZE_INVALID;
        Cmd *e = c->cdw11 & 1 && !(c->prp1 & (PAGE - 1)) ? gpa(c->prp1, size * sizeof *e) : nullptr;
        if (!e) return INVALID_FIELD;
        *q = (Sq){.cmd = e, .size = size, .cq = cq};
        return 0;
    }
    case 0x00: /* a submission queue goes */
        if (!id || id >= NQ || !n->sq[id].cmd) return QID_INVALID;
        n->sq[id] = (Sq){};
        return 0;
    case 0x04: /* a completion queue goes, once nothing reports to it */
        if (!id || id >= NQ || !n->cq[id].cpl) return QID_INVALID;
        for (int i = 1; i < NQ; i++)
            if (n->sq[i].cmd && n->sq[i].cq == id) return DELETE_INVALID;
        n->cq[id] = (Cq){};
        return 0;
    case 0x08: /* abort: too late, always */
        *result = 1;
        return 0;
    case 0x0c: return NO_REPLY; /* tell me when something happens: nothing does */
    default: return INVALID_OPCODE;
    }
}

/* Dataset management: of what it can say about blocks only that nobody wants what is in them. Then the file need not hold it either:
   there is a hole there, which reads as zeroes, if the host's file system can do that, and what was there if not. */
static uint16_t dsm(Nvme *n, const Cmd *c)
{
    struct {
        uint32_t attr, count;
        uint64_t lba;
    } r[256]; /* a copy: the guest could change its own while we look */
    uint32_t nr = (c->cdw10 & 0xff) + 1;
    uint8_t *d = (uint8_t *)r;
    struct iovec iov[2];
    int k = prps(c, nr * sizeof *r, iov);
    if (k < 0) return TRANSFER_ERROR;
    for (int i = 0; i < k; d += iov[i].iov_len, i++) memcpy(d, iov[i].iov_base, iov[i].iov_len);
    for (uint32_t i = 0; i < nr; i++)
        if (r[i].lba > n->nblocks || r[i].count > n->nblocks - r[i].lba) return LBA_RANGE;
    if (!(c->cdw11 & 4)) return 0; /* a hint about how it will be used */
    for (uint32_t i = 0; i < nr; i++) {
        if (!r[i].count) continue;
        while (fallocate(n->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(r[i].lba << LBA_SHIFT), (off_t)r[i].count << LBA_SHIFT)) {
            if (errno == EINTR) continue;
            if (errno == EOPNOTSUPP || errno == ENOSYS) return 0;
            return WRITE_FAULT;
        }
    }
    return 0;
}
static uint16_t io(Nvme *n, const Cmd *c)
{
    if (c->opc == 0) return fdatasync(n->fd) ? WRITE_FAULT : 0; /* flush */
    if (c->opc != 1 && c->opc != 2 && c->opc != 9) return INVALID_OPCODE;
    if (c->nsid != 1) return INVALID_NS;
    if (c->opc == 9) return dsm(n, c);
    uint64_t lba = c->cdw10 | (uint64_t)c->cdw11 << 32, count = (c->cdw12 & 0xffff) + 1, len = count << LBA_SHIFT;
    if (lba >= n->nblocks || count > n->nblocks - lba) return LBA_RANGE;
    if (len > PAGE << MDTS) return INVALID_FIELD;
    struct iovec iov[(1 << MDTS) + 1];
    int k = prps(c, len, iov);
    if (k < 0) return TRANSFER_ERROR;
    if (!transfer(n->fd, iov, k, lba << LBA_SHIFT, c->opc == 1)) return c->opc == 1 ? WRITE_FAULT : READ_ERROR;
    return 0;
}

/* Every command the guest has queued, in order, for as long as there is room to report it. */
static void run(Nvme *n)
{
    if (!(n->csts & 1)) return;
    for (unsigned id = 0; id < NQ; id++) {
        Sq *s = &n->sq[id];
        while (s->cmd && s->head != s->tail) {
            Cq *q = &n->cq[s->cq];
            if ((q->tail + 1) % q->size == q->head) break; /* until the guest has taken some completions */
            if (id) use(n);
            if (n->csts & 2) return;
            Cmd c = s->cmd[s->head];
            s->head = (s->head + 1) % s->size;
            uint32_t result = 0;
            uint16_t status = id ? io(n, &c) : admin(n, &c, &result);
            if (status == NO_REPLY) continue;
            Cpl *e = &q->cpl[q->tail];
            jit_wrote((uint8_t *)e, sizeof *e);
            e->result = result, e->rsv = 0, e->sq_head = (uint16_t)s->head, e->sq_id = (uint16_t)id, e->cid = c.cid;
            __atomic_store_n(&e->status, (uint16_t)(status << 1 | q->phase), __ATOMIC_RELEASE); /* last: this is what a guest watches */
            if (++q->tail == q->size) q->tail = 0, q->phase ^= 1;
            q->raise = q->irq;
        }
    }
    for (int i = 0; i < NQ; i++)
        if (n->cq[i].raise) n->cq[i].raise = false, pci_msix(n->pci, (int)n->cq[i].vec); /* one interrupt for all of them */
}

static void start(Nvme *n) /* the guest enabled the controller: its admin queues are where it said */
{
    uint32_t sn = (n->aqa & 0xfff) + 1, cn = (n->aqa >> 16 & 0xfff) + 1;
    Cmd *s = gpa(n->asq & ~(PAGE - 1), sn * sizeof *s);
    Cpl *c = gpa(n->acq & ~(PAGE - 1), cn * sizeof *c);
    if (!s || !c || sn < 2 || cn < 2 || (n->cc >> 4 & 7) || (n->cc >> 7 & 0xf) || (n->cc >> 16 & 0xf) != 6 || (n->cc >> 20 & 0xf) != 4) {
        n->csts = 2; /* fatal: memory that is not there, or command sets, page or entry sizes that are not ours */
        return;
    }
    n->sq[0] = (Sq){.cmd = s, .size = sn};
    n->cq[0] = (Cq){.cpl = c, .size = cn, .phase = 1, .irq = true};
    n->csts = 1;
}
static uint32_t reg_read(Nvme *n, uint64_t off)
{
    switch (off) {
    case 0x00: return (uint32_t)cap;
    case 0x04: return (uint32_t)(cap >> 32);
    case 0x08: return 0x10200; /* version */
    case 0x14: return n->cc;
    case 0x1c: return n->csts;
    case 0x24: return n->aqa;
    case 0x28: return (uint32_t)n->asq;
    case 0x2c: return (uint32_t)(n->asq >> 32);
    case 0x30: return (uint32_t)n->acq;
    case 0x34: return (uint32_t)(n->acq >> 32);
    default: return 0;
    }
}
static void reg_write(Nvme *n, uint64_t off, uint32_t v)
{
    switch (off) {
    case 0x14: {
        bool was = n->cc & 1;
        n->cc = v;
        if (was && (!(v & 1) || v >> 14 & 3)) give_back(n);
        if (was && !(v & 1)) memset(n->sq, 0, sizeof n->sq), memset(n->cq, 0, sizeof n->cq), n->csts = 0; /* a reset */
        if (!was && (v & 1)) start(n);
        n->csts = (n->csts & ~0xcu) | (v >> 14 & 3 ? 2 << 2 : 0); /* asked to shut down: done */
        break;
    }
    case 0x24: n->aqa = v; break;
    case 0x28: n->asq = (n->asq & ~0xffffffffull) | v; break;
    case 0x2c: n->asq = (n->asq & 0xffffffff) | (uint64_t)v << 32; break;
    case 0x30: n->acq = (n->acq & ~0xffffffffull) | v; break;
    case 0x34: n->acq = (n->acq & 0xffffffff) | (uint64_t)v << 32; break;
    default:
        if (off < BELLS || off >= BELLS + NQ * 8) break;
        unsigned i = (unsigned)(off - BELLS) / 4, id = i / 2;
        if (i & 1) { /* completions taken up to here */
            if (n->cq[id].cpl && v < n->cq[id].size) n->cq[id].head = v;
        } else if (n->sq[id].cmd && v < n->sq[id].size) /* commands queued up to here */
            n->sq[id].tail = v;
        run(n);
    }
}
static void nvme_mmio(void *dev, uint64_t off, bool write, int size, void *data)
{
    if (!write) memset(data, 0, (size_t)size);
    if ((size != 4 && size != 8) || (off & 3)) return;
    for (int i = 0; i < size; i += 4) {
        uint32_t v;
        if (write)
            memcpy(&v, (char *)data + i, 4), reg_write(dev, off + (uint64_t)i, v);
        else
            v = reg_read(dev, off + (uint64_t)i), memcpy((char *)data + i, &v, 4);
    }
}

void nvme_add(int bdf, uint16_t vendor, uint16_t device, const char *model, const char *path, const Borrow *ask)
{
    static int number;
    Nvme *n = calloc(1, sizeof *n);
    struct stat st;
    if (!n || (n->fd = open(path, O_RDWR | O_CLOEXEC)) < 0 || fstat(n->fd, &st)) die("%s: %s", path, strerror(errno));
    n->nblocks = (uint64_t)st.st_size >> LBA_SHIFT;
    if (!n->nblocks) die("%s: not a block of disk", path);
    n->vendor = vendor, n->model = model, n->number = number++, n->ask = ask;
    n->pci = pci_add(bdf, vendor, device, 0x010802, 0, BELLS + NQ * 8, NQ, nvme_mmio, n);
}
