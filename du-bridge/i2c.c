/* i2c.c - TWI0 on PA0/PA1 (ALT3, the only DU14 mapping) plus the control
 * protocol spoken on CDC port 2.
 *
 * Frame from host:  A5 cmd len payload... ck   (ck = XOR of cmd,len,payload)
 * Frame to host:    5A cmd status len payload... ck
 * Async event:      5A 21 evtype len payload... ck
 *
 * Commands:
 *   01 PING                       -> status 0, payload "DUB1"
 *   02 INFO                       -> version/caps string
 *   10 I2C_XFER  [addr wlen rlen wdata...] -> status, read data
 *   11 I2C_SCAN                   -> 16-byte presence bitmap (addr 0..127)
 *   12 I2C_SPEED [khz_lo khz_hi]  -> status
 *   20 SLAVE_CFG [addr]           -> addr=0 disables; else enable client
 *   22 SLAVE_RESP[data...]        -> preload response buffer for reads
 *   30 VSENSE                     -> [mv_lo mv_hi] from AIN7 (PD7)
 *   31 LED [0|1]                  -> manual LED override for identify
 *
 * Master transactions are blocking with ms timeouts: host-paced, no
 * concurrency requirement, and TWI clock stretching is handled by the
 * peripheral while we wait on flags.
 */
#include <avr/io.h>
#include <string.h>
#include "board.h"
#include "usb.h"
#include "cfg.h"
#include <avr/pgmspace.h>
#include "i2c.h"
#include "uart.h"

extern volatile uint16_t ms_ticks;   /* from main.c */
extern uint16_t boot_count;
extern uint8_t  rst_flags;
extern uint16_t cdc_rx_count[], cdc_tx_count[];
extern volatile uint16_t usart_rx_count[], usart_tx_count[];
extern volatile uint8_t uart_activity;

#define TMO_MS 50

static uint8_t slave_addr;           /* 7-bit, 0 = disabled */
static uint8_t slave_resp[32];
static uint8_t slave_resp_len, slave_resp_pos;
static uint8_t slave_evbuf[34];
static uint8_t slave_evlen;

/* ---- master ------------------------------------------------------------ */
static void twi_master_init(uint16_t khz)
{
    TWI0.MCTRLA = 0;
    if (khz == 0) khz = 100;
    if (khz > 400) khz = 400;
    uint32_t baud = (F_CPU / (2000UL * khz));
    baud = baud > 5 ? baud - 5 : 1;             /* minus rise-time fudge */
    TWI0.MBAUD  = (uint8_t)baud;
    TWI0.MCTRLA = TWI_ENABLE_bm;
    TWI0.MSTATUS = TWI_BUSSTATE_IDLE_gc;
}

static bool wait_flag(uint8_t mask)
{
    uint16_t t0 = ms_ticks;
    while (!(TWI0.MSTATUS & mask))
        if ((uint16_t)(ms_ticks - t0) > TMO_MS) return false;
    return true;
}

/* returns protocol status: 0 ok, 1 addr NAK, 2 data NAK, 3 arb/bus, 4 timeout */
static uint8_t twi_xfer(uint8_t addr, const uint8_t *wr, uint8_t wlen,
                        uint8_t *rd, uint8_t rlen)
{
    if (wlen == 0 && rlen == 0) {
        /* v0.24: address-only probe.  Previously this fell through both
         * phase guards and returned success WITHOUT touching the bus -
         * scan reported every address present regardless of hardware. */
        TWI0.MADDR = (uint8_t)(addr << 1);
        if (!wait_flag(TWI_WIF_bm)) goto tmo;
        if (TWI0.MSTATUS & (TWI_ARBLOST_bm | TWI_BUSERR_bm)) goto berr;
        uint8_t nak = (TWI0.MSTATUS & TWI_RXACK_bm) ? 1 : 0;
        TWI0.MCTRLB = TWI_MCMD_STOP_gc;
        return nak;
    }
    if (wlen) {
        TWI0.MADDR = (uint8_t)(addr << 1);
        if (!wait_flag(TWI_WIF_bm)) goto tmo;
        if (TWI0.MSTATUS & (TWI_ARBLOST_bm | TWI_BUSERR_bm)) goto berr;
        if (TWI0.MSTATUS & TWI_RXACK_bm) { TWI0.MCTRLB = TWI_MCMD_STOP_gc; return 1; }
        for (uint8_t i = 0; i < wlen; i++) {
            TWI0.MDATA = wr[i];
            if (!wait_flag(TWI_WIF_bm)) goto tmo;
            if (TWI0.MSTATUS & (TWI_ARBLOST_bm | TWI_BUSERR_bm)) goto berr;
            if (TWI0.MSTATUS & TWI_RXACK_bm) { TWI0.MCTRLB = TWI_MCMD_STOP_gc; return 2; }
        }
        if (!rlen) { TWI0.MCTRLB = TWI_MCMD_STOP_gc; return 0; }
    }
    if (rlen) {
        TWI0.MADDR = (uint8_t)((addr << 1) | 1);   /* (re)start + read */
        if (!wait_flag(TWI_RIF_bm | TWI_WIF_bm)) goto tmo;
        if (TWI0.MSTATUS & (TWI_ARBLOST_bm | TWI_BUSERR_bm)) goto berr;
        if ((TWI0.MSTATUS & TWI_WIF_bm) && (TWI0.MSTATUS & TWI_RXACK_bm)) {
            TWI0.MCTRLB = TWI_MCMD_STOP_gc; return 1;
        }
        for (uint8_t i = 0; i < rlen; i++) {
            if (!wait_flag(TWI_RIF_bm)) goto tmo;
            rd[i] = TWI0.MDATA;                    /* smart mode off: manual */
            if (i + 1 < rlen)
                TWI0.MCTRLB = TWI_MCMD_RECVTRANS_gc;            /* ACK, next */
            else
                TWI0.MCTRLB = TWI_ACKACT_bm | TWI_MCMD_STOP_gc; /* NACK+STOP */
        }
    }
    return 0;
berr:
    TWI0.MSTATUS = TWI_ARBLOST_bm | TWI_BUSERR_bm;
    TWI0.MSTATUS = TWI_BUSSTATE_IDLE_gc;
    return 3;
tmo:
    TWI0.MCTRLB = TWI_MCMD_STOP_gc;
    TWI0.MSTATUS = TWI_BUSSTATE_IDLE_gc;
    return 4;
}

/* ---- slave (polled) ---------------------------------------------------- */
static void twi_slave_apply(void)
{
    if (slave_addr) {
        TWI0.SADDR  = (uint8_t)(slave_addr << 1);
        TWI0.SCTRLA = TWI_ENABLE_bm;               /* dual-role w/ master */
    } else {
        TWI0.SCTRLA = 0;
    }
}

static void slave_task(void);

/* ---- control protocol -------------------------------------------------- */
static uint8_t rxbuf[80], rxlen;
/* CTL port dual mode: first byte after DTR-rise routes.  0xA5 = binary
 * (classic protocol, silent).  Printable/CR = human console with echo. */
static uint8_t ctl_mode;            /* 0 unknown, 1 binary, 2 human */
static uint8_t prev_dtr;
static uint8_t banner_pending, banner_shown;
static uint16_t banner_due;          /* ms_ticks at which to emit */
static char    line[48]; static uint8_t line_n;
static uint8_t txq[640]; static uint16_t txq_len, txq_pos;

static void hq(const char *s)          /* queue raw text to host */
{
    uint16_t i = txq_len;
    while (*s && i < sizeof txq) txq[i++] = (uint8_t)*s++;
    txq_len = i;
}
/* Flash-resident text streams: if a PROGMEM string doesn't fit in the
 * queue, the remainder is parked in stream_p and i2c_task's drain copies
 * more as space frees.  So `help` (and any future long output) can grow
 * without touching txq's size - do NOT enlarge txq for text; only one
 * such string may be in flight at a time (fine for line-based commands). */
static const char *stream_p;
static void hq_P(const char *s)        /* queue text from flash */
{
    uint16_t i = txq_len; char c;
    while ((c = (char)pgm_read_byte(s)) && i < sizeof txq) { txq[i++] = (uint8_t)c; s++; }
    txq_len = i;
    if (c) stream_p = s;               /* didn't fit: continue later */
}
static void stream_continue(void)
{
    if (!stream_p || txq_len) return;  /* only into an empty queue */
    txq_pos = 0;
    uint16_t i = 0; char c;
    while ((c = (char)pgm_read_byte(stream_p)) && i < sizeof txq) { txq[i++] = (uint8_t)c; stream_p++; }
    txq_len = i;
    if (!c) stream_p = 0;
}
#define HQ(lit) hq_P(PSTR(lit))
static void hq_hex(uint8_t v)
{
    const char h[] = "0123456789abcdef";
    char b[3] = { h[v >> 4], h[v & 15], 0 };
    hq(b);
}
static void hq_u16(uint16_t v)
{
    char b[6]; uint8_t i = 5; b[5] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v && i);
    hq(&b[i]);
}
static const char *led_mode_str(void)
{
    extern volatile uint8_t led_mode;
    return led_mode == 1 ? "on" : led_mode == 2 ? "off" : led_mode == 3 ? "pps" : "auto";
}
static int8_t cur_tune(void)
{ return (int8_t)((CLKCTRL.OSCHFTUNE & CLKCTRL_TUNE_gm) << 1) / 2; }
static uint8_t cur_autotune(void) { return (CLKCTRL.OSCHFCTRLA & 0x02) ? 1 : 0; }
static uint8_t save_all(const char *name)
{
    extern volatile uint8_t led_mode;
    return cfg_save(name, cfg_mode(), cur_tune(), led_mode, cur_autotune());
}
static void hq_s8(int8_t v)
{ if (v < 0) { HQ("-"); v = (int8_t)-v; } hq_u16((uint16_t)v); }
static void hq_ppm(uint32_t period)
{
    int32_t d = (int32_t)period - 24000000L;
    int32_t ppm = d / 24;
    if (ppm < 0) { HQ("-"); ppm = -ppm; } else HQ("+");
    hq_u16((uint16_t)ppm); HQ("ppm");
}
static void banner(void)
{
    char id[8]; cfg_default_id(id);
    HQ("\r\ndu-bridge v0.39  name=");
    hq(cfg_name() ? cfg_name() : "(none)");
    HQ("  id="); hq(id);
    HQ("  port5="); hq(uart_is_updi_mode() ? "updi" : "uart2");
    HQ("\r\ntune="); hq_s8(cur_tune()); HQ(" (saved "); hq_s8(cfg_tune()); HQ(")");
    HQ("  autotune="); if (cur_autotune()) HQ("on"); else HQ("off");
    HQ(" st="); hq_u16(CLKCTRL.OSCHFSTATUS & 3);
    HQ(" (saved "); if (cfg_autotune()) HQ("on"); else HQ("off"); HQ(")");
    HQ("  led="); hq(led_mode_str());
    HQ("\r\ntopo: pc3="); hq_u16(cfg_pc3_role()); HQ(" rst="); hq_u16(cfg_rst_role());
    HQ(" twi="); if (cfg_twi_addr()) { HQ("0x"); hq_hex(cfg_twi_addr()); } else HQ("off");
    HQ(" synth-break="); if (synth_break_enabled) HQ("on"); else HQ("off");
    HQ("\r\ntype '?' for help, or send 0xA5-framed binary\r\n> ");
}


static void reply(uint8_t cmd, uint8_t status, const uint8_t *p, uint8_t n)
{
    if ((uint16_t)n + 5u > sizeof txq) return;
    uint8_t ck = 0, i = 0;
    txq[i++] = 0x5A; txq[i++] = cmd; txq[i++] = status; txq[i++] = n;
    ck = cmd ^ status ^ n;
    for (uint8_t k = 0; k < n; k++) { txq[i++] = p[k]; ck ^= p[k]; }
    txq[i++] = ck;
    txq_len = i; txq_pos = 0;
}

static void handle_cmd(uint8_t cmd, const uint8_t *pl, uint8_t n)
{
    switch (cmd) {
    case 0x01: reply(cmd, 0, (const uint8_t *)"DUB1", 4); break;
    case 0x02: { static const char v[] = "du-bridge v0.39";
        reply(cmd, 0, (const uint8_t *)v, (uint8_t)(sizeof v - 1)); break; }
    case 0x03: { /* STATS: boot_count, rstfr, cdc rx/tx x3, usart rx/tx x2 */
        uint8_t p[23]; uint8_t i = 0;
        p[i++] = (uint8_t)boot_count; p[i++] = (uint8_t)(boot_count >> 8);
        p[i++] = rst_flags;
        for (uint8_t k = 0; k < 3; k++) {
            p[i++] = (uint8_t)cdc_rx_count[k]; p[i++] = (uint8_t)(cdc_rx_count[k] >> 8);
        }
        for (uint8_t k = 0; k < 3; k++) {
            p[i++] = (uint8_t)cdc_tx_count[k]; p[i++] = (uint8_t)(cdc_tx_count[k] >> 8);
        }
        for (uint8_t k = 0; k < 2; k++) {
            p[i++] = (uint8_t)usart_rx_count[k]; p[i++] = (uint8_t)(usart_rx_count[k] >> 8);
        }
        for (uint8_t k = 0; k < 2; k++) {
            p[i++] = (uint8_t)usart_tx_count[k]; p[i++] = (uint8_t)(usart_tx_count[k] >> 8);
        }
        reply(cmd, 0, p, i);
        break; }
    case 0x10: {
        if (n < 3) { reply(cmd, 0xFE, 0, 0); break; }
        uint8_t addr = pl[0] & 0x7F, wlen = pl[1], rlen = pl[2];
        if (wlen > n - 3 || rlen > 64) { reply(cmd, 0xFE, 0, 0); break; }
        uint8_t rd[64];
        uint8_t st = twi_xfer(addr, pl + 3, wlen, rd, rlen);
        reply(cmd, st, rd, st == 0 ? rlen : 0);
        break; }
    case 0x11: {
        uint8_t map[16]; memset(map, 0, 16);
        for (uint8_t a = 0x08; a < 0x78; a++)
            if (twi_xfer(a, 0, 0, 0, 0) == 0)   /* wlen=rlen=0: addr probe */
                map[a >> 3] |= (uint8_t)(1 << (a & 7));
        reply(cmd, 0, map, 16);
        break; }
    case 0x12:
        if (n < 2) { reply(cmd, 0xFE, 0, 0); break; }
        twi_master_init((uint16_t)(pl[0] | (pl[1] << 8)));
        reply(cmd, 0, 0, 0); break;
    case 0x04: { /* REGDUMP: live peripheral registers */
        uint8_t p[19];
        p[0]  = PORTMUX.USARTROUTEA;
        p[1]  = USART0.CTRLA;  p[2] = USART0.CTRLB;  p[3] = USART0.CTRLC;
        p[4]  = (uint8_t)USART0.BAUD; p[5] = (uint8_t)(USART0.BAUD >> 8);
        p[6]  = USART0.STATUS;
        p[7]  = PORTD.DIR;     p[8] = PORTD.OUT;     p[9] = PORTD.IN;
        p[10] = PORTD.PIN5CTRL;
        p[11] = USART1.CTRLA;  p[12] = USART1.CTRLB;
        p[13] = PORTMUX.TWIROUTEA;
        p[14] = USART1.CTRLC;
        p[15] = (uint8_t)USART1.BAUD; p[16] = (uint8_t)(USART1.BAUD >> 8);
        p[17] = PORTA.IN;      /* bit0=SDA bit1=SCL idle levels */
        p[18] = PORTA.DIR;
        reply(cmd, 0, p, 19);
        break; }
    case 0x05: { /* CORRUPTION PROBE: canaries + VPORT mirrors + line coding */
        uint8_t p[19];
        p[0] = GPR_GPR0; p[1] = GPR_GPR1; p[2] = GPR_GPR2; p[3] = GPR_GPR3;
        p[4] = VPORTA.DIR; p[5] = VPORTC.DIR; p[6] = VPORTF.DIR; p[7] = VPORTD.DIR;
        p[8] = VPORTD.OUT;
        const uint8_t *lc = (const uint8_t *)&cdc_line[0];
        for (uint8_t k = 0; k < 7; k++) p[9 + k] = lc[k];   /* raw UART coding */
        p[16] = (uint8_t)USB0.EPPTR; p[17] = (uint8_t)(USB0.EPPTR >> 8);
        p[18] = USB0.ADDR;
        reply(cmd, 0, p, 19);
        break; }
    case 0x06: { /* EP0 trace dump [which_half]: 32 entries per half */
        extern uint8_t ep0_trace[256]; extern uint8_t ep0_trace_n;
        uint8_t half = n >= 1 ? (pl[0] & 1) : 0;
        uint8_t p[129];
        p[0] = ep0_trace_n;
        for (uint8_t k = 0; k < 128; k++) p[1 + k] = ep0_trace[(uint16_t)half * 128 + k];
        reply(cmd, 0, p, 129);
        break; }
    case 0x07: { /* EP0BUF: 16 bytes of the (shared) EP0 buffer */
        extern uint8_t *usb_ep0_out_buf(void);
        reply(cmd, 0, usb_ep0_out_buf(), 16);
        break; }
    case 0x44: { /* UPDI_BREAK [ms_lo ms_hi]: firmware-native break */
        if (n < 2) { reply(cmd, 0xFE, 0, 0); break; }
        cdc_on_break(2, (uint16_t)(pl[0] | (pl[1] << 8)));
        reply(cmd, 0, 0, 0);
        break; }
    case 0x43: { /* UART_MODE [cdc_port][flags] - see uart_set_mode */
        if (n < 2 || (pl[0] != 0 && pl[0] != 2)) { reply(cmd, 0xFE, 0, 0); break; }
        uart_set_mode(pl[0], pl[1]);
        reply(cmd, 0, 0, 0);
        break; }
    case 0x50: { /* PINTEST: PD4 driven low/high, PD5 sampled */
        uint8_t p[2];
        uart_pintest(p);
        reply(cmd, 0, p, 2);
        break; }
    case 0x40: { /* UART_TX [cdc_port][data...] -> status, [accepted] */
        if (n < 1) { reply(cmd, 0xFE, 0, 0); break; }
        uint8_t port = pl[0];
        if (port != 0 && port != 2) { reply(cmd, 0xFE, 0, 0); break; }
        uint8_t acc = uart_tunnel_write(port, pl + 1, (uint8_t)(n - 1));
        reply(cmd, 0, &acc, 1);
        break; }
    case 0x41: { /* UART_RX [cdc_port][maxlen] -> data */
        if (n < 2) { reply(cmd, 0xFE, 0, 0); break; }
        uint8_t port = pl[0], want = pl[1] > 64 ? 64 : pl[1];
        if (port != 0 && port != 2) { reply(cmd, 0xFE, 0, 0); break; }
        uint8_t d[64];
        uint8_t got = uart_tunnel_read(port, d, want);
        reply(cmd, 0, d, got);
        break; }
    case 0x42: { /* UART_STATUS [cdc_port] -> [rx_avail, tx_free, dtr_mask] */
        if (n < 1) { reply(cmd, 0xFE, 0, 0); break; }
        uint8_t port = pl[0], p[3];
        if (port != 0 && port != 2) { reply(cmd, 0xFE, 0, 0); break; }
        uart_tunnel_status(port, &p[0], &p[1]);
        p[2] = cdc_dtr;
        reply(cmd, 0, p, 3);
        break; }
    case 0x20:
        slave_addr = n ? (pl[0] & 0x7F) : 0;
        twi_slave_apply();
        reply(cmd, 0, 0, 0); break;
    case 0x22:
        slave_resp_len = n > sizeof slave_resp ? sizeof slave_resp : n;
        memcpy(slave_resp, pl, slave_resp_len);
        slave_resp_pos = 0;
        reply(cmd, 0, 0, 0); break;
    case 0x30: {
        uint16_t mv = vsense_read_mv();
        uint8_t p[2] = { (uint8_t)mv, (uint8_t)(mv >> 8) };
        reply(cmd, 0, p, 2); break; }
    case 0x32: { /* PPS: [count16][last32][mean32][min32][max32][n16] */
        extern volatile uint32_t pps_period, pps_min, pps_max; extern volatile int32_t pps_dev_sum;
        extern volatile uint16_t pps_count, pps_n;
        uint16_t nn = pps_n;
        uint32_t vals[4] = { pps_period, nn ? (uint32_t)(24000000L + pps_dev_sum / (int32_t)nn) : 0, pps_min, pps_max };
        uint8_t o[20]; o[0] = (uint8_t)pps_count; o[1] = (uint8_t)(pps_count >> 8);
        for (uint8_t k = 0; k < 4; k++) for (uint8_t b = 0; b < 4; b++) o[2 + k*4 + b] = (uint8_t)(vals[k] >> (8*b));
        o[18] = (uint8_t)nn; o[19] = (uint8_t)(nn >> 8);
        reply(cmd, 0, o, 20); break; }
    case 0x36: { /* UPTIME ms32 */
        extern volatile uint32_t uptime_ms; uint32_t u = uptime_ms; uint8_t o[4];
        for (uint8_t b = 0; b < 4; b++) o[b] = (uint8_t)(u >> (8*b));
        reply(cmd, 0, o, 4); break; }
    case 0x33: { /* MODE [0=updi 1=uart2] -> persisted */
        if (n < 1) { reply(cmd, 0xFE, 0, 0); break; }
        uart_set_updi_mode(pl[0] == 0);
        reply(cmd, cfg_save(cfg_name() ? cfg_name() : "", pl[0] ? 1 : 0, cfg_tune(), cfg_led(), cfg_autotune()), 0, 0); break; }
    case 0x35: { /* TUNE [int8 -64..63] -> OSCHFTUNE (volatile) */
        if (n < 1) { reply(cmd, 0xFE, 0, 0); break; }
        { uint8_t tv = pl[0] & CLKCTRL_TUNE_gm; CPU_CCP = CCP_IOREG_gc; CLKCTRL.OSCHFTUNE = tv; }
        { extern void pps_reset_stats(void); pps_reset_stats(); }
        reply(cmd, 0, 0, 0); break; }
    case 0x34: { /* ID: default id (7) + sigrow hex (32) */
        char id[8], full[33]; cfg_default_id(id); cfg_sigrow_hex(full);
        uint8_t o[40]; memcpy(o, id, 7); memcpy(o + 7, full, 32);
        reply(cmd, 0, o, 39); break; }
    case 0x31: { /* LED mode: 0 auto, 1 on, 2 off, 3 release (PPS display) */
        extern volatile uint8_t led_mode;
        uint8_t m = n ? pl[0] : 0;
        led_mode = m;
        switch (m) {
        case 1: PORTC.DIRSET = PIN3_bm; led_on();  break;
        case 2: PORTC.DIRSET = PIN3_bm; led_off(); break;
        case 3: { extern void pps_enable(uint8_t);
                  PORTC.DIRCLR = PIN3_bm; pps_enable(1); break; }
        default: led_mode = 0; PORTC.DIRSET = PIN3_bm; led_off(); break;
        }
        reply(cmd, 0, 0, 0); break; }
    default:
        reply(cmd, 0xFF, 0, 0);
    }
}

static void parse_bytes(const uint8_t *b, uint8_t n)
{
    for (uint8_t i = 0; i < n; i++) {
        uint8_t c = b[i];
        if (rxlen == 0) { if (c == 0xA5) rxbuf[rxlen++] = c; continue; }
        if (rxlen < sizeof rxbuf) rxbuf[rxlen++] = c;
        else { rxlen = 0; continue; }
        if (rxlen >= 3) {
            uint8_t plen = rxbuf[2];
            if (plen > 72) { rxlen = 0; continue; }
            if (rxlen == (uint8_t)(plen + 4)) {          /* full frame */
                uint8_t ck = 0;
                for (uint8_t k = 1; k < rxlen - 1; k++) ck ^= rxbuf[k];
                if (ck == rxbuf[rxlen - 1])
                    handle_cmd(rxbuf[1], &rxbuf[3], plen);
                rxlen = 0;
            }
        }
    }
}

/* ---- human console ------------------------------------------------------ */
static uint8_t hexnib(char c)
{
    if (c >= '0' && c <= '9') return (uint8_t)(c - '0');
    if (c >= 'a' && c <= 'f') return (uint8_t)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (uint8_t)(c - 'A' + 10);
    return 0xFF;
}

static void run_line(void)
{
    char *t = line;
    while (*t == ' ') t++;
    if (!*t) { HQ("> "); return; }

    if (!strncmp(t, "help", 4) || t[0] == '?') {
        HQ("commands:\r\n"
           "  help | ?                    this text\r\n"
           "  info                        version + name banner\r\n"
           "  scan                        i2c bus scan\r\n"
           "  xfer <ad> [w <hex..>] [r <n>]  i2c transaction\r\n"
           "  led auto|on|off|pps         status led mode\r\n"
           "  stats                       counters\r\n"
           "  name <s>  |  name -         set / clear usb serial name\r\n"
           "  id                          default id + full sigrow serial\r\n"
           "  mode updi|uart2             port 5 personality (persisted)\r\n"
           "  pps                         PPS period / ppm (needs led pps)\r\n"
           "  pps clear                   reset pps statistics\r\n"
           "  tune <n>                    OSCHFTUNE (volatile until save)\r\n"
           "  autotune on|off             USB SOF-referenced trim\r\n"
           "  save                        persist mode/tune/led/autotune\r\n"
           "  topo [pc3|rst|twi|synth ..] hardware topology (see topo)\r\n"
           "> ");
    } else if (!strncmp(t, "info", 4)) {
        banner();
    } else if (!strncmp(t, "scan", 4)) {
        uint8_t found = 0;
        for (uint8_t a = 0x08; a < 0x78; a++)
            if (twi_xfer(a, 0, 0, 0, 0) == 0) {
                HQ(" 0x"); hq_hex(a); found = 1;
            }
        if (!found) HQ(" none");
        HQ("\r\n> ");
    } else if (!strncmp(t, "stats", 5)) {
        extern volatile uint32_t uptime_ms;
        HQ("boots="); hq_u16(boot_count);
        HQ(" uptime_s="); hq_u16((uint16_t)(uptime_ms / 1000));
        HQ(" cdc_rx u/c/p="); hq_u16(cdc_rx_count[0]); HQ("/");
        hq_u16(cdc_rx_count[1]); HQ("/"); hq_u16(cdc_rx_count[2]);
        HQ("\r\n> ");
    } else if (!strncmp(t, "led ", 4)) {
        extern volatile uint8_t led_mode;
        const char *a = t + 4;
        uint8_t m = !strncmp(a,"on",2) ? 1 : !strncmp(a,"off",3) ? 2
                  : !strncmp(a,"pps",3) ? 3 : 0;
        extern void pps_enable(uint8_t);
        led_mode = m;
        if (m == 3) { PORTC.DIRCLR = PIN3_bm; pps_enable(1); }
        else { pps_enable(0); PORTC.DIRSET = PIN3_bm; if (m == 1) led_on(); else led_off(); }
        HQ("ok\r\n> ");
    } else if (!strncmp(t, "id", 2)) {
        char full[33]; cfg_sigrow_hex(full);
        char id[8]; cfg_default_id(id);
        HQ("default id "); hq(id); HQ("  sigrow "); hq(full); HQ("\r\n> ");
    } else if (!strncmp(t, "mode ", 5)) {
        const char *a = t + 5;
        uint8_t updi = !strncmp(a, "updi", 4);
        uint8_t u2   = !strncmp(a, "uart2", 5);
        if (!updi && !u2) { HQ("mode updi|uart2\r\n> "); }
        else {
            uart_set_updi_mode(updi);
            uint8_t err = cfg_save(cfg_name() ? cfg_name() : "", u2 ? 1 : 0, cfg_tune(), cfg_led(), cfg_autotune());
            if (err) { HQ("nvm err 0x"); hq_hex(err); } else HQ("ok (persisted)");
            HQ("\r\n> ");
        }
    } else if (!strncmp(t, "save", 4) || !strncmp(t, "tune save", 9)) {
        uint8_t err = save_all(cfg_name() ? cfg_name() : "");
        if (err) { HQ("nvm err 0x"); hq_hex(err); }
        else HQ("saved: mode, tune, led, autotune (name unchanged)");
        HQ("\r\n> ");
    } else if (!strncmp(t, "tune ", 5)) {
        const char *a = t + 5; int16_t v = 0; uint8_t neg = 0;
        if (*a == '-') { neg = 1; a++; } else if (*a == '+') a++;
        while (*a >= '0' && *a <= '9') v = (int16_t)(v * 10 + (*a++ - '0'));
        if (neg) v = (int16_t)-v;
        if (v < -64) v = -64;
        if (v > 63) v = 63;
        uint8_t tv = (uint8_t)v & CLKCTRL_TUNE_gm;
        CPU_CCP = CCP_IOREG_gc;
        CLKCTRL.OSCHFTUNE = tv;
        { extern void pps_reset_stats(void); pps_reset_stats(); }
        HQ("tune="); if (v < 0) HQ("-"); hq_u16((uint16_t)(v < 0 ? -v : v)); HQ(" ");
        HQ("(volatile; re-read pps after a few edges)\r\n> ");
    } else if (!strncmp(t, "autotune ", 9)) {
        uint8_t on = !strncmp(t + 9, "on", 2);
        /* v0.35: precompute - a read-modify-write after the CCP unlock
         * overruns the 4-instruction window and the store is ignored. */
        uint8_t v = (CLKCTRL.OSCHFCTRLA & (uint8_t)~0x03)
                  | (on ? CLKCTRL_AUTOTUNE_SOF_gc : CLKCTRL_AUTOTUNE_OFF_gc);
        CPU_CCP = CCP_IOREG_gc;
        CLKCTRL.OSCHFCTRLA = v;
        { extern void pps_reset_stats(void); pps_reset_stats(); }
        HQ("autotune "); if (on) HQ("on"); else HQ("off");
        HQ(" (SOF-referenced; watch pps)\r\n> ");
    } else if (!strncmp(t, "pps", 3)) {
        extern volatile uint32_t pps_period, pps_min, pps_max; extern volatile int32_t pps_dev_sum;
        extern volatile uint16_t pps_count, pps_n;
        extern void pps_reset_stats(void);
        extern volatile uint8_t led_mode;
        if (!strncmp(t + 3, " clear", 6)) { pps_reset_stats(); HQ("stats cleared\r\n> "); return; }
        if (led_mode != 3) HQ("(led not in pps mode - no signal reaches PC3)\r\n");
        int8_t tune = (int8_t)((CLKCTRL.OSCHFTUNE & CLKCTRL_TUNE_gm) << 1) / 2;
        HQ("tune="); if (tune < 0) { HQ("-"); tune = (int8_t)-tune; } hq_u16((uint16_t)tune);
        HQ(" autotune="); if (CLKCTRL.OSCHFCTRLA & 0x02) HQ("on"); else HQ("off");
        HQ(" atsync="); hq_u16(CLKCTRL.OSCHFSTATUS & 1);
        HQ(" atlock="); hq_u16((CLKCTRL.OSCHFSTATUS >> 1) & 1);
        HQ(" edges="); hq_u16(pps_count);
        uint16_t n = pps_n;
        if (n) {
            uint32_t mean = (uint32_t)(24000000L + pps_dev_sum / (int32_t)n);
            HQ("\r\n  last "); hq_ppm(pps_period);
            HQ("  mean "); hq_ppm(mean);
            HQ("  min "); hq_ppm(pps_min);
            HQ("  max "); hq_ppm(pps_max);
            HQ("  n="); hq_u16(n);
            HQ("  spread "); hq_u16((uint16_t)((pps_max - pps_min) / 24)); HQ("ppm");
            { extern volatile uint32_t pps_jit_sum; extern volatile uint16_t pps_jit_n;
              uint16_t jn = pps_jit_n;
              HQ("\r\n  jitter (mean |delta| between consecutive seconds) ");
              if (jn) { hq_u16((uint16_t)((pps_jit_sum / jn) / 24)); HQ("ppm"); } else HQ("n/a"); }
        } else HQ(" (no period yet)");
        HQ("\r\n> ");
    } else if (!strncmp(t, "topo", 4)) {
        /* topo                -> show
         * topo pc3 <n> | rst <n> | twi <addr|0> | synth on|off   (then: save) */
        const char *a = t + 4; while (*a == ' ') a++;
        uint8_t pc3 = cfg_pc3_role(), rst = cfg_rst_role(), twi = cfg_twi_addr(), fl = cfg_flags();
        uint8_t changed = 0;
        if (!strncmp(a, "pc3 ", 4)) { pc3 = (uint8_t)(a[4] - '0'); changed = 1; }
        else if (!strncmp(a, "rst ", 4)) { rst = (uint8_t)(a[4] - '0'); changed = 1; }
        else if (!strncmp(a, "twi ", 4)) {
            uint8_t v = 0; const char *p = a + 4;
            while (hexnib(*p) != 0xFF) v = (uint8_t)(v << 4 | hexnib(*p++));
            twi = v; changed = 1;
        } else if (!strncmp(a, "synth ", 6)) { fl = (uint8_t)((fl & ~1u) | (a[6] == 'o' && a[7] == 'f' ? 1 : 0)); changed = 1; }
        if (changed) {
            extern volatile uint8_t led_mode;
            uint8_t err = cfg_save_topo(cfg_name() ? cfg_name() : "", cfg_mode(), cur_tune(),
                                        led_mode, cur_autotune(), pc3, rst, twi, fl);
            if (err) { HQ("nvm err 0x"); hq_hex(err); HQ("\r\n> "); return; }
            synth_break_enabled = !(fl & 1);
            HQ("saved (roles apply at boot)\r\n");
        }
        HQ("pc3=");  hq_u16(pc3); HQ(" [0 led+pps(devboard) 1 led 2 ws2812* 3 alert*]\r\n");
        HQ("rst=");  hq_u16(rst); HQ(" [0 reset 1 pps-in 2 gpio-in; 1/2 need RSTPINCFG=GPIO fuse, fuse now=");
        if (FUSE.SYSCFG0 & FUSE_RSTPINCFG_bm) HQ("reset"); else HQ("gpio"); HQ("]\r\n");
        HQ("port5="); if (uart_is_updi_mode()) HQ("updi"); else HQ("uart2"); HQ(" (mode cmd) [gpio/adc+alert*]\r\n");
        HQ("twi slave="); if (twi) { HQ("0x"); hq_hex(twi); } else HQ("off"); HQ("  synth-break="); if (fl & 1) HQ("off"); else HQ("on");
        HQ("\r\n  * = no driver yet\r\n> ");
    } else if (!strncmp(t, "name ", 5)) {
        const char *a = t + 5;
        uint8_t err = cfg_save(*a == '-' ? "" : a, cfg_mode(), cfg_tune(), cfg_led(), cfg_autotune());
        if (err) { HQ("nvm err 0x"); hq_hex(err); }
        else { cfg_build_serial(); HQ("saved - applies at next replug"); }
        HQ("\r\n> ");
    } else if (!strncmp(t, "xfer ", 5)) {
        char *p = t + 5;
        uint8_t addr = 0, wr[16], wn = 0, rn = 0, rd[32];
        while (*p == ' ') p++;
        while (hexnib(*p) != 0xFF) addr = (uint8_t)(addr << 4 | hexnib(*p++));
        while (*p) {
            while (*p == ' ') p++;
            if (*p == 'w') {
                p++;
                for (;;) {
                    while (*p == ' ') p++;
                    if (hexnib(p[0]) == 0xFF || hexnib(p[1]) == 0xFF || wn >= 16)
                        break;
                    wr[wn++] = (uint8_t)(hexnib(p[0]) << 4 | hexnib(p[1]));
                    p += 2;
                }
            } else if (*p == 'r') {
                p++; while (*p == ' ') p++;
                while (*p >= '0' && *p <= '9') rn = (uint8_t)(rn * 10 + (*p++ - '0'));
                if (rn > 32) rn = 32;
            } else p++;
        }
        uint8_t st = twi_xfer(addr & 0x7F, wr, wn, rd, rn);
        HQ("status="); hq_hex(st);
        if (st == 0) for (uint8_t i = 0; i < rn; i++) { HQ(" "); hq_hex(rd[i]); }
        HQ("\r\n> ");
    } else {
        HQ("? (help)\r\n> ");
    }
}

static void human_bytes(const uint8_t *b, uint8_t n)
{
    for (uint8_t i = 0; i < n; i++) {
        uint8_t c = b[i];
        if (c == '\r' || c == '\n') {
            HQ("\r\n");
            line[line_n] = 0; line_n = 0;
            run_line();
        } else if (c == 8 || c == 127) {
            if (line_n) { line_n--; HQ("\b \b"); }
        } else if (c >= ' ' && c < 127 && line_n < sizeof line - 1) {
            line[line_n++] = (char)c;
            char e[2] = { (char)c, 0 }; hq(e);
        }
    }
}

/* ---- public ------------------------------------------------------------ */
void i2c_init(void)
{
    PORTMUX.TWIROUTEA = PORTMUX_TWI0_ALT3_gc;    /* SDA=PA0 SCL=PA1 */
    twi_master_init(100);                        /* master idles; used only on USB request */
    slave_addr = cfg_twi_addr();                 /* slave-only by default when configured */
    twi_slave_apply();
}

void i2c_task(void)
{
    /* drain queued reply to host */
    if (txq_len) {
        uint16_t rem = txq_len - txq_pos;
        uint8_t n = rem > 64 ? 64 : (uint8_t)rem;
        /* v0.31: remainder was computed in 8 bits and wrapped to 0 past
         * 255 queued bytes -> endless zero-length packets, which pyserial
         * reports as a vanished device. */
        if (n && cdc_write(CDC_CTL, &txq[txq_pos], n)) {
            txq_pos += n;
            if (txq_pos >= txq_len) { txq_len = txq_pos = 0; stream_continue(); }
        }
        return;      /* one thing at a time keeps ordering simple */
    }
    stream_continue();
    uint8_t dtr = (uint8_t)(cdc_dtr & (1u << CDC_CTL));
    if (dtr && !prev_dtr) {          /* port just opened */
        ctl_mode = 0; line_n = 0;
        banner_pending = 1; banner_shown = 0;
        /* v0.31: pyserial asserts DTR then flushes its input buffer a
         * few ms later - a banner sent at the DTR edge is discarded by
         * the host.  Wait 150 ms so it lands after the flush. */
        banner_due = (uint16_t)(ms_ticks + 150);
    }
    if (!dtr) banner_pending = 0;
    prev_dtr = dtr;

    /* v0.30: emit the banner only once the IN pipe is provably ready
     * and nothing is queued - the DTR-edge instant lost the first chunk
     * on the bench.  A binary first byte cancels it (silent protocol). */
    if (banner_pending && ctl_mode != 1 && !txq_len
        && (int16_t)(ms_ticks - banner_due) >= 0
        && cdc_write_ready(CDC_CTL)) {
        banner(); banner_shown = 1; banner_pending = 0;
    }

    uint8_t buf[64];
    uint8_t n = cdc_read(CDC_CTL, buf, sizeof buf);
    if (n) {
        if (ctl_mode == 0) {
            ctl_mode = (buf[0] == 0xA5) ? 1 : 2;
            if (ctl_mode == 1) banner_pending = 0;
            else if (!banner_shown) { banner(); banner_shown = 1;
                                      banner_pending = 0; }
        }
        if (ctl_mode == 1) parse_bytes(buf, n);
        else               human_bytes(buf, n);
        uart_activity = 1;
    }
    slave_task();
}

/* ---- slave polling ------------------------------------------------------
 * BENCH-VERIFY: SSTATUS flag choreography (APIF/DIF/DIR/AP, CMD codes)
 * follows the megaAVR-0/Dx TWI client model; confirm against DU datasheet
 * chapter "TWI - Client Operation".                                        */
static void slave_task(void)
{
    if (!slave_addr) return;
    uint8_t s = TWI0.SSTATUS;

    if (s & TWI_APIF_bm) {
        if (s & TWI_AP_bm) {                     /* address match */
            if (s & TWI_DIR_bm) slave_resp_pos = 0;  /* master read */
            else slave_evlen = 0;                    /* master write */
            TWI0.SCTRLB = TWI_SCMD_RESPONSE_gc;      /* ACK address */
        } else {                                 /* stop condition */
            if (slave_evlen) {                   /* push write event up */
                uint8_t ev[36]; ev[0] = 0x01;    /* evtype 1: master wrote */
                memcpy(ev + 1, slave_evbuf, slave_evlen);
                /* async frames share the txq - only if idle */
                if (!txq_len) {
                    reply(0x21, ev[0], ev + 1, slave_evlen);
                }
                slave_evlen = 0;
            }
            TWI0.SCTRLB = TWI_SCMD_COMPTRANS_gc;
        }
        return;
    }
    if (s & TWI_DIF_bm) {
        if (s & TWI_DIR_bm) {                    /* master reading from us */
            TWI0.SDATA = slave_resp_pos < slave_resp_len
                       ? slave_resp[slave_resp_pos++] : 0xFF;
            TWI0.SCTRLB = TWI_SCMD_RESPONSE_gc;
        } else {                                 /* master wrote a byte */
            uint8_t b = TWI0.SDATA;
            if (slave_evlen < 32) slave_evbuf[slave_evlen++] = b;
            TWI0.SCTRLB = TWI_SCMD_RESPONSE_gc;
        }
    }
}

/* ---- VTG sense on AIN7 (PD7) -------------------------------------------
 * BENCH-VERIFY: DU ADC is the EA-style core; register names below come
 * from ioavr64du32.h and compile, but conversion sequencing should be
 * sanity-checked (single 10-bit conversion, VDD reference).               */
uint16_t vsense_read_mv(void)
{
    PORTD.PIN7CTRL = PORT_ISC_INPUT_DISABLE_gc;
    ADC0.CTRLA = ADC_ENABLE_bm;
    ADC0.CTRLB = ADC_PRESC_DIV4_gc;
    ADC0.CTRLC = ADC_REFSEL_VDD_gc;
    ADC0.MUXPOS = VSENSE_AIN;
    ADC0.COMMAND = ADC_MODE_SINGLE_10BIT_gc | ADC_START_IMMEDIATE_gc;
    uint16_t guard = 0;
    while (!(ADC0.INTFLAGS & ADC_RESRDY_bm)) if (++guard == 0) return 0;
    uint16_t raw = ADC0.RESULT;
    ADC0.INTFLAGS = ADC_RESRDY_bm;
    /* mv = raw/4095 * VDD; report assuming VDD=3300 (CNano).  The DU14
     * board should calibrate or measure VDD via VDDDIV10 channel. */
    return (uint16_t)(((uint32_t)raw * 3300UL) / 1023UL);
}
