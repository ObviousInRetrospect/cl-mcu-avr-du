/* uart.c - two USART bridges.
 *  CDC port 0 (UPDI): USART1 ALT2, one-wire on PD6 via LBME+ODME.
 *  CDC port 1 (UART): USART0 ALT3, PD4=TX PD5=RX.
 *
 * SerialUPDI hosts (pymcuprog etc.) require: honored parity/stop from
 * SET_LINE_CODING (UPDI is 8E2), mid-session baud changes, and a real
 * SEND_BREAK.  All three are wired up here.
 */
#include <avr/io.h>
#include <avr/interrupt.h>
#include "board.h"
#include "usb.h"
#include "uart.h"

/* Power-of-two rings; uint8_t indices are atomic on AVR, so the ISR/main
 * split needs no locking: ISR owns rx.w and tx.r, main owns rx.r and tx.w. */
#define RING 128u
#define RMASK (RING - 1u)
typedef struct { volatile uint8_t buf[RING]; volatile uint8_t w, r; } ring_t;
static ring_t updi_rx, updi_tx, uart_rx, uart_tx;

static inline uint8_t ring_count(ring_t *q) { return (uint8_t)(q->w - q->r); }
static inline uint8_t ring_free (ring_t *q) { return (uint8_t)(RING - 1u - ring_count(q)); }
static inline void    rput(ring_t *q, uint8_t b) { q->buf[q->w & RMASK] = b; q->w++; }
static inline uint8_t rget(ring_t *q) { uint8_t b = q->buf[q->r & RMASK]; q->r++; return b; }

volatile uint8_t uart_activity;   /* set by ISRs, consumed by LED logic */

/* P1: synthesized UPDI break.  SerialUPDI hosts (pymcuprog, avrdude)
 * implement "break" as a 0x00 frame at 300 baud (~30 ms low; datasheet
 * wants >= 24.6 ms).  Our USART baud floor at 24 MHz is 1465 baud, so a
 * real 0x00 would be only 6.8 ms - fine for fresh targets, not for the
 * wedged-target recovery the double break exists for.  When the host
 * sets < 1500 baud on the UPDI port, each 0x00 instead drives a firmware
 * timed 30 ms low (portmux-disconnected, Q5) with >= 25 ms idle between
 * pulses (errata guard), then echoes 0x00 so the host's echo read
 * completes.  Exits on the next normal SET_LINE_CODING.  Switchable
 * (breaksynth on|off) because the errata clause is unverified here. */
uint8_t  synth_break_enabled = 1;
static uint8_t  synth_active;           /* host baud < 1500 on UPDI port */
static uint8_t  synth_pending;          /* pulses requested, not yet sent */
static uint8_t  synth_in_pulse;
static uint16_t synth_idle_ms;          /* ms since last pulse ended */
#define SYNTH_LOW_MS   30
#define SYNTH_IDLE_MS  25
static uint8_t port_updi = 1;      /* USART1 personality: 1 UPDI, 0 UART2 */
volatile uint16_t usart_rx_count[2], usart_tx_count[2];  /* [0]=UPDI [1]=UART */

/* --- break state (UPDI port) ------------------------------------------- */
static volatile uint16_t break_ms_left;   /* 0xFFFF = hold until 0-length */

/* --- baud/format ------------------------------------------------------- */
static uint16_t baud_reg(uint32_t bps)
{
    if (bps < 300) bps = 300;
    uint32_t v = (F_CPU * 4UL) / bps;          /* 64*F/(16*baud) */
    if (v < 64) v = 64;
    if (v > 0xFFFF) v = 0xFFFF;
    return (uint16_t)v;
}

static uint8_t ctrlc_from(const cdc_line_coding_t *lc)
{
    uint8_t c = USART_CHSIZE_8BIT_gc;          /* 5..7-bit: TODO if needed */
    if (lc->bParityType == 2) c |= USART_PMODE_EVEN_gc;
    else if (lc->bParityType == 1) c |= USART_PMODE_ODD_gc;
    if (lc->bCharFormat == 2) c |= USART_SBMODE_2BIT_gc;
    return c;
}

static void usart_apply(USART_t *u, const cdc_line_coding_t *lc)
{
    u->CTRLB &= (uint8_t)~(USART_RXEN_bm | USART_TXEN_bm);
    u->BAUD  = baud_reg(lc->dwDTERate);
    u->CTRLC = ctrlc_from(lc);
    u->CTRLB |= USART_RXEN_bm | USART_TXEN_bm;
    /* v0.9: PORTD.DIR has been observed mysteriously cleared at runtime
     * (see regdump findings).  Re-assert TX pin direction on every apply
     * so the bridge self-heals until the corruptor is found. */
    if (u == &USART0) { UART_PORT.DIRSET = UART_TX_bm; }
}

void cdc_on_set_line_coding(uint8_t port)
{
    if (port == CDC_UPDI) {
        if (synth_break_enabled && cdc_line[CDC_UPDI].dwDTERate < 1500) {
            synth_active = 1;           /* keep USART at its last real baud */
            return;
        }
        synth_active = 0;
        usart_apply(&USART1, &cdc_line[CDC_UPDI]);
        return;
    }
    else if (port == CDC_UART) usart_apply(&USART0, &cdc_line[CDC_UART]);
    /* CDC_CTL: line coding irrelevant, protocol is binary over USB only */
}

/* --- break: drive UPDI pin low via port override ----------------------- */
extern void trc_break(uint16_t ms);
void cdc_on_break(uint8_t port, uint16_t ms)
{
    trc_break(ms);
    if (port != CDC_UPDI || !port_updi) return;   /* breaks only in UPDI mode */
    if (ms == 0) {                              /* end of host-held break */
        break_ms_left = 0;
        UPDI_PORT.DIRCLR = UPDI_PIN_bm;
        PORTMUX.USARTROUTEA = (PORTMUX.USARTROUTEA & (uint8_t)~PORTMUX_USART1_gm)
                            | PORTMUX_USART1_ALT2_gc;   /* reconnect USART */
        USART1.CTRLB |= USART_RXEN_bm | USART_TXEN_bm;
        return;
    }
    /* v0.19: bench showed DIR=out + OUT=low with RXEN/TXEN off and the
     * pad STILL high - a USART pin-override (LBME routing, most likely)
     * stays engaged and blocks the PORT drive.  Guaranteed fix: portmux
     * USART1 to its "not connected" default for the break's duration so
     * no override can exist, then drive the bare pad. */
    USART1.CTRLB &= (uint8_t)~(USART_RXEN_bm | USART_TXEN_bm);
    PORTMUX.USARTROUTEA = (PORTMUX.USARTROUTEA & (uint8_t)~PORTMUX_USART1_gm)
                        | PORTMUX_USART1_DEFAULT_gc;    /* disconnect */
    UPDI_PORT.OUTCLR = UPDI_PIN_bm;
    UPDI_PORT.DIRSET = UPDI_PIN_bm;             /* drive low */
    break_ms_left = ms;                         /* 0xFFFF: until 0 sent */
}

void uart_tick_1ms(void)
{
    if (break_ms_left && break_ms_left != 0xFFFF) {
        if (--break_ms_left == 0) {
            cdc_on_break(CDC_UPDI, 0);
            if (synth_in_pulse) {       /* pulse done: echo 0x00 to host */
                synth_in_pulse = 0; synth_idle_ms = 0;
                if (ring_free(&updi_rx)) rput(&updi_rx, 0x00);
            }
        }
    }
    if (synth_idle_ms < 0xFFFF) synth_idle_ms++;
    if (synth_pending && !synth_in_pulse && !break_ms_left
        && synth_idle_ms >= SYNTH_IDLE_MS) {
        synth_pending--; synth_in_pulse = 1;
        cdc_on_break(CDC_UPDI, SYNTH_LOW_MS);
    }
}

/* --- init --------------------------------------------------------------- */
/* USART1 personality: UPDI one-wire (LBME+ODME on PD6) or UART2
 * two-wire (TX PD6, RX PD7).  UART2 keeps ODME by default so a target
 * left on the UPDI cable can never be driven against; uartmode (0x43)
 * can switch to push-pull if speed needs it. */
void uart_set_updi_mode(uint8_t updi)
{
    port_updi = updi;
    uint8_t rxtx = USART1.CTRLB & (USART_RXEN_bm | USART_TXEN_bm);
    USART1.CTRLB &= (uint8_t)~(USART_RXEN_bm | USART_TXEN_bm);
    if (updi) {
        USART1.CTRLA |= USART_LBME_bm;
        USART1.CTRLB |= USART_ODME_bm;
        PORTD.PIN7CTRL = 0;                   /* PD7 not used by USART */
    } else {
        USART1.CTRLA &= (uint8_t)~USART_LBME_bm;
        USART1.CTRLB |= USART_ODME_bm;        /* safe default, see above */
        PORTD.DIRCLR = PIN7_bm;
        PORTD.PIN7CTRL = PORT_PULLUPEN_bm;    /* RX2 idle high */
    }
    USART1.CTRLB |= rxtx;
}
uint8_t uart_is_updi_mode(void) { return port_updi; }

void uart_init(void)
{
    PORTMUX.USARTROUTEA = PORTMUX_USART0_ALT3_gc | PORTMUX_USART1_ALT2_gc;

    /* USART0: PD4 TX out/high, PD5 RX in w/ pullup */
    UART_PORT.OUTSET = UART_TX_bm;
    UART_PORT.DIRSET = UART_TX_bm;
    UART_PORT.DIRCLR = UART_RX_bm;
    PORTD.PIN5CTRL = PORT_PULLUPEN_bm;

    /* USART1: one-wire half duplex on PD6.
     * LBME loops RX onto TX internally; ODME makes TX open-drain so the
     * line is released for the target to answer.  Internal pullup helps;
     * board should still have a modest external pullup on the UPDI line.
     * BENCH-VERIFY: pin as input+pullup w/ USART driving low is believed
     * correct for ODME; if no output, try DIRSET on PD6. */
    UPDI_PINCTRL = PORT_PULLUPEN_bm;
    UPDI_PORT.OUTSET = UPDI_PIN_bm;

    USART1.CTRLA = USART_LBME_bm | USART_RXCIE_bm;
    USART1.CTRLB = USART_ODME_bm;
    usart_apply(&USART1, &cdc_line[CDC_UPDI]);

    USART0.CTRLA = USART_RXCIE_bm;
    usart_apply(&USART0, &cdc_line[CDC_UART]);
}

/* --- ISRs --------------------------------------------------------------- */
ISR(USART1_RXC_vect)
{
    uint8_t b = USART1.RXDATAL;
    if (ring_free(&updi_rx)) rput(&updi_rx, b);
    usart_rx_count[0]++;
    uart_activity = 1;
}
ISR(USART1_DRE_vect)
{
    if (ring_count(&updi_tx)) { USART1.TXDATAL = rget(&updi_tx); usart_tx_count[0]++; }
    if (!ring_count(&updi_tx)) USART1.CTRLA &= (uint8_t)~USART_DREIE_bm;
}
ISR(USART0_RXC_vect)
{
    uint8_t b = USART0.RXDATAL;
    if (ring_free(&uart_rx)) rput(&uart_rx, b);
    usart_rx_count[1]++;
    uart_activity = 1;
}
ISR(USART0_DRE_vect)
{
    if (ring_count(&uart_tx)) { USART0.TXDATAL = rget(&uart_tx); usart_tx_count[1]++; }
    if (!ring_count(&uart_tx)) USART0.CTRLA &= (uint8_t)~USART_DREIE_bm;
}

/* --- main-loop pumps ----------------------------------------------------
 * NOTE on one-wire echo: with LBME the receiver hears our own TX.  Serial-
 * UPDI hosts EXPECT the echo and handle it, so we pass it through.        */
static void pump(uint8_t port, USART_t *u, ring_t *rx, ring_t *tx)
{
    uint8_t tmp[64];

    /* USB -> USART */
    if (port == CDC_UPDI && synth_active) {
        uint8_t n = cdc_read(port, tmp, 64);
        for (uint8_t i = 0; i < n; i++)
            if (tmp[i] == 0x00 && synth_pending < 4) synth_pending++;
        if (n) uart_activity = 1;
    }
    uint8_t space = ring_free(tx);
    if (space && !(port == CDC_UPDI && synth_active)) {
        uint8_t n = cdc_read(port, tmp, space > 64 ? 64 : space);
        if (n) {
            for (uint8_t i = 0; i < n; i++) rput(tx, tmp[i]);
            cli();                           /* CTRLA RMW races the ISRs */
            u->CTRLA |= USART_DREIE_bm;
            sei();
            uart_activity = 1;
        }
    }

    /* USART -> USB: only forward when the host has this CDC port open
     * (DTR set).  Otherwise received bytes stay in the ring for the
     * CTL-channel tunnel (cmds 0x40-0x42) to collect. */
    if (!(cdc_dtr & (1u << port))) return;
    uint8_t have = ring_count(rx);
    if (have && cdc_write_ready(port)) {
        uint8_t n = have > 64 ? 64 : have;
        for (uint8_t i = 0; i < n; i++) tmp[i] = rget(rx);
        cdc_write(port, tmp, n);
    }
}

/* --- CTL-channel tunnel access to the UART rings --------------------- */
static ring_t *sel_rx(uint8_t port){ return port == CDC_UPDI ? &updi_rx : &uart_rx; }
static ring_t *sel_tx(uint8_t port){ return port == CDC_UPDI ? &updi_tx : &uart_tx; }
static USART_t *sel_u(uint8_t port){ return port == CDC_UPDI ? &USART1 : &USART0; }

uint8_t uart_tunnel_write(uint8_t port, const uint8_t *d, uint8_t n)
{
    ring_t *tx = sel_tx(port);
    uint8_t space = ring_free(tx);
    if (n > space) n = space;
    for (uint8_t i = 0; i < n; i++) rput(tx, d[i]);
    if (n) {
        cli();
        sel_u(port)->CTRLA |= USART_DREIE_bm;
        sei();
        uart_activity = 1;
    }
    return n;
}

uint8_t uart_tunnel_read(uint8_t port, uint8_t *d, uint8_t maxlen)
{
    ring_t *rx = sel_rx(port);
    uint8_t have = ring_count(rx);
    uint8_t n = have < maxlen ? have : maxlen;
    for (uint8_t i = 0; i < n; i++) d[i] = rget(rx);
    return n;
}

void uart_tunnel_status(uint8_t port, uint8_t *rx_avail, uint8_t *tx_free)
{
    *rx_avail = ring_count(sel_rx(port));
    *tx_free  = ring_free(sel_tx(port));
}

/* GPIO continuity test: take PD4 back from the USART, drive it low then
 * high, sample PD5 each time.  Proves jumper + pin routing with zero
 * USART involvement.  Returns [pd5_when_low, pd5_when_high]. */
void uart_pintest(uint8_t *res)
{
    uint8_t ctrlb = USART0.CTRLB;
    USART0.CTRLB = ctrlb & (uint8_t)~USART_TXEN_bm;   /* release PD4 */
    UART_PORT.DIRSET = UART_TX_bm;    /* v0.9: assert DIR ourselves - do
                                       * not trust init-time state */
    UART_PORT.OUTCLR = UART_TX_bm;
    for (volatile uint8_t d = 0; d < 200; d++) { }
    res[0] = (UART_PORT.IN & UART_RX_bm) ? 1 : 0;

    UART_PORT.OUTSET = UART_TX_bm;
    for (volatile uint8_t d = 0; d < 200; d++) { }
    res[1] = (UART_PORT.IN & UART_RX_bm) ? 1 : 0;

    USART0.CTRLB = ctrlb;                              /* restore */
}

/* Runtime line-driver mode: bit0 ODME (open-drain TX), bit1 TX pullup,
 * bit2 RX pullup.  Demonstrates the software-defined open-drain axis. */
void uart_set_mode(uint8_t port, uint8_t flags)
{
    USART_t *u = sel_u(port);
    uint8_t ctrlb = u->CTRLB;
    u->CTRLB = ctrlb & (uint8_t)~(USART_RXEN_bm | USART_TXEN_bm);
    if (flags & 1) u->CTRLB |= USART_ODME_bm;
    else if (port != CDC_UPDI)            /* UPDI stays open-drain always */
        u->CTRLB &= (uint8_t)~USART_ODME_bm;
    u->CTRLB |= ctrlb & (USART_RXEN_bm | USART_TXEN_bm);
    if (port == CDC_UART) {
        PORTD.PIN4CTRL = (flags & 2) ? PORT_PULLUPEN_bm : 0;
        PORTD.PIN5CTRL = (flags & 4) ? PORT_PULLUPEN_bm : 0;
    } else {
        UPDI_PINCTRL = (flags & 4) ? PORT_PULLUPEN_bm : 0;
    }
}

void uart_task(void)
{
    pump(CDC_UPDI, &USART1, &updi_rx, &updi_tx);
    pump(CDC_UART, &USART0, &uart_rx, &uart_tx);
}
