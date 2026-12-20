# microemu

Our own emulators and virtual machines, written from scratch like [micros](https://github.com/SuperOptimizer/micros),
the operating system they are for. Two pieces are here: a virtual machine monitor that builds a small modern PC and
starts a micros kernel in it directly, with no firmware and no boot loader; and three ways to run that machine's
processors: Linux's KVM, our own x86-64 interpreter, and the interpreter with a translator in front of it whose code
generator is [microc](https://github.com/SuperOptimizer/microc).

    make                        # build/microemu, one static binary (MICROC=DIR: where microc is, default ../microc)
    build/microemu -m 4G -smp 8 -initrd initrd.tar -disk disk.img -append "init=glibc exit" kernel.elf
    make test MICROS=../micros  # micros's self tests, a deliberate fault and a program, in it: PASS or FAIL
    make insn                   # the interpreter against this machine's processor, instruction by instruction
    make same MICROS=../micros  # the translator against the interpreter: one run of micros, the same both ways
    make nested MICROS=../micros  # make test's KVM half on a machine without /dev/kvm (tests/nested.sh says what it wants)

`-m` memory (default 1G), `-smp` processors (1), `-initrd` the tar archive micros loads programs from, `-disk` a file
that becomes an NVMe disk, `-append` the kernel's command line, `-timeout` seconds before giving up. `-emulate` runs the
processors on the interpreter although there is KVM; `-jit` on the interpreter with the translator; `-warp`
(interpreter) does not wait out the guest's idle time and makes its random numbers a fixed sequence, so a run repeats
exactly; `-count` says how many instructions were run and how fast, and what the translator did. The guest's serial
port is standard output and standard input; at a terminal every key goes to the guest, ^C too, and ^A x ends the
emulator. microemu's exit status is the guest's own (what it wrote to port 0xf4); 124 after a timeout, 125 if the guest
died, with its registers printed, 130 after ^A x.

Needs clang and Linux. With `/dev/kvm` the processors are KVM's; without it microemu says so and interprets them.
The translator is built in if make finds microc's sources (`MICROC`, by default a checkout next to this one); without
them everything else is built all the same and `-jit` says what is missing.

## The machine
- **Processors, by KVM** (`kvm.c`): a thread each, with the host's features plus x2APIC and the TSC-deadline timer;
  the interrupt controllers (local APICs, I/O APIC) are KVM's own. The first processor starts in long mode at the
  kernel's entry point; the others wait for INIT and start-up IPIs, as on a real machine.
- **Processors, by the interpreter** (`cpu.c`, `vec.c`, `apic.c`): an x86-64-v3 processor that calls itself "microemu
  cpu". One instruction at a time, from the guest's memory through the guest's page tables (4 levels, 2 MiB and 1 GiB
  pages, NX, write protection, SMEP, accessed and dirty bits), behind a small translation cache for each kind of
  access. Long mode in full as a kernel uses it: exceptions and interrupts through the IDT with stack switches,
  `syscall` and `sysret`, `swapgs`, the control and model-specific registers, FSGSBASE, UMIP, `rdrand`; real and
  32-bit protected mode only as far as starting another processor needs. The integer instructions with BMI1, BMI2 and
  ADX; SSE to SSE4.2, AVX, AVX2, FMA, F16C; x87 on the host's `long double`; `fxsave` and `xsave`. Floating point is
  done by the host's, in the guest's rounding mode, and its exceptions become the guest's. Its own local APICs (xAPIC
  and x2APIC, timer in all three modes, IPIs) and I/O APIC. One host thread runs every processor in turn; the clock
  is the instructions run, a nanosecond each (a 1 GHz TSC), so guests see time pass as work is done, and a machine
  with nothing to do sleeps until its next timer or the next key.
  Not there, and reported with the instruction's bytes if a guest wants them: MMX, the horizontal adds, dot products,
  `mpsadbw`, masked moves, gathers, `vtestps`, `phminposuw`, BCD arithmetic, compact `xsave`, AVX-512, 16-bit and
  32-bit programs, tasks, call gates, debug registers.
- **Processors, translated** (`jit.c`, `-jit`): guest code that has run 8 times is turned, a block at a time, into
  host code and run in the interpreter's place. A block is a path of up to 48 instructions through one page of code:
  past conditional jumps forward (taken, they leave it), through jumps and calls inside the page, and round again
  without leaving if it jumps back to its own start. microemu has no code generator of its own for this: a block is
  built as microc's intermediate representation (its SSA form) and goes through microc's optimiser, register
  allocator and x86-64 back end, compiled into microemu as a library, straight into memory that is then called. It
  translates the instructions compiled integer code is made of (moves, arithmetic and logic, shifts, comparisons, the
  stack, calls, returns and jumps, conditional moves and sets); anything else ends the block and is the
  interpreter's, and so is whatever could fault: guest memory is reached through the interpreter's own translation
  cache with a check in line, and a miss, a device's page or an access across a page's end leaves the block before
  that instruction. Flags are not worked out until something reads them, and a comparison and the jump after it
  become one test. Code that is written over is forgotten: a page that blocks came from cannot be written without
  the translator hearing of it, from the guest or from a device. The instructions run are counted exactly, so the
  guest's clock, interrupts and the turns the processors take are what they are without the translator.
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
**The interpreter.** `make insn`: 859 kinds of instruction (the integer ones in every operand size and addressing form,
flags, stack and string instructions, BMI and ADX, the vector moves, integer and floating-point arithmetic,
comparisons, conversions, shuffles and blends of SSE to AVX2, FMA, F16C, the string comparisons), each run 20,000
times with random registers, flags, memory and rounding mode by the host's processor (a Xeon) and by the interpreter:
registers, flags, vector registers, MXCSR and memory agree every time, or both fault alike; flags a processor
leaves undefined are not compared. It found four mistakes, all in floating point's corners (which NaN a fused
multiply-add keeps, and "inexact" or "invalid" in three conversions). `make test` with no KVM: micros with 4
processors passes all its self tests (below) on the interpreter, with the keys typed at the serial port; the
deliberate fault and the program's exit status too. 965 million instructions, at 50 to 68 million a second on that
host; twice under `-warp`, the two logs and instruction counts are the same.

**The translator.** `make insn` again with it in front of the interpreter (`insn -jit`): the same 859 kinds, 20,000
rounds each against the host's processor; its own code runs 196 of them (the rest, and whatever touches a page it
has no translation for, are the interpreter's as designed) and agrees every time. Then a million random stretches of 2
to 15 instructions with conditional jumps forward and back, calls and returns among them, each run by the
interpreter alone and twice with the translator: registers, flags, memory, the fault that ends the stretch (or where
it is after 700 instructions, if it loops) and the number of instructions it took are the same every time.
`make same`: micros's self tests under `-warp` by the interpreter and with the translator write the same log to the
character (the kernel's times included) and take the same 965,336,498 instructions; 97.6% of them run as translated
code, about 6,500 blocks, and the run takes 2.2 to 3.2 s where the interpreter takes 15 to 18 (300 to 430 million
instructions a second against 54 to 68). `make test JIT=1`: the whole suite passes with it, typed keys, the deliberate
fault and the program's exit status too.

**KVM.** `make nested`, which is `make test` inside a Linux guest (Ubuntu's 7.0 kernel and its KVM) on QEMU 8.2's emulated AMD
processor: micros with 4 processors passes all its self tests in microemu (memory, threads, timers, cross-processor
calls, the NVMe disk by interrupt, its file tree, pipes, fork and exec, threads and futexes across the processors,
signals, 98 Linux processes and their children, and programs that read a line, single keys and a ^C that the test
types at the serial port), reports a deliberate fault, and returns a program's exit status.

Writing it found two things in micros that QEMU's emulated processor had hidden: it programmed the local APIC's timer
before switching the APIC on, which real processors and KVM do not allow, and a test that depended on what had been
allocated before it.

## Not yet verified
- The interpreter's x87, its control transfers and its privileged instructions against a real processor: `make insn`
  runs one unprivileged instruction at a time against the processor, so those are tested only by micros and its
  programs running right. Guests other than micros. More than 4 processors.
- The translator with any microc but the revision it was written against (fa1afa0): it uses microc's internals
  (`ir.h`), which microc does not promise to keep. Its speed has only been measured on micros's self tests.
- Anything on a real machine's KVM, Intel's or AMD's. The only KVM it has met is the one above.
- Other processors starting when the host uses nested paging: QEMU's emulation of it hangs on real-mode guests (a bare
  five-instruction one too), so the nested test turns it off.
- The NVMe commands micros does not send: queue deletion, flush, get features, a PRP list that continues in a second
  page.
- The serial port at a real terminal: the tests type through a pipe.
- Speed. A command to the disk runs on the processor thread that rang the doorbell, under the one device lock.

## Next
A network card and a second kind of disk; disk commands off the processor threads; the translator's blocks joined to
each other (each still returns to a lookup before the next: joining them wants a jump between functions, which
microc's IR does not have), loops of more than one block, and vector moves translated; and micros's own hypervisor
under the same machine model, so this runs on micros and not only on Linux.

## Layout
    emu.h        one header
    main.c       the command line, the guest's memory
    boot.c       a micros kernel put in place and described: page tables, BootInfo, ACPI
    kvm.c        processors by Linux's KVM
    cpu.c        processors by our interpreter: memory, exceptions, the integer and system instructions
    vec.c        ... its vector and floating-point instructions, x87, saved state
    apic.c       ... its interrupt controllers, clock and the loop that runs the processors
    jit.c        ... the translator in front of it: guest code into microc's IR, and microc's code run
    dev.c        I/O ports: the serial port and its input, the way out
    pci.c        the PCI bus; nvme.c: the disk on it
    tests/       run.sh: the tests; insn.c: the interpreter and the translator against the host's processor;
                 same.sh: the translator against the interpreter on a run of micros; nested.sh: run.sh on KVM where
                 there is none, in a Linux guest
