/* Runs a compiled Arduino Nano firmware.elf in simavr, with PCF8574 character displays
 * on the I2C bus. Commands on stdin, one reply line each on stdout:
 *   W <text>   send the text and a line feed at 115200 baud
 *   R <ms>     run, then print what the board sent ('|' for a line end)
 *   L <n>      the four rows of display n in hex (a 16x2 display uses the first 16 of two)
 *   S          lowest stack pointer so far
 *   M <addr> <n>   n bytes of RAM in hex
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <simavr/sim_avr.h>
#include <simavr/sim_elf.h>
#include <simavr/sim_io.h>
#include <simavr/avr_uart.h>
#include <simavr/avr_twi.h>

#define BYTE_CYCLES (16000000 / 11520)
typedef struct { int addr, latch, mode8, half, high, ac, cg; unsigned char dd[128]; } lcd_t;

static avr_t *avr;
static lcd_t lcd[4], *sel;
static int lcds, lowest = 0xffff, out_n, in_n, in_i;
static char out[60000], in[4000];
static avr_cycle_count_t next_byte;
static avr_irq_t *twi_in, *uart_in;

static void lcd_write(lcd_t *l, int v, int rs) {
  if (rs) { if (l->cg) return; l->dd[l->ac & 127] = v; l->ac++; }
  else if (v & 0x80) { l->ac = v & 127; l->cg = 0; }
  else if (v & 0x40) l->cg = 1;
  else if (v & 0x20) l->mode8 = !!(v & 0x10);
  else if (v == 1) { memset(l->dd, ' ', 128); l->ac = l->cg = 0; }
}

static void lcd_port(lcd_t *l, int v) {
  if ((l->latch & 4) && !(v & 4)) {          /* falling enable */
    int nib = l->latch >> 4, rs = l->latch & 1;
    if (l->mode8) { lcd_write(l, nib << 4, rs); l->half = 0; }
    else if (!l->half) { l->high = nib; l->half = 1; }
    else { l->half = 0; lcd_write(l, l->high << 4 | nib, rs); }
  }
  l->latch = v;
}

static void on_twi(avr_irq_t *irq, uint32_t value, void *param) {
  avr_twi_msg_irq_t m = { .u.v = value };
  if (m.u.twi.msg & (TWI_COND_STOP | TWI_COND_START)) sel = NULL;
  if (m.u.twi.msg & TWI_COND_START)
    for (int i = 0; i < lcds; i++) if (lcd[i].addr == m.u.twi.addr >> 1) {
      sel = &lcd[i];
      avr_raise_irq(twi_in, avr_twi_irq_msg(TWI_COND_ACK, m.u.twi.addr, 1));
    }
  if (sel && (m.u.twi.msg & TWI_COND_WRITE)) {
    lcd_port(sel, m.u.twi.data);
    avr_raise_irq(twi_in, avr_twi_irq_msg(TWI_COND_ACK, m.u.twi.addr, 1));
  }
}

static void on_uart(avr_irq_t *irq, uint32_t v, void *param) {
  if (v == '\r' || out_n >= (int)sizeof out - 1) return;
  out[out_n++] = v == '\n' ? '|' : (char)v;
}

int main(int argc, char **argv) {
  if (argc < 4) return 2;                    /* elf, mcu, comma separated addresses */
  setvbuf(stdout, NULL, _IOLBF, 0);
  elf_firmware_t f = {0};
  if (elf_read_firmware(argv[1], &f)) return 2;
  avr = avr_make_mcu_by_name(argv[2]);
  if (!avr) return 2;
  avr_init(avr);
  avr->log = 0;
  avr_load_firmware(avr, &f);
  avr->frequency = 16000000;
  for (char *s = strtok(argv[3], ","); s && lcds < 4; s = strtok(NULL, ",")) {
    lcd[lcds].addr = strtol(s, 0, 16); lcd[lcds].mode8 = 1;
    memset(lcd[lcds++].dd, '#', 128);        /* power-up contents are not blank */
  }
  twi_in = avr_io_getirq(avr, AVR_IOCTL_TWI_GETIRQ(0), TWI_IRQ_INPUT);
  avr_irq_register_notify(avr_io_getirq(avr, AVR_IOCTL_TWI_GETIRQ(0), TWI_IRQ_OUTPUT), on_twi, NULL);
  uint32_t flags = 0;
  avr_ioctl(avr, AVR_IOCTL_UART_GET_FLAGS('0'), &flags);
  flags &= ~AVR_UART_FLAG_STDIO;
  avr_ioctl(avr, AVR_IOCTL_UART_SET_FLAGS('0'), &flags);
  uart_in = avr_io_getirq(avr, AVR_IOCTL_UART_GETIRQ('0'), UART_IRQ_INPUT);
  avr_irq_register_notify(avr_io_getirq(avr, AVR_IOCTL_UART_GETIRQ('0'), UART_IRQ_OUTPUT), on_uart, NULL);
  static char line[4000];
  while (fgets(line, sizeof line, stdin)) {
    char *a = line + 1;
    if (*line == 'W') {
      if (in_i == in_n) in_i = in_n = 0;
      for (a++; *a && in_n < (int)sizeof in; a++) in[in_n++] = *a;
      puts("ok");
    } else if (*line == 'R') {
      avr_cycle_count_t end = avr->cycle + (avr_cycle_count_t)(atof(a) * 16000);
      while (avr->cycle < end) {
        int state = avr_run(avr);
        if (state == cpu_Done || state == cpu_Crashed) { puts("CRASH"); return 3; }
        int sp = avr->data[R_SPL] | avr->data[R_SPH] << 8;
        if (sp > 0x100 && sp < lowest) lowest = sp;
        if (in_i < in_n && avr->cycle >= next_byte) {
          avr_raise_irq(uart_in, (unsigned char)in[in_i++]);
          next_byte = avr->cycle + BYTE_CYCLES;
        }
      }
      out[out_n] = 0; puts(out); out_n = 0;
    } else if (*line == 'L') {
      static const int start[4] = { 0, 64, 20, 84 };
      for (int r = 0; r < 4; r++) for (int c = 0; c < 20; c++) printf("%02x", lcd[atoi(a) & 3].dd[start[r] + c]);
      puts("");
    } else if (*line == 'S') printf("%d\n", lowest);
    else if (*line == 'M') {
      unsigned addr, n; sscanf(a, "%x %u", &addr, &n);
      while (n--) printf("%02x", avr->data[addr++]);
      puts("");
    }
  }
  return 0;
}
