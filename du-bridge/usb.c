/* usb.c - minimal polled USB FS device stack for the AVR DU USB module.
 *
 * The DU module is a modernized XMEGA-AU USB device controller: endpoint
 * configuration table in SRAM (STATUS/CTRL/CNT/DATAPTR/MCNT per EP, OUT
 * then IN per address), plus per-endpoint STATUS set/clear registers in
 * the module (USB0.STATUS[n].OUTSET/OUTCLR/INSET/INCLR) which we use for
 * all flag manipulation to avoid read-modify-write races.
 *
 * Deliberately simple: no interrupts (polled from main loop), no FIFO,
 * no multipacket, one 64-byte transaction at a time.  Plenty for a
 * 12 Mb/s bridge whose fastest client is a 460 kbaud UART.
 *
 * >>> BENCH-VERIFY markers: spots where the DU datasheet must be checked
 * against real hardware behavior; all are localized to helpers.
 */
#include <avr/io.h>
#include <string.h>
#include "usb.h"
#include "usb_descriptors.h"

/* ---- endpoint table ---------------------------------------------------- */
#define MAXEP 6
#define NEP (MAXEP + 1)
/* Hardware-defined layout: FIFO entries BELOW the table pointer, endpoint
 * pairs AT the pointer, FRAMENUM word just past the last pair (written by
 * hw every SOF when STFRNUM is set - v0.4 lacked this word and the frame
 * number clobbered adjacent BSS at 1 kHz).  RMW note: STATUS[] set/clr
 * writes go through an RMW engine; writes while busy are silently dropped
 * (hence MCC's WaitUntilRMWDone).  Guard ALL of them. */
static struct {
    register8_t   FIFO[NEP * 2];
    USB_EP_PAIR_t EP[NEP];
    uint16_t      FRAMENUM;
} usb_tbl __attribute__((aligned(16)));
#define ep_tbl (usb_tbl.EP)

static inline void rmw_wait(void)
{
    while (USB0.INTFLAGSB & USB_RMWBUSY_bm) { }
}
static inline void st_outclr(uint8_t ep, uint8_t v){ rmw_wait(); USB0.STATUS[ep].OUTCLR = v; }
static inline void st_outset(uint8_t ep, uint8_t v){ rmw_wait(); USB0.STATUS[ep].OUTSET = v; }
static inline void st_inclr (uint8_t ep, uint8_t v){ rmw_wait(); USB0.STATUS[ep].INCLR  = v; }
static inline void st_inset (uint8_t ep, uint8_t v){ rmw_wait(); USB0.STATUS[ep].INSET  = v; }

/* v0.17: ONE shared EP0 buffer for both directions, exactly like MCC.
 * Bench-proven quirk: the DU stores the control OUT *data stage* through
 * the IN descriptor's DATAPTR (setup + CNT/status via the OUT entry).
 * MCC never documents this because their shared buffer makes it moot.
 * Note on askn37's article ("data lands at OUT.DATAPTR+8"): in his layout
 * IN.DATAPTR == OUT.DATAPTR+8, so his observation cannot distinguish the
 * two; ours (split buffers, OUT untouched, payload in IN buffer) can.
 * Also: our D-trace reads OUT.CNT == 7 for a 7-byte stage, i.e. CNT does
 * not include the SETUP's 8 bytes in this layout.
 * With a shared buffer the SETUP must be copied out before the data
 * stage overwrites it - handle_setup does, under GNAK protection. */
static uint8_t ep0_buf[64];
#define ep0_out_buf ep0_buf
#define ep0_in_buf  ep0_buf
static uint8_t bulk_out_buf[NUM_CDC][64];
static uint8_t bulk_in_buf [NUM_CDC][64];
static uint8_t note_in_buf [NUM_CDC][8];

cdc_line_coding_t cdc_line[NUM_CDC];
uint8_t cdc_dtr;

static volatile uint8_t configured;
static uint8_t pending_addr;      /* address to latch after status stage */

/* EP0 control transfer state */
static const uint8_t *ctl_ptr;
static uint16_t ctl_rem;
static uint8_t  ctl_state;        /* 0 idle, 1 tx data, 2 rx data, 3 status-in wait */
static uint8_t  ctl_rx_req;       /* which class OUT request is pending */
static uint8_t  ctl_zlp_needed;   /* short-terminate an exact-64 IN stage */
static uint8_t  ctl_rx_if;

typedef struct { uint8_t bmRequestType, bRequest;
                 uint16_t wValue, wIndex, wLength; } __attribute__((packed)) setup_t;
static setup_t setup;

/* EP0 event trace: 16 x 4-byte entries, dumped via CTL cmd 0x06.
 * tag 'S'=setup(bRequest,CNTlo)  'D'=out-data-complete(CNTlo,buf0)
 * 'Z'=status-in-done  'A'=out-armed  'B'=break(msHi,msLo)  'G'=gnak-swallowed */
uint8_t ep0_trace[256];
uint8_t ep0_trace_n;
static void trc(uint8_t tag, uint8_t a, uint8_t b)
{
    uint16_t i = (uint16_t)((ep0_trace_n & 63) * 4);
    ep0_trace[i] = tag; ep0_trace[i+1] = a; ep0_trace[i+2] = b;
    ep0_trace[i+3] = ep0_trace_n;
    ep0_trace_n++;
}

/* ---- tiny helpers ------------------------------------------------------ */
static const uint8_t *out_base(uint8_t ep)
{
    if (ep == 0) return ep0_out_buf;
    if (ep >= 1 && ep <= 3) return bulk_out_buf[ep - 1];
    return 0;
}

static inline void out_arm(uint8_t ep)
{
    /* Re-write DATAPTR on every arm, as MCC's transaction start does.
     * Correction (v0.39): the P-trace showed DATAPTR static across SETUP
     * and data stages, so the hardware does NOT march it; this is cheap
     * hygiene, not the fix.  The missing-control-data bug was Q4 (shared
     * EP0 buffer, v0.17), not this and not MCNT (v0.13). */
    ep_tbl[ep].OUT.DATAPTR = (uint16_t)out_base(ep);
    ep_tbl[ep].OUT.CNT = 0;
    /* v0.13: OUT.MCNT is the receive-size bound.  With MCNT=0 the DU ACKs
     * the transaction and reports CNT but STORES NOTHING - bench trace
     * showed control data stages arriving as cnt=7 with an untouched
     * buffer.  MCC sets MCNT on every OUT start; mirror that. */
    ep_tbl[ep].OUT.MCNT = 64;
    /* BENCH-VERIFY: assumed arming = clear TRNCOMPL+BUSNAK; hw NAKs while
     * TRNCOMPL set.  If DU instead requires BUSNAK set-to-hold semantics,
     * fix here only. */
    st_outclr(ep, USB_TRNCOMPL_bm | USB_BUSNAK_bm |
                             USB_UNFOVF_bm | USB_CRC_bm);
}
static inline bool out_done(uint8_t ep)
{   /* Q6: CNT is only reliable once BUSNAK is confirmed */
    uint8_t s = ep_tbl[ep].OUT.STATUS;
    return (s & USB_TRNCOMPL_bm) && (s & USB_BUSNAK_bm); }

static inline void in_arm(uint8_t ep, uint8_t n)
{
    ep_tbl[ep].IN.CNT = n;
    ep_tbl[ep].IN.MCNT = 0;                 /* reference zeroes it per arm */
    st_inclr(ep, USB_TRNCOMPL_bm | USB_BUSNAK_bm | USB_UNFOVF_bm | USB_STALLED_bm);
}
static inline bool in_done(uint8_t ep)
{ return ep_tbl[ep].IN.STATUS & USB_TRNCOMPL_bm; }
/* Q6: non-STATUS endpoint registers (CNT/DATAPTR/MCNT) and the buffer
 * may only be touched while BUSNAK is set - TRNCOMPL alone is not a
 * license to write.  Hardware sets BUSNAK on completion. */
static inline bool in_idle(uint8_t ep)
{ return ep_tbl[ep].IN.STATUS & USB_BUSNAK_bm; }

static void ep0_stall(void)
{
    ep_tbl[0].IN.CTRL  |= USB_DOSTALL_bm;
    ep_tbl[0].OUT.CTRL |= USB_DOSTALL_bm;   /* cleared on next SETUP by hw */
    ctl_state = 0;
}

/* ---- endpoint (re)configuration ---------------------------------------- */
static void ep0_config(void)
{
    ep_tbl[0].OUT.CTRL    = USB_TYPE_CONTROL_gc | USB_BUFSIZE_DEFAULT_BUF64_gc;
    ep_tbl[0].OUT.DATAPTR = (uint16_t)ep0_out_buf;
    ep_tbl[0].IN.CTRL     = USB_TYPE_CONTROL_gc | USB_BUFSIZE_DEFAULT_BUF64_gc;
    ep_tbl[0].IN.DATAPTR  = (uint16_t)ep0_in_buf;
    st_inset(0, USB_BUSNAK_bm);    /* hold IN until we load it */
    st_outclr(0, USB_TOGGLE_bm);   /* MCC: OUT toggle 0, IN toggle 1 */
    st_inset(0, USB_TOGGLE_bm);
    out_arm(0);
    ctl_state = 0;
}

static void app_eps_config(void)
{
    for (uint8_t p = 0; p < NUM_CDC; p++) {
        uint8_t b = 1 + p, n = 4 + p;
        ep_tbl[b].OUT.CTRL    = USB_TYPE_BULKINT_gc | USB_BUFSIZE_DEFAULT_BUF64_gc;
        ep_tbl[b].OUT.DATAPTR = (uint16_t)bulk_out_buf[p];
        ep_tbl[b].IN.CTRL     = USB_TYPE_BULKINT_gc | USB_BUFSIZE_DEFAULT_BUF64_gc;
        ep_tbl[b].IN.DATAPTR  = (uint16_t)bulk_in_buf[p];
        st_outclr(b, 0xFF);
        st_inclr(b, 0xFF);
        st_inset(b, USB_BUSNAK_bm);      /* nothing to send yet */
        st_outclr(b, USB_TOGGLE_bm);      /* DATA0 */
        st_inclr(b, USB_TOGGLE_bm);
        out_arm(b);

        ep_tbl[n].OUT.CTRL    = USB_TYPE_DISABLE_gc;
        ep_tbl[n].IN.CTRL     = USB_TYPE_BULKINT_gc | USB_BUFSIZE_DEFAULT_BUF8_gc;
        ep_tbl[n].IN.DATAPTR  = (uint16_t)note_in_buf[p];
        st_inclr(n, 0xFF);
        st_inset(n, USB_BUSNAK_bm);
    }
}

static void bus_reset(void)
{
    memset(&usb_tbl, 0, sizeof usb_tbl);
    USB0.ADDR = 0;
    configured = 0;
    pending_addr = 0;
    ep0_config();
    for (uint8_t p = 0; p < NUM_CDC; p++) {
        cdc_line[p].dwDTERate = 115200;
        cdc_line[p].bDataBits = 8;
        cdc_line[p].bCharFormat = 0;
        cdc_line[p].bParityType = 0;
    }
    cdc_dtr = 0;
}

/* ---- init -------------------------------------------------------------- */
void usb_init(void)
{
    /* VUSB supply (v0.3): the internal USBVREG steps DOWN from a 5V VDD.
     * At VDD=3.3V (CNano default) it cannot power VUSB - the 3.3V must be
     * fed to the VUSB pin directly (CNano: VBUS pinheader jumper fitted).
     * So: 3.3V system -> regulator OFF + external VUSB; 5V system ->
     * regulator ON.  This build assumes a 3.3V system.
     * DU14 board note: tie VUSB to 3V3 through the jumper-equivalent net
     * (plus its 100n||1u caps) - or run VDD=5V and set ENABLE here.     */
    SYSCFG.VUSBCTRL = SYSCFG_USBVREG_DISABLE_gc;
    USB0.EPPTR = (uint16_t)usb_tbl.EP;
    /* v0.4: STFRNUM added to match MCC's known-good CTRLA on this board */
    USB0.CTRLA = USB_ENABLE_bm | USB_STFRNUM_bm | (MAXEP << USB_MAXEP_gp);
    bus_reset();
    USB0.INTFLAGSA = 0xFF;
    USB0.INTFLAGSB = 0xFF;
    for (volatile uint16_t d = 0; d < 20000; d++) { }   /* ~3 ms settle */
    USB0.CTRLB = USB_ATTACH_bm;
}

bool usb_configured(void) { return configured; }

/* ---- EP0 --------------------------------------------------------------- */
static void ctl_send_chunk(void)
{
    uint8_t n = ctl_rem > 64 ? 64 : (uint8_t)ctl_rem;
    memcpy(ep0_in_buf, ctl_ptr, n);
    ctl_ptr += n; ctl_rem -= n;
    in_arm(0, n);
    /* short/equal-final packet ends data stage; then expect OUT status */
    if (n < 64 || ctl_rem == 0) { ctl_state = 1; }   /* still 1; last chunk */
}

static void ctl_send(const uint8_t *p, uint16_t len)
{
    if (len > setup.wLength) len = setup.wLength;
    ctl_ptr = p; ctl_rem = len; ctl_state = 1;
    /* v0.39: no EP0 toggle forcing - hardware manages control toggles
     * (Q4 ledger; the reference stack never touches them either). */
    ctl_zlp_needed = (len < setup.wLength) && (len % 64 == 0) && len;
    ctl_send_chunk();
    out_arm(0);                    /* pre-arm for OUT status stage (ZLP) */
}

static void ctl_zlp_status(void)
{
    st_inset(0, USB_TOGGLE_bm);   /* status stage is DATA1 */
    in_arm(0, 0);
    ctl_state = 3;
}

static void handle_class_request(void)
{
    uint8_t iface = setup.wIndex & 0xFF;
    uint8_t port  = iface >> 1;             /* comm IFs are 0,2,4 */
    if (port >= NUM_CDC) { ep0_stall(); return; }

    switch (setup.bRequest) {
    case 0x20:  /* SET_LINE_CODING: 7-byte OUT data stage */
        ctl_rx_req = 0x20; ctl_rx_if = port;
        /* v0.14: do NOT force the OUT toggle here.  MCC never touches the
         * OUT toggle before a control data stage - hardware manages EP0
         * toggles across the SETUP.  A wrong forced toggle makes the hw
         * ACK-and-DISCARD every data packet as a duplicate, matching the
         * bench signature exactly (clean S/D/Z, CNT=7, untouched buffer). */
        out_arm(0);
        ctl_state = 2;
        return;
    case 0x21:  /* GET_LINE_CODING */
        ctl_send((const uint8_t *)&cdc_line[port], 7);
        return;
    case 0x22:  /* SET_CONTROL_LINE_STATE */
        if (setup.wValue & 1) cdc_dtr |=  (1u << port);
        else                  cdc_dtr &= ~(1u << port);
        ctl_zlp_status();
        return;
    case 0x23:  /* SEND_BREAK */
        cdc_on_break(port, setup.wValue);
        ctl_zlp_status();
        return;
    default:
        ep0_stall();
    }
}

static void handle_setup(void)
{
    memcpy(&setup, ep0_out_buf, 8);
    ctl_state = 0;

    uint8_t type = setup.bmRequestType & 0x60;

    if (type == 0x20) { handle_class_request(); return; }
    if (type != 0x00) { ep0_stall(); return; }

    switch (setup.bRequest) {
    case 6: { /* GET_DESCRIPTOR */
        uint8_t dtype = setup.wValue >> 8, idx = setup.wValue & 0xFF;
        if (dtype == 1)       ctl_send(dev_desc, sizeof dev_desc);
        else if (dtype == 2)  ctl_send(cfg_desc, sizeof cfg_desc);
        else if (dtype == 3 && idx == 3) {
            extern uint8_t serial_desc[];
            ctl_send(serial_desc, serial_desc[0]);   /* runtime iSerial */
        }
        else if (dtype == 3 && idx < str_desc_count)
                              ctl_send(str_desc[idx], str_desc[idx][0]);
        else ep0_stall();
        return; }
    case 5:  /* SET_ADDRESS - latch after status stage */
        pending_addr = setup.wValue & 0x7F;
        ctl_zlp_status();
        return;
    case 9:  /* SET_CONFIGURATION */
        configured = (setup.wValue & 0xFF) ? 1 : 0;
        if (configured) app_eps_config();
        ctl_zlp_status();
        return;
    case 8: { /* GET_CONFIGURATION */
        static uint8_t c; c = configured;
        ctl_send(&c, 1); return; }
    case 0: { /* GET_STATUS: device/interface -> 0; endpoint -> halt bit */
        static uint8_t st[2];
        st[0] = 0; st[1] = 0;
        if ((setup.bmRequestType & 0x1F) == 2) {
            uint8_t ep = setup.wIndex & 0x0F;
            if (ep <= MAXEP)
                st[0] = ((setup.wIndex & 0x80) ? ep_tbl[ep].IN.CTRL
                                                : ep_tbl[ep].OUT.CTRL) & USB_DOSTALL_bm ? 1 : 0;
        }
        ctl_send(st, 2); return; }
    case 1:  /* CLEAR_FEATURE: ENDPOINT_HALT resets stall + toggle (P2b) */
        if ((setup.bmRequestType & 0x1F) == 2 && setup.wValue == 0) {
            uint8_t ep = setup.wIndex & 0x0F;
            if (ep && ep <= MAXEP) {
                if (setup.wIndex & 0x80) {
                    ep_tbl[ep].IN.CTRL &= (uint8_t)~USB_DOSTALL_bm;
                    st_inclr(ep, USB_STALLED_bm | USB_TOGGLE_bm);
                } else {
                    ep_tbl[ep].OUT.CTRL &= (uint8_t)~USB_DOSTALL_bm;
                    st_outclr(ep, USB_STALLED_bm | USB_TOGGLE_bm);
                    out_arm(ep);
                }
            }
        }
        ctl_zlp_status();
        return;
    case 11: /* SET_INTERFACE (alt 0 only) */
    case 3:  /* SET_FEATURE: ack and ignore */
        ctl_zlp_status();
        return;
    default:
        ep0_stall();
    }
}

static void ep0_task(void)
{
    if (ep_tbl[0].OUT.STATUS & USB_EPSETUP_bm) {
        /* v0.12: freeze the bus (global NAK) while we process the SETUP.
         * The host's OUT data stage follows the SETUP within microseconds
         * - without GNAK it lands before we arm and is lost, which the
         * bench showed as a deterministic line-coding corruption. */
        USB0.CTRLB |= USB_GNAK_bm;
        trc('S', ep0_out_buf[1], (uint8_t)ep_tbl[0].OUT.CNT);
        trc('P', (uint8_t)ep_tbl[0].OUT.DATAPTR,
                 (uint8_t)(ep_tbl[0].OUT.DATAPTR >> 8));
        st_outclr(0, USB_EPSETUP_bm | USB_TRNCOMPL_bm);
        st_inclr(0, USB_EPSETUP_bm);            /* MCC acks both dirs */
        ctl_rx_req = 0;                          /* stale OUT-stage tag */
        handle_setup();
        USB0.CTRLB &= (uint8_t)~USB_GNAK_bm;    /* release the bus */
        return;
    }

    switch (ctl_state) {
    case 1:  /* IN data stage in flight */
        if (in_done(0)) {
            st_inclr(0, USB_TRNCOMPL_bm);
            if (ctl_rem) ctl_send_chunk();
            else if (ctl_zlp_needed) { ctl_zlp_needed = 0; in_arm(0, 0); }
            else ctl_state = 4;                 /* wait for OUT status ZLP */
        }
        break;
    case 4:
        if (out_done(0)) {                      /* host status ZLP */
            st_outclr(0, USB_TRNCOMPL_bm);
            out_arm(0);
            ctl_state = 0;
        }
        break;
    case 2:  /* OUT data stage (SET_LINE_CODING payload) */
        /* v0.10: a host retry can land a NEW SETUP (TRNCOMPL set, CNT=8,
         * buffer = setup bytes) between our EPSETUP check and here - that
         * exact corruption was caught on the bench: stored line coding
         * read 21 20 00 00 00 00 07, the SET_LINE_CODING setup packet.
         * Guard 1: pending EPSETUP wins.  Guard 2: exact CNT match. */
        if (ep_tbl[0].OUT.STATUS & USB_EPSETUP_bm) break;
        if (out_done(0)) {
            st_outclr(0, USB_TRNCOMPL_bm);
            trc('D', (uint8_t)ep_tbl[0].OUT.CNT, ep0_out_buf[0]);
            trc('P', (uint8_t)ep_tbl[0].OUT.DATAPTR,
                     (uint8_t)(ep_tbl[0].OUT.DATAPTR >> 8));
            trc('T', ep_tbl[0].OUT.STATUS, ep_tbl[0].IN.STATUS);
            if (ctl_rx_req == 0x20 && ep_tbl[0].OUT.CNT == 7) {
                memcpy(&cdc_line[ctl_rx_if], ep0_out_buf, 7);
                cdc_on_set_line_coding(ctl_rx_if);
            }
            ctl_rx_req = 0;
            out_arm(0);
            ctl_zlp_status();
        }
        break;
    case 3:  /* IN status ZLP in flight */
        if (in_done(0)) {
            st_inclr(0, USB_TRNCOMPL_bm);
            st_inset(0, USB_BUSNAK_bm);
            if (pending_addr) { USB0.ADDR = pending_addr; pending_addr = 0; }
            trc('Z', 0, 0);
            out_arm(0);
            ctl_state = 0;
        }
        break;
    }
}

/* ---- bulk pipes -------------------------------------------------------- */
static uint8_t rx_have[NUM_CDC];   /* bytes pending in bulk_out_buf */
static uint8_t rx_pos [NUM_CDC];
uint16_t cdc_rx_count[NUM_CDC], cdc_tx_count[NUM_CDC];   /* diagnostics */

uint8_t cdc_read(uint8_t port, uint8_t *dst, uint8_t maxlen)
{
    uint8_t ep = 1 + port;
    if (!rx_have[port]) {
        if (!out_done(ep)) return 0;
        st_outclr(ep, USB_TRNCOMPL_bm);
        rx_have[port] = (uint8_t)ep_tbl[ep].OUT.CNT;
        rx_pos[port] = 0;
        if (!rx_have[port]) { out_arm(ep); return 0; }   /* ZLP */
    }
    uint8_t n = rx_have[port] < maxlen ? rx_have[port] : maxlen;
    memcpy(dst, &bulk_out_buf[port][rx_pos[port]], n);
    rx_pos[port] += n; rx_have[port] -= n;
    cdc_rx_count[port] += n;
    if (!rx_have[port]) out_arm(ep);
    return n;
}

bool cdc_write_ready(uint8_t port)
{
    return in_idle(1 + port);
}

bool cdc_write(uint8_t port, const uint8_t *src, uint8_t len)
{
    uint8_t ep = 1 + port;
    if (!in_idle(ep) || len > 64) return false;
    memcpy(bulk_in_buf[port], src, len);
    in_arm(ep, len);
    cdc_tx_count[port] += len;
    return true;
}

/* ---- task -------------------------------------------------------------- */
uint8_t *usb_ep0_out_buf(void) { return ep0_buf; }

void trc_break(uint16_t ms) { trc('B', (uint8_t)(ms >> 8), (uint8_t)ms); }

void usb_task(void)
{
    if (USB0.INTFLAGSA & USB_RESET_bm) {
        USB0.INTFLAGSA = USB_RESET_bm;
        bus_reset();
        return;
    }
    ep0_task();
}
