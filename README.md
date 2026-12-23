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
    make desk MICROS=../micros  # micros on the desk machine: a machine in the shape of a real one (JIT=1: translated)
    make net MICROS=../micros   # micros on the network: the desk machine's card, and a script at the cable's other end
    build/microemu -machine desk -jit -smp 32 -m 4G -disk a.img -disk b.img -disk c.img -append "test poweroff" kernel.elf
    make nested MICROS=../micros  # make test's KVM half on a machine without /dev/kvm (tests/nested.sh says what it wants)

`-machine` which machine: `pc`, the small one (the default), or `desk` (below). `-m` memory (default 1G), `-smp`
processors (1), `-initrd` the tar archive micros loads programs from, `-disk` a file that becomes an NVMe disk (up to
four times; three on the desk machine), `-append` the kernel's command line, `-timeout` seconds before giving up,
`-button` the seconds of the guest's time after which the desk machine's power button is pressed, `-net PATH` a cable
for the network card (below; it also gives the small machine one). `-emulate` runs the
processors on the interpreter although there is KVM; `-jit` on the interpreter with the translator; `-warp`
(interpreter) does not wait out the guest's idle time and makes its random numbers a fixed sequence, so a run repeats
exactly; `-count` says how many instructions were run and how fast, and what the translator did. The guest's serial
port is standard output and standard input; at a terminal every key goes to the guest, ^C too, and ^A x ends the
emulator. microemu's exit status is the guest's own (what it wrote to port 0xf4; on the desk machine, which has no
such port, 0 when the guest turned the machine off and 122 when it restarted it); 124 after a timeout, 125 if the
guest died, with its registers printed, 130 after ^A x.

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
- **PCI Express:** configuration space in memory, 64-bit BARs, MSI-X; one bus on the small PC, and on the desk
  machine bridges to more, with devices of several functions, numbered and given addresses as firmware would (`pci.c`).
- **NVMe:** a controller for each `-disk`, with one namespace, a file; queues created and deleted, reads and writes
  of any length the standard's PRP lists can describe, straight between the file and the guest's pages; blocks the
  guest says it has no more use for (TRIM) are a hole in the file again (`nvme.c`). The desk machine's ask for some of
  the guest's memory, as disks without their own do (the host memory buffer), each with other limits. They have no
  need of it, but write there with every command, and look whether what they wrote is still there: a guest that uses
  memory it has lent is told so, and its disk fails.
- **Network card:** a Realtek RTL8126 (`rtl8126.c`), the desk machine's, as far as a driver needs it to be one: reset,
  the two rings of descriptors and the bit that says there is something to send, the receive filter and the gate in
  front of it, interrupts by MSI-X with their mask and status, the windows onto the MAC's and the PHY's further
  registers, the link and its speed; IP's, TCP's and UDP's checksums, done on the way out and checked on the way in, and
  TCP's data cut into segments, for a driver that asks for that (one that asks for what a card could not do is told);
  the rest of its 64 KiB of registers are kept and read back. Its cable is a Unix
  datagram socket, a frame a datagram: `-net PATH` binds PATH and sends to PATH.peer, where the other end (a script,
  another microemu's peer) is bound. Without `-net` the desk machine's card is there with its link down.
- **Leaving:** a write to port 0xf4 ends the emulator with that status.

### The desk machine
`-machine desk` is not a small PC made for an emulator but a machine in the shape of a real one: the workstation
micros is to run on first, an AMD Zen 5 desktop (a Ryzen 9 9950X on an X870E board, three NVMe disks, a Realtek
RTL8126 network card, two NVIDIA graphics cards), described from that machine's own tables and device lists. A kernel
started on it takes the ways through its start-up that it will take on the hardware, and gets no help from being a
guest. Its processors are always the interpreter's (or `-jit`).
- **The processor** (`desk.c`) calls itself what the real one does (family 26, model 68) and, like it, has no x2APIC,
  no TSC-deadline timer, no leaf that tells the counter's rate and nobody underneath to ask: the kernel has to stay
  in xAPIC mode, measure the counter against a device and time its APIC's timer. Up to 32 of them, two threads a
  core, with the APIC ids firmware gives them there (0, 2 .. 30, then 1, 3 .. 31), which are not their numbers.
  What the interpreter cannot run is not claimed: no AVX-512, no SVM. The counter still runs at 1 GHz, not 4.3.
- **Interrupt controllers:** two I/O APICs, with ids 32 and 33, the second's lines numbered from 24; local APICs that
  report AMD's version.
- **ACPI** (`boot.c`, `pc.c`): the real machine's FADT as far as there is a device behind it: the event and control
  registers at 0x800 and 0x804, the 32-bit power-management timer at 0x808, ACPI mode off at hand-over so that the
  kernel has to ask for it through port 0xb2, a power button of the fixed kind (`-button`), "off" as the value 5
  under the name `_S5_` in a DSDT that holds nothing else, the reset register; and the HPET's table.
- **Clocks** (`pc.c`): an HPET with a 32-bit counter, already running; the power-management timer; an 8254; the clock
  with a battery in CMOS memory. All tell the guest's own time. None of them interrupts yet.
- **Buses** (`desk.c`): the real machine's PCI tree, all 69 functions on buses up to 7c: root ports, the chipset's switch
  and a second switch behind it, with the three disks at 02:00.0, 0d:00.0 and 12:00.0 under their real vendors' ids
  and names, and the network card at 09:00.0. Everything else (graphics, Wi-Fi, USB, SATA) is there to be found and
  says what it is, but has no registers: a model each is the next work.
- **Firmware's name for it:** SMBIOS tables with the board and firmware version.

## Tested
**The interpreter.** `make insn`: 859 kinds of instruction (the integer ones in every operand size and addressing form,
flags, stack and string instructions, BMI and ADX, the vector moves, integer and floating-point arithmetic,
comparisons, conversions, shuffles and blends of SSE to AVX2, FMA, F16C, the string comparisons), each run 20,000
times with random registers, flags, memory, rounding mode and treatment of tiny numbers (denormals-are-zero, flush-to-zero) by the host's processor (a Xeon) and by the interpreter:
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

**The desk machine.** `make desk`: micros with 32 processors, 2 GiB and three disks, two of them filled with random
bytes. It stays in xAPIC mode, measures the counter against the HPET (999.999 MHz of the clock's 1000), starts all
32 processors by their APIC ids, turns ACPI mode on, finds the three disks behind the bridges, passes all its self
tests, leaves the two disks that are not its test disk exactly as they were, and turns the machine off itself
(status 0). Then the power button five seconds into a run, which the kernel notices and obeys, and a restart (status
122). By the interpreter and with the translator; `make same MACHINE=desk`: the same 1,567,900,111 instructions and
the same log both ways. The kernel's other ways to measure the counter, asked for by name, agree: 999.992 MHz by the
power-management timer, 1000.000 by the 8254.
**The network.** `make net`: five boots with `tests/net.py` at the other end of the cable, a machine at 192.0.2.2
that is also the gateway and the DHCP server, and that checks every frame it is sent (lengths, the IP, ICMP and UDP
checksums, who it was addressed to). With an address from the command line micros announces it, answers ARP and an
echo request, sends its console from the first line of the boot, and has its terminal program typed at through the
console's port, while a stranger's datagram, two with wrong checksums, a fragment, an echo request for another
address and a two-byte frame are ignored. With none it gets one by DHCP for eight seconds, renews it twice, reaches
a machine beyond the gateway four times and is turned off by the power button. A program of micros's then uses
sockets across the cable: 300,000 bytes by TCP to the script, which throws away every fortieth segment the first time
and sends one of its own out of turn, and wants them back changed; a datagram answered; a connection refused. Then the same with `offload=on`, where micros
leaves checksums and segments to the card. On
the small machine it faults on purpose and the panic's report arrives over the network. By the interpreter and with the translator.
It found one thing in micros, which looked for `_S5_` only where sixteen more bytes followed it and so missed it in a
table that ends there; and one here: the loop that gives the processors their turns looked at every processor's timer
before every turn, and a processor that waits for another with `pause` gives its turn up at once, so 32 processors
ran fifteen times slower than 4. It now looks only when a timer is due or was set: micros's tests on 32 processors
take 7 s with the translator where they took 38.

## Not yet verified
- The interpreter's x87, its control transfers and its privileged instructions against a real processor: `make insn`
  runs one unprivileged instruction at a time against the processor, so those are tested only by micros and its
  programs running right. Guests other than micros. More than 32 processors.
- The desk machine against the machine it is modelled on. Its tables, ids and bus numbers were taken from that
  machine's; nothing has yet been run on both and compared. What micros does not use is untested or absent: the
  HPET's comparators and the 8254 do not interrupt, the CMOS clock is read by nobody yet, the bridges' windows are
  written but nothing is routed by them, and another kernel (Linux) has not been started on it. The real machine's
  firmware may hand over with ACPI mode already on; here it is always off.
- The translator with any microc but the revision it was written against (fa1afa0): it uses microc's internals
  (`ir.h`), which microc does not promise to keep. Its speed has only been measured on micros's self tests.
- Anything on a real machine's KVM, Intel's or AMD's. The only KVM it has met is the one above.
- Other processors starting when the host uses nested paging: QEMU's emulation of it hangs on real-mode guests (a bare
  five-instruction one too), so the nested test turns it off.
- The network card against the card. Realtek publishes no description of the RTL8126: the model is what the drivers
  written for the card (Linux's r8169, read for the registers and their order, not copied) show a driver to rely on,
  and micros's driver was then written against the model, so the two agree with each other and neither has met the
  hardware. The many settings a driver gives the card at start are stored and not checked; there is no PHY beyond its
  control, status and speed registers; one queue, no statistics. How the card is asked for checksums and segments, and
  what it says of a frame that came in, is from Linux's driver as well, and so is what is refused here; IPv4 only. With KVM's
  processors the card has not run at all (`make net` uses the interpreter).
- The NVMe commands micros does not send: queue deletion, flush, get features, a PRP list that continues in a second
  page. How much memory the desk machine's disks ask for is made up: what the real ones say is not known here.
- The serial port at a real terminal: the tests type through a pipe.
- Speed. A command to the disk runs on the processor thread that rang the doorbell, under the one device lock.

## Next
A model of the desk machine's USB controllers; a cable that ends in the host's network (a tap device) and not only
in a script; a second kind of disk; timers that
interrupt; disk commands off the processor threads; the translator's blocks joined to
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
    pci.c        the PCI buses; nvme.c: the disks on them; rtl8126.c: the network card
    desk.c       the desk machine: its processor's name for itself, its APIC ids, its PCI tree, its SMBIOS
    pc.c         ... its HPET, ACPI registers and power button, 8254 and CMOS clock
    tests/       run.sh: the tests; insn.c: the interpreter and the translator against the host's processor;
                 same.sh: the translator against the interpreter on a run of micros; desk.sh: micros on the desk
                 machine; net.sh and net.py: micros on the network, and the other end of its cable; nested.sh:
                 run.sh on KVM where there is none, in a Linux guest
