/* Processors by Linux's KVM: the hardware's own virtualization, driven through /dev/kvm. KVM also provides each
   processor's local APIC and the I/O APIC, so interrupts between processors and their timers never leave the kernel;
   we see only the accesses to our own devices. One thread a processor. */
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "emu.h"

typedef struct {
    int id, fd;
    struct kvm_run *run;
    pthread_t thread;
} Vcpu;
static int kvm, vm;
static Vcpu vcpus[MAX_CPUS];
static struct kvm_cpuid2 *cpuid; /* what every processor reports, but for its own number */

static struct kvm_cpuid_entry2 *leaf(uint32_t fn, uint32_t idx)
{
    for (uint32_t i = 0; i < cpuid->nent; i++)
        if (cpuid->entries[i].function == fn && cpuid->entries[i].index == idx) return &cpuid->entries[i];
    return nullptr;
}
static struct kvm_cpuid_entry2 *leaf_add(uint32_t fn, uint32_t idx)
{
    struct kvm_cpuid_entry2 *e = leaf(fn, idx);
    if (!e) {
        e = &cpuid->entries[cpuid->nent++];
        *e = (struct kvm_cpuid_entry2){.function = fn, .index = idx};
    }
    return e;
}
/* The time-stamp counter's rate in kHz: KVM's word for it, or measured against the host's clock. */
static uint32_t tsc_khz(int cpu_fd)
{
    int khz = ioctl(cpu_fd, KVM_GET_TSC_KHZ, 0);
    if (khz > 0) return (uint32_t)khz;
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    uint64_t t0 = __builtin_ia32_rdtsc(), t1, ns;
    do {
        clock_gettime(CLOCK_MONOTONIC, &b);
        t1 = __builtin_ia32_rdtsc();
        ns = (uint64_t)(b.tv_sec - a.tv_sec) * 1000000000 + (uint64_t)b.tv_nsec - (uint64_t)a.tv_nsec;
    } while (ns < 50000000);
    return (uint32_t)((t1 - t0) * 1000000 / ns);
}
/* The CPUID the guest sees: what KVM can give of the host's, and on top of it what our machine adds. */
static void cpuid_init(int cpu_fd)
{
    enum { MAXENT = 256 };
    cpuid = calloc(1, sizeof *cpuid + (MAXENT + 8) * sizeof cpuid->entries[0]);
    cpuid->nent = MAXENT;
    if (ioctl(kvm, KVM_GET_SUPPORTED_CPUID, cpuid)) die("KVM_GET_SUPPORTED_CPUID: %s", strerror(errno));
    struct kvm_cpuid_entry2 *e = leaf(1, 0);
    if (!e) die("KVM offers no CPUID");
    e->ecx |= 1u << 31 | 1u << 21; /* under a hypervisor; x2APIC, which KVM's local APIC always has */
    if (ioctl(kvm, KVM_CHECK_EXTENSION, KVM_CAP_TSC_DEADLINE_TIMER) > 0) e->ecx |= 1u << 24;
    if (opts.ncpu > 1) e->edx |= 1u << 28;
    e->ebx = (e->ebx & 0xff00ffff) | (uint32_t)MIN(opts.ncpu, 255) << 16;
    /* topology: every processor a core of one package; its number is its x2APIC id (vcpu_start puts it in) */
    uint32_t shift = 0;
    while ((1 << shift) < opts.ncpu) shift++;
    for (uint32_t i = 0; i < cpuid->nent;)
        if (cpuid->entries[i].function == 0xb || cpuid->entries[i].function == 0x1f)
            cpuid->entries[i] = cpuid->entries[--cpuid->nent];
        else
            i++;
    *leaf_add(0xb, 0) = (struct kvm_cpuid_entry2){.function = 0xb, .index = 0, .flags = KVM_CPUID_FLAG_SIGNIFCANT_INDEX, .eax = 0, .ebx = 1, .ecx = 0x100};
    *leaf_add(0xb, 1) = (struct kvm_cpuid_entry2){.function = 0xb, .index = 1, .flags = KVM_CPUID_FLAG_SIGNIFCANT_INDEX, .eax = shift,
                                                 .ebx = (uint32_t)opts.ncpu, .ecx = 0x201};
    if ((e = leaf(0, 0)) && e->eax < 0xb) e->eax = 0xb;
    /* the leaf hypervisors give the counter's and the APIC timer's rates in, so no guest has to measure them */
    e = leaf_add(0x40000000, 0);
    if (!e->ebx) e->ebx = 0x4b4d564b, e->ecx = 0x564b4d56, e->edx = 0x4d; /* "KVMKVMKVM" */
    e->eax = 0x40000010;
    *leaf_add(0x40000010, 0) = (struct kvm_cpuid_entry2){.function = 0x40000010, .eax = tsc_khz(cpu_fd), .ebx = 1000000};
}

static void vcpu_start(Vcpu *c, Entry en)
{
    for (uint32_t i = 0; i < cpuid->nent; i++) {
        struct kvm_cpuid_entry2 *e = &cpuid->entries[i];
        if (e->function == 1) e->ebx = (e->ebx & 0x00ffffff) | (uint32_t)c->id << 24;
        if (e->function == 0xb) e->edx = (uint32_t)c->id;
    }
    if (ioctl(c->fd, KVM_SET_CPUID2, cpuid)) die("KVM_SET_CPUID2: %s", strerror(errno));
    if (c->id) { /* the others wait, as on a real machine, for the first to start them (INIT, then a start-up IPI) */
        struct kvm_mp_state mp = {KVM_MP_STATE_UNINITIALIZED};
        if (ioctl(c->fd, KVM_SET_MP_STATE, &mp)) die("KVM_SET_MP_STATE: %s", strerror(errno));
        return;
    }
    /* the first: in long mode already, on the page tables boot.c built, at the kernel's entry */
    struct kvm_sregs s;
    if (ioctl(c->fd, KVM_GET_SREGS, &s)) die("KVM_GET_SREGS: %s", strerror(errno));
    struct kvm_segment code = {.selector = 0x08, .limit = 0xffffffff, .type = 11, .present = 1, .s = 1, .l = 1, .g = 1};
    struct kvm_segment data = {.selector = 0x10, .limit = 0xffffffff, .type = 3, .present = 1, .s = 1, .db = 1, .g = 1};
    s.cs = code, s.ds = s.es = s.fs = s.gs = s.ss = data;
    s.cr0 = 0x80050033; /* paging, write protection, protected mode */
    s.cr3 = en.cr3;
    s.cr4 = 0x20;   /* PAE */
    s.efer = 0xd00; /* long mode, active; no-execute */
    if (ioctl(c->fd, KVM_SET_SREGS, &s)) die("KVM_SET_SREGS: %s", strerror(errno));
    struct kvm_regs r = {.rip = en.rip, .rdi = en.rdi, .rflags = 2};
    if (ioctl(c->fd, KVM_SET_REGS, &r)) die("KVM_SET_REGS: %s", strerror(errno));
}

[[noreturn]] static void vcpu_dead(Vcpu *c, const char *why)
{
    struct kvm_regs r = {0};
    struct kvm_sregs s = {0};
    ioctl(c->fd, KVM_GET_REGS, &r), ioctl(c->fd, KVM_GET_SREGS, &s);
    fflush(stdout);
    fprintf(stderr, "\nmicroemu: processor %d: %s\n rip %016llx rsp %016llx rflags %llx cs %x\n cr0 %llx cr2 %llx cr3 %llx cr4 %llx efer %llx\n", c->id,
            why, r.rip, r.rsp, r.rflags, s.cs.selector, s.cr0, s.cr2, s.cr3, s.cr4, s.efer);
    exit(125);
}
static void *cpu_thread(void *arg)
{
    Vcpu *c = arg;
    struct kvm_run *run = c->run;
    char why[96];
    for (;;) {
        if (ioctl(c->fd, KVM_RUN, 0)) {
            if (errno == EINTR || errno == EAGAIN) continue;
            snprintf(why, sizeof why, "KVM_RUN: %s", strerror(errno));
            vcpu_dead(c, why);
        }
        switch (run->exit_reason) {
        case KVM_EXIT_IO:
            pthread_mutex_lock(&dev_lock);
            for (uint32_t i = 0; i < run->io.count; i++)
                io_port(run->io.port, run->io.direction == KVM_EXIT_IO_OUT, run->io.size, (uint8_t *)run + run->io.data_offset + i * run->io.size);
            pthread_mutex_unlock(&dev_lock);
            break;
        case KVM_EXIT_MMIO:
            pthread_mutex_lock(&dev_lock);
            io_mmio(run->mmio.phys_addr, run->mmio.is_write, (int)run->mmio.len, run->mmio.data);
            pthread_mutex_unlock(&dev_lock);
            break;
        case KVM_EXIT_HLT: break; /* KVM's APIC keeps halted processors itself; one that gets here just goes back */
        case KVM_EXIT_SHUTDOWN: vcpu_dead(c, "the guest faulted with no way to handle it (triple fault)");
        case KVM_EXIT_FAIL_ENTRY:
            snprintf(why, sizeof why, "the processor refused the guest's state (%llx)", (unsigned long long)run->fail_entry.hardware_entry_failure_reason);
            vcpu_dead(c, why);
        case KVM_EXIT_INTERNAL_ERROR:
            snprintf(why, sizeof why, "KVM internal error %u", run->internal.suberror);
            vcpu_dead(c, why);
        default:
            snprintf(why, sizeof why, "an exit we do not handle (%u)", run->exit_reason);
            vcpu_dead(c, why);
        }
    }
}

void kvm_msi(uint64_t addr, uint32_t data)
{
    struct kvm_msi m = {.address_lo = (uint32_t)addr, .address_hi = (uint32_t)(addr >> 32), .data = data};
    ioctl(vm, KVM_SIGNAL_MSI, &m);
}

void kvm_line(int irq, bool level)
{
    struct kvm_irq_level l = {.irq = (uint32_t)irq, .level = level};
    if (vm) ioctl(vm, KVM_IRQ_LINE, &l);
}

void kvm_run(void)
{
    if ((kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC)) < 0) die("/dev/kvm: %s", strerror(errno));
    if (ioctl(kvm, KVM_GET_API_VERSION, 0) != 12) die("a KVM we do not know");
    if ((vm = ioctl(kvm, KVM_CREATE_VM, 0)) < 0) die("KVM_CREATE_VM: %s", strerror(errno));
    /* Intel processors want two unused pieces of guest address space for their own bookkeeping; these are in the gap. */
    uint64_t ident = 0xfffbc000;
    ioctl(vm, KVM_SET_IDENTITY_MAP_ADDR, &ident);
    ioctl(vm, KVM_SET_TSS_ADDR, 0xfffbd000ul);
    if (ioctl(vm, KVM_CREATE_IRQCHIP, 0)) die("KVM_CREATE_IRQCHIP: %s", strerror(errno));
    struct kvm_userspace_memory_region low = {.slot = 0, .guest_phys_addr = 0, .memory_size = ram_low, .userspace_addr = (uint64_t)ram};
    struct kvm_userspace_memory_region high = {.slot = 1, .guest_phys_addr = HIGH_BASE, .memory_size = ram_high, .userspace_addr = (uint64_t)ram + ram_low};
    if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &low) || (ram_high && ioctl(vm, KVM_SET_USER_MEMORY_REGION, &high)))
        die("KVM_SET_USER_MEMORY_REGION: %s", strerror(errno));
    int run_size = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
    for (int i = 0; i < opts.ncpu; i++) {
        Vcpu *c = &vcpus[i];
        c->id = i;
        if ((c->fd = ioctl(vm, KVM_CREATE_VCPU, i)) < 0) die("KVM_CREATE_VCPU: %s", strerror(errno));
        if ((c->run = mmap(nullptr, (size_t)run_size, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd, 0)) == MAP_FAILED) die("mmap of a processor: %s", strerror(errno));
    }
    cpuid_init(vcpus[0].fd);
    struct kvm_cpuid_entry2 *ext = leaf(0x80000001, 0);
    Entry en = boot_micros(ext && (ext->edx >> 26 & 1));
    for (int i = 0; i < opts.ncpu; i++) vcpu_start(&vcpus[i], en);
    for (int i = 1; i < opts.ncpu; i++)
        if (pthread_create(&vcpus[i].thread, nullptr, cpu_thread, &vcpus[i])) die("no thread for processor %d", i);
    cpu_thread(&vcpus[0]);
}
