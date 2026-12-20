/* The machine's devices, by where the guest's processor reaches them: I/O ports here (a 16550 serial port, which is the
   console, and the port a guest leaves the small PC through), the desk machine's further ones in pc.c, memory in pci.c.
   The interrupt controllers are KVM's or apic.c's. Everything else reads as all ones and ignores writes, the way an
   empty bus does. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include "emu.h"

#define COM1 0x3f8
#define COM1_IRQ 4
#define EXIT_PORT 0xf4 /* a write ends the machine with that value: QEMU's isa-debug-exit, where micros expects it */

pthread_mutex_t dev_lock = PTHREAD_MUTEX_INITIALIZER;

/* The serial port: what the guest sends goes to standard output, and standard input is what it receives. */
static uint8_t uart_reg[8];
static uint8_t rx[256]; /* received and not yet read by the guest */
static unsigned rx_head, rx_n;
static bool uart_irq;
static void uart_line(void) /* the interrupt line follows "a byte is waiting", if the guest asked for that */
{
    bool now = rx_n && (uart_reg[1] & 1) && (uart_reg[4] & 8); /* OUT2 gates the line on a PC */
    if (now != uart_irq) irq_line(COM1_IRQ, uart_irq = now);
}
static uint32_t uart(unsigned reg, bool out, uint32_t v)
{
    bool dlab = uart_reg[3] & 0x80; /* the divisor latch takes the first two registers' place */
    if (out) {
        if (reg == 0 && !dlab) {
            putchar((int)(v & 0xff));
            if ((v & 0xff) == '\n' || (uart_reg[1] & 1)) fflush(stdout); /* a guest that listens may be prompting: no waiting for the line's end */
        } else if (reg == 2) {
            if (v & 2) rx_n = 0; /* FIFO control: clear what was received */
        } else
            uart_reg[reg] = (uint8_t)v;
        uart_line();
        return 0;
    }
    switch (reg) {
    case 0:
        if (dlab || !rx_n) return 0;
        v = rx[rx_head];
        rx_head = (rx_head + 1) % sizeof rx, rx_n--;
        uart_line();
        return v;
    case 1: return dlab ? 0 : uart_reg[1];
    case 2: return uart_irq ? 0xc4 : 0xc1;  /* received data, or no interrupt pending; FIFOs on */
    case 5: return 0x60 | (rx_n ? 1 : 0);   /* the transmitter is always ready */
    case 6: return 0xb0;                    /* carrier, data set ready, clear to send */
    default: return uart_reg[reg];          /* line control, modem control, scratch: as written */
    }
}

/* Standard input. A terminal is switched to hand over every key as it is typed, ^C included: those are the guest's.
   The way out is ^A x, as in QEMU (^A ^A is a ^A for the guest). */
static struct termios term_was;
static bool term_changed;
void term_restore(void)
{
    if (term_changed) tcsetattr(0, TCSANOW, &term_was);
}
static void *uart_input(void *)
{
    uint8_t buf[64];
    bool escape = false;
    for (;;) {
        ssize_t n = read(0, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return nullptr; /* the end of the input: the guest just hears no more */
        pthread_mutex_lock(&dev_lock);
        for (ssize_t i = 0; i < n; i++) {
            if (term_changed && !escape && buf[i] == 1) {
                escape = true;
                continue;
            }
            if (escape && (buf[i] == 'x' || buf[i] == 'X')) guest_exit(130);
            escape = false;
            while (rx_n == sizeof rx) { /* the guest is not reading: wait for it */
                pthread_mutex_unlock(&dev_lock);
                usleep(1000);
                pthread_mutex_lock(&dev_lock);
            }
            rx[(rx_head + rx_n++) % sizeof rx] = buf[i];
            uart_line();
        }
        pthread_mutex_unlock(&dev_lock);
    }
}
void uart_init(void)
{
    struct termios t;
    if (!tcgetattr(0, &t)) {
        term_was = t;
        t.c_iflag &= ~(tcflag_t)(ICRNL | INLCR | IGNCR | IXON | ISTRIP);
        t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
        t.c_cc[VMIN] = 1, t.c_cc[VTIME] = 0;
        term_changed = !tcsetattr(0, TCSANOW, &t);
        atexit(term_restore);
    }
    pthread_t th;
    if (pthread_create(&th, nullptr, uart_input, nullptr)) die("no thread for the serial port's input");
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
    else if (pc_port(port, out, size, &v)) {
    } else if (port == EXIT_PORT && out && !opts.desk) /* (a real machine has nothing there) */
        guest_exit((int)(v & 0xff));
    else
        v = ~0u;
    if (!out) memcpy(data, &v, (size_t)size);
}
void io_mmio(uint64_t addr, bool write, int size, void *data)
{
    if (!pci_mmio(addr, write, size, data) && !pc_mmio(addr, write, size, data) && !write) memset(data, 0xff, (size_t)size);
}
