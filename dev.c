/* The machine's devices, by where the guest's processor reaches them: I/O ports here (a 16550 serial port, which is the
   console, and the port a guest leaves through), memory in pci.c. The interrupt controllers are KVM's. Everything else
   reads as all ones and ignores writes, the way an empty bus does. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "emu.h"

#define COM1 0x3f8
#define EXIT_PORT 0xf4 /* a write ends the machine with that value: QEMU's isa-debug-exit, where micros expects it */

static uint8_t uart_reg[8];
static uint32_t uart(unsigned reg, bool out, uint32_t v)
{
    bool dlab = uart_reg[3] & 0x80; /* the divisor latch takes the first two registers' place */
    if (out) {
        if (reg == 0 && !dlab) {
            putchar((int)(v & 0xff));
            if ((v & 0xff) == '\n') fflush(stdout);
        } else
            uart_reg[reg] = (uint8_t)v;
        return 0;
    }
    switch (reg) {
    case 0: return 0;                       /* nothing received */
    case 1: return dlab ? 0 : uart_reg[1];
    case 2: return 0xc1;                    /* no interrupt pending, FIFOs on */
    case 5: return 0x60;                    /* the transmitter is always ready */
    case 6: return 0xb0;                    /* carrier, data set ready, clear to send */
    default: return uart_reg[reg];          /* line control, modem control, scratch: as written */
    }
}

void guest_exit(int code)
{
    fflush(stdout);
    exit(code);
}
void io_port(uint16_t port, bool out, int size, void *data)
{
    uint32_t v = 0;
    if (out) memcpy(&v, data, (size_t)size);
    if (port >= COM1 && port < COM1 + 8)
        v = uart(port - COM1, out, v);
    else if (port == EXIT_PORT && out)
        guest_exit((int)(v & 0xff));
    else
        v = ~0u;
    if (!out) memcpy(data, &v, (size_t)size);
}
void io_mmio(uint64_t addr, bool write, int size, void *data)
{
    if (!pci_mmio(addr, write, size, data) && !write) memset(data, 0xff, (size_t)size);
}
