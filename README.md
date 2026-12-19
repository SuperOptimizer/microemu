# microemu

Our own emulators and virtual machines, written from scratch like [micros](https://github.com/SuperOptimizer/micros),
the operating system they are for. The first piece is here: a virtual machine monitor that builds a small modern PC and
starts a micros kernel in it directly, with no firmware and no boot loader.

    make                        # build/microemu, one static binary
    build/microemu -m 4G -smp 8 -initrd initrd.tar -disk disk.img -append "init=glibc exit" kernel.elf
    make test MICROS=../micros  # micros's self tests, a deliberate fault and a program, in it: PASS or FAIL
    make nested MICROS=../micros  # the same on a machine without /dev/kvm (tests/nested.sh says what it wants)

`-m` memory (default 1G), `-smp` processors (1), `-initrd` the tar archive micros loads programs from, `-disk` a file
that becomes an NVMe disk, `-append` the kernel's command line, `-timeout` seconds before giving up. The guest's serial
port is standard output and standard input; at a terminal every key goes to the guest, ^C too, and ^A x ends the
emulator. microemu's exit status is the guest's own (what it wrote to port 0xf4); 124 after a timeout, 125 if the guest
died, with its registers printed, 130 after ^A x.

Needs clang, and Linux with KVM (`/dev/kvm`) to run.

## The machine
- **Processors:** Linux's KVM runs them, a thread each, with the host's features plus x2APIC and the TSC-deadline timer;
  the interrupt controllers (local APICs, I/O APIC) are KVM's own. The first processor starts in long mode at the
  kernel's entry point; the others wait for INIT and start-up IPIs, as on a real machine.
- **Memory:** from 0 up to 3 GiB, the rest from 4 GiB; huge pages on the host where it gives them.
- **Boot:** the loader's job done from outside (`boot.c`): the kernel's ELF in place, its page tables, the memory map,
  the command line, the initrd, and the ACPI tables a kernel finds the machine by (MADT: processors and interrupt
  controllers; MCFG: PCI). The contract is micros's `bootinfo.h`, copied here.
- **Serial port:** a 16550 at 0x3f8; what it receives raises interrupt line 4.
- **PCI Express:** one bus, configuration space in memory, 64-bit BARs, MSI-X (`pci.c`).
- **NVMe:** a controller with one namespace, a file; queues created and deleted, reads and writes of any length the
  standard's PRP lists can describe, straight between the file and the guest's pages (`nvme.c`).
- **Leaving:** a write to port 0xf4 ends the emulator with that status.

## Tested
`make nested`, which is `make test` inside a Linux guest (Ubuntu's 7.0 kernel and its KVM) on QEMU 8.2's emulated AMD
processor: micros with 4 processors passes all its self tests in microemu (memory, threads, timers, cross-processor
calls, the NVMe disk by interrupt, its file tree, pipes, fork and exec, threads and futexes across the processors,
signals, 98 Linux processes and their children, and programs that read a line, single keys and a ^C that the test
types at the serial port), reports a deliberate fault, and returns a program's exit status.

Writing it found two things in micros that QEMU's emulated processor had hidden: it programmed the local APIC's timer
before switching the APIC on, which real processors and KVM do not allow, and a test that depended on what had been
allocated before it.

## Not yet verified
- Anything on a real machine's KVM, Intel's or AMD's. The only KVM it has met is the one above.
- Other processors starting when the host uses nested paging: QEMU's emulation of it hangs on real-mode guests (a bare
  five-instruction one too), so the nested test turns it off.
- The NVMe commands micros does not send: queue deletion, flush, get features, a PRP list that continues in a second
  page.
- The serial port at a real terminal: the tests type through a pipe.
- Speed. A command to the disk runs on the processor thread that rang the doorbell, under the one device lock.

## Next
A network card and a second kind of disk; disk commands off the processor threads; our own x86-64 interpreter as a
second way to run the processors, for machines without KVM and for looking inside a guest; and micros's own hypervisor
under the same machine model, so this runs on micros and not only on Linux.

## Layout
    emu.h        one header
    main.c       the command line, the guest's memory
    boot.c       a micros kernel put in place and described: page tables, BootInfo, ACPI
    kvm.c        processors by Linux's KVM
    dev.c        I/O ports: the serial port and its input, the way out
    pci.c        the PCI bus; nvme.c: the disk on it
    tests/       run.sh: the tests; nested.sh: the same where there is no KVM
