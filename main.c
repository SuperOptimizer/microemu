/* microemu: a virtual machine monitor. It builds a small PC (processors, memory, a serial port) and starts a micros
   kernel in it directly, by micros' boot protocol, with no firmware. The processors are Linux's KVM (kvm.c) where
   there is /dev/kvm, and our own interpreter (cpu.c, vec.c, apic.c) where there is none or -emulate asks for it.

   usage: microemu [-machine pc|desk] [-m SIZE] [-smp N] [-initrd FILE] [-append "WORDS"] [-disk FILE]... [-timeout SECONDS]
                   [-button SECONDS] [-emulate] [-jit] [-warp] [-count] KERNEL
   -machine desk: not the small PC but a machine in the shape of a real one, the desk workstation (desk.c, pc.c); its
   processors are always ours. -disk may be given up to four times (three on the desk machine). -button: the power
   button is pressed after that many seconds of the guest's time (the desk machine has one).
   -jit: the interpreter with the translator in front of it (jit.c; the processors are then ours, as with -emulate).
   -warp: the interpreter does not wait out the guest's idle time, and its random numbers are a fixed sequence: a run
   repeats exactly. -count: how many instructions it ran, and how fast.
   The exit status is the guest's own (micros leaves the small PC through port 0xf4; a guest that turns the desk
   machine off leaves with 0, one that restarts it with 122), 124 after a timeout, 125 if the guest dies. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "emu.h"

Opts opts = {.mem = 1 * GiB, .ncpu = 1, .cmdline = ""};
uint8_t *ram;
uint64_t ram_low, ram_high;

void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fflush(stdout);
    fprintf(stderr, "microemu: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(125);
}
void *slurp(const char *path, uint64_t *size)
{
    struct stat st;
    int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st)) die("%s: %s", path, strerror(errno));
    uint8_t *p = malloc((size_t)st.st_size + 1);
    if (!p) die("%s: out of memory", path);
    for (off_t done = 0; done < st.st_size;) {
        ssize_t n = read(fd, p + done, (size_t)(st.st_size - done));
        if (n <= 0) die("%s: %s", path, n ? strerror(errno) : "shorter than it said");
        done += n;
    }
    close(fd);
    *size = (uint64_t)st.st_size;
    return p;
}
void *gpa(uint64_t pa, uint64_t len)
{
    if (pa < ram_low && len <= ram_low - pa) return ram + pa;
    if (pa >= HIGH_BASE && pa - HIGH_BASE < ram_high && len <= ram_high - (pa - HIGH_BASE)) return ram + ram_low + (pa - HIGH_BASE);
    return nullptr;
}

void irq_msi(uint64_t addr, uint32_t data)
{
    if (opts.emulate)
        emu_msi(addr, data);
    else
        kvm_msi(addr, data);
}
void irq_line(int irq, bool level)
{
    if (opts.emulate)
        emu_line(irq, level);
    else
        kvm_line(irq, level);
}
void on_machine(void (*fn)(void *), void *arg)
{
    if (opts.emulate) {
        emu_call(fn, arg);
        return;
    }
    pthread_mutex_lock(&dev_lock);
    fn(arg);
    pthread_mutex_unlock(&dev_lock);
}
uint64_t time_now(void) { return emu_now(); } /* (only the desk machine's devices ask, and its processors are the interpreter) */

static uint64_t size_arg(const char *s)
{
    char *end;
    uint64_t v = strtoull(s, &end, 10);
    if (*end == 'G' || *end == 'g')
        v *= GiB;
    else if (*end == 'M' || *end == 'm' || !*end)
        v *= MiB;
    else
        die("a size is a number of M or G: %s", s);
    return v;
}
static void on_alarm(int)
{
    static const char msg[] = "\nmicroemu: timeout\n";
    if (write(2, msg, sizeof msg - 1)) {}
    term_restore();
    _exit(124);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (a[0] != '-') {
            if (opts.kernel) die("one kernel: %s or %s", opts.kernel, a);
            opts.kernel = a;
            continue;
        }
        if (!strcmp(a, "-emulate") || !strcmp(a, "-warp") || !strcmp(a, "-count") || !strcmp(a, "-jit")) {
            *(a[1] == 'e' ? &opts.emulate : a[1] == 'w' ? &opts.warp : a[1] == 'c' ? &opts.count : &opts.jit) = true;
            continue;
        }
        if (!v) die("%s needs a value", a);
        if (!strcmp(a, "-m"))
            opts.mem = size_arg(v);
        else if (!strcmp(a, "-smp"))
            opts.ncpu = atoi(v);
        else if (!strcmp(a, "-initrd"))
            opts.initrd = v;
        else if (!strcmp(a, "-append"))
            opts.cmdline = v;
        else if (!strcmp(a, "-disk")) {
            if (opts.ndisk == (int)countof(opts.disk)) die("at most %d disks", (int)countof(opts.disk));
            opts.disk[opts.ndisk++] = v;
        } else if (!strcmp(a, "-timeout"))
            opts.timeout = atoi(v);
        else if (!strcmp(a, "-button"))
            opts.button = atoi(v);
        else if (!strcmp(a, "-net"))
            opts.net = v;
        else if (!strcmp(a, "-machine")) {
            if (strcmp(v, "pc") && strcmp(v, "desk")) die("the machines are pc and desk, not %s", v);
            opts.desk = !strcmp(v, "desk");
        }
        else
            die("unknown option %s", a);
        i++;
    }
    if (!opts.kernel)
        die("usage: microemu [-machine pc|desk] [-m SIZE] [-smp N] [-initrd FILE] [-append \"WORDS\"] [-disk FILE]... [-timeout SECONDS] "
            "[-button SECONDS] [-emulate] [-jit] [-warp] [-count] KERNEL");
    if (opts.ncpu < 1 || opts.ncpu > MAX_CPUS) die("1 to %d processors", MAX_CPUS);
    opts.mem = UP(opts.mem, 2 * MiB);
    if (opts.mem < 64 * MiB) die("at least 64M of memory");
    ram_low = MIN(opts.mem, LOW_MAX), ram_high = opts.mem - ram_low;
    ram = mmap(nullptr, opts.mem, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (ram == MAP_FAILED) die("no %llu MiB of memory for the guest: %s", (unsigned long long)(opts.mem / MiB), strerror(errno));
    madvise(ram, opts.mem, MADV_HUGEPAGE); /* fewer, larger pages under the guest's */
    if (opts.timeout > 0) {
        signal(SIGALRM, on_alarm);
        alarm((unsigned)opts.timeout);
    }
    if (opts.desk)
        desk_init();
    else {
        pci_add(-1, 0x1b36, 0x0008, 0x060000, 0, 0, 0, nullptr, nullptr); /* the host bridge, 00:00.0 */
        for (int i = 0; i < opts.ndisk; i++) nvme_add(-1, 0x1b36, 0x0010, "microemu NVMe", opts.disk[i], nullptr);
        if (opts.net) rtl8126_add(-1, opts.net);
    }
    pci_ready();
    uart_init();
    if (opts.jit || opts.desk) opts.emulate = true; /* (the desk machine's processor, interrupt controllers and clock are not KVM's to be) */
    if (!opts.emulate && access("/dev/kvm", R_OK | W_OK)) {
        fprintf(stderr, "microemu: no /dev/kvm here: the processors are our interpreter\n");
        opts.emulate = true;
    }
    if (opts.emulate)
        emu_run();
    else
        kvm_run();
}
