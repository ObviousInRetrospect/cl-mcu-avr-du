/* main.c - du-bridge: 3xCDC composite (UPDI / UART / I2C-CTL)
 * Prove-out target: AVR64DU32 Curiosity Nano (EV59F82A)
 * Final target:     AVR32DU14 (identical peripheral/pin usage)
 */
#include <avr/io.h>
#include <avr/interrupt.h>
#include "board.h"
#include "usb.h"
#include "uart.h"
#include "i2c.h"
#include "cfg.h"

volatile uint16_t ms_ticks;
volatile uint32_t uptime_ms;
/* LED modes (CTL 0x31): 0=auto (heartbeat/activity), 1=forced on,
 * 2=forced off, 3=released - PC3 as input, hardware PPS_B drives the
 * LED through R9 and the pin can be read/timestamped. */
volatile uint8_t led_mode;

/* PPS measurement via hardware capture (v0.34): PC3 rising edge ->
 * PORTC EVGEN0 -> EVSYS channel 0 -> TCB1 input capture.  The timestamp
 * is latched by silicon (no ISR latency in the measurement); TCB1 OVF
 * extends the 16-bit counter to 32 bits.  Period of 24,000,000 ticks =
 * 0 ppm; 24 ticks = 1 ppm.  Only meaningful in led_mode 3 (pps), when
 * PC3 is an input and PPS_B reaches it through R9. */
volatile uint32_t pps_period;           /* latest */
volatile int32_t  pps_dev_sum;          /* sum of (period - 24e6): hours of headroom */
volatile uint32_t pps_min = 0xFFFFFFFF, pps_max;
volatile uint16_t pps_count, pps_n;     /* edges seen, periods averaged */
volatile uint32_t pps_jit_sum;          /* sum |period[i]-period[i-1]| */
volatile uint16_t pps_jit_n;
static uint32_t pps_prev_period;
static volatile uint16_t tcb1_hi;
static uint32_t pps_last_ts;
ISR(TCB1_INT_vect)
{
    uint8_t f = TCB1.INTFLAGS;
    if (f & TCB_OVF_bm) { tcb1_hi++; TCB1.INTFLAGS = TCB_OVF_bm; }
    if (f & TCB_CAPT_bm) {
        uint16_t lo = TCB1.CCMP;               /* reading CCMP clears CAPT */
        uint16_t hi = tcb1_hi;
        /* capture just before an unserviced wrap: CCMP small, OVF pending */
        if ((TCB1.INTFLAGS & TCB_OVF_bm) && lo < 0x8000) hi++;
        uint32_t ts = ((uint32_t)hi << 16) | lo;
        if (pps_last_ts) {
            uint32_t p = ts - pps_last_ts;
            pps_period = p;
            pps_dev_sum += (int32_t)p - 24000000L; pps_n++;
            if (pps_prev_period) {
                uint32_t d = p > pps_prev_period ? p - pps_prev_period : pps_prev_period - p;
                pps_jit_sum += d; pps_jit_n++;
            }
            pps_prev_period = p;
            if (p < pps_min) pps_min = p;
            if (p > pps_max) pps_max = p;
        }
        pps_last_ts = ts;
        pps_count++;
    }
}
void pps_reset_stats(void)
{
    cli();
    pps_dev_sum = 0; pps_n = 0; pps_min = 0xFFFFFFFF; pps_max = 0; pps_period = 0;
    pps_jit_sum = 0; pps_jit_n = 0; pps_prev_period = 0;
    sei();
}
uint8_t pps_source;    /* 0 = PC3 (through R9 from PPS_B), 1 = PF6 (reset pin as GPIO) */
void pps_enable(uint8_t on)
{
    pps_last_ts = 0; pps_count = 0;
    pps_reset_stats();
    if (on) {
        if (pps_source == 1) {
            PORTF.EVGENCTRLA = PORT_EVGEN0SEL_PIN6_gc;        /* PF6 -> EVGEN0 */
            EVSYS.CHANNEL0   = EVSYS_CHANNEL_PORTF_EVGEN0_gc;
        } else {
            PORTC.EVGENCTRLA = PORT_EVGEN0SEL_PIN3_gc;        /* PC3 -> EVGEN0 */
            EVSYS.CHANNEL0   = EVSYS_CHANNEL_PORTC_EVGEN0_gc;
        }
        EVSYS.USERTCB1CAPT = EVSYS_USER_CHANNEL0_gc;
        TCB1.CTRLB  = TCB_CNTMODE_CAPT_gc;
        TCB1.EVCTRL = TCB_CAPTEI_bm;                           /* rising edge */
        TCB1.CNT = 0; tcb1_hi = 0;
        TCB1.INTFLAGS = TCB_CAPT_bm | TCB_OVF_bm;
        TCB1.INTCTRL = TCB_CAPT_bm | TCB_OVF_bm;
        TCB1.CTRLA  = TCB_CLKSEL_DIV1_gc | TCB_ENABLE_bm;
    } else {
        TCB1.CTRLA = 0; TCB1.INTCTRL = 0;
        EVSYS.USERTCB1CAPT = 0;
    }
}

/* warm-boot detector: .noinit survives soft restarts (e.g. a stray
 * interrupt vectoring back to reset) but not power-on. */
uint16_t boot_count __attribute__((section(".noinit")));
static uint16_t boot_magic __attribute__((section(".noinit")));
uint8_t rst_flags;

static inline void ccp_write(volatile uint8_t *reg, uint8_t val)
{
    CPU_CCP = CCP_IOREG_gc;
    *reg = val;
}

static void clock_init(void)
{
    /* 24 MHz internal osc, autotuned to USB SOF: crystal-less full speed.
     * v0.2 fix: v0.1 waited on OSCHFSTATUS bit0 = ATSYNC (autotune LOCK),
     * which can only assert once USB SOFs arrive - i.e. after ATTACH -
     * so boot deadlocked before USB init.  Wait for oscillator-stable
     * (MCLKSTATUS.OSCHFS) instead; autotune locks on its own later. */
    /* v0.4: match Microchip's shipping MCC config for this board exactly:
     * 24 MHz on factory trim, AUTOTUNE OFF.  (v0.2/0.3 enabled SOF
     * autotune before any SOFs exist - suspected of parking the osc
     * off-frequency.  Factory trim is within USB FS tolerance; autotune
     * can be revisited once enumeration works.) */
    ccp_write(&CLKCTRL.OSCHFCTRLA,
              CLKCTRL_FRQSEL_24M_gc | CLKCTRL_AUTOTUNE_OFF_gc);
    ccp_write(&CLKCTRL.MCLKCTRLB, 0);              /* no prescaler */
    while (!(CLKCTRL.MCLKSTATUS & CLKCTRL_OSCHFS_bm)) { }
}

static void tick_init(void)
{
    TCB0.CCMP = (F_CPU / 1000) - 1;                /* 1 ms */
    TCB0.CTRLB = 0;                                /* periodic int mode */
    TCB0.CTRLA = TCB_CLKSEL_DIV1_gc | TCB_ENABLE_bm;
}

int main(void)
{
    rst_flags = RSTCTRL.RSTFR;
    RSTCTRL.RSTFR = 0xFF;
    if (boot_magic != 0xB007) { boot_magic = 0xB007; boot_count = 0; }
    boot_count++;
    GPR_GPR0 = 0xA5; GPR_GPR1 = 0x5A; GPR_GPR2 = 0xC3; GPR_GPR3 = 0x3C;  /* canaries */
    clock_init();
    tick_init();
    led_init();
    uart_init();
    i2c_init();
    cfg_build_serial();
    uart_set_updi_mode(cfg_mode() == 0);
    { int8_t t = cfg_tune(); if (t) { uint8_t tv = (uint8_t)t & CLKCTRL_TUNE_gm;
        CPU_CCP = CCP_IOREG_gc; CLKCTRL.OSCHFTUNE = tv; } }
    usb_init();
    sei();

    uint16_t led_until = 0;
    uint8_t  led_lit = 0;
    uint8_t  autotune_applied = 0;

    /* topology: reset pin as PPS input needs the RSTPINCFG fuse = GPIO
     * (set with the programmer; firmware can only read it) */
    if (cfg_rst_role() == 1 && !(FUSE.SYSCFG0 & FUSE_RSTPINCFG_bm)) {
        pps_source = 1;
        PORTF.DIRCLR = PIN6_bm;
        pps_enable(1);                            /* PPS capture always on */
    }
    if (cfg_flags() & 1) synth_break_enabled = 0;
    led_mode = cfg_led();                         /* persisted LED mode */
    if (cfg_pc3_role() != 0 && led_mode == 3) led_mode = 0;   /* pps only on the dev board role */
    if (led_mode == 3) { PORTC.DIRCLR = PIN3_bm; pps_enable(1); }

    for (;;) {
        usb_task();

        if (TCB0.INTFLAGS & TCB_CAPT_bm) {         /* 1 ms housekeeping */
            TCB0.INTFLAGS = TCB_CAPT_bm;
            ms_ticks++; uptime_ms++;
            uart_tick_1ms();
            if (led_mode) {
                /* non-auto modes: main loop keeps hands off the LED */
            } else if (!usb_configured()) {
                /* boot heartbeat: 2 Hz blink = alive but not enumerated */
                if (ms_ticks & 0x100) led_on(); else led_off();
                led_lit = 0;
            } else if (led_lit &&
                       (uint16_t)(led_until - ms_ticks) > LED_STRETCH_MS) {
                led_off(); led_lit = 0;
            }
        }

        if (!led_mode && usb_configured() && uart_activity) {
            uart_activity = 0;
            led_on(); led_lit = 1;
            led_until = ms_ticks + LED_STRETCH_MS;
        }

        if (usb_configured()) {
            if (!autotune_applied) {              /* only once SOFs exist */
                autotune_applied = 1;
                if (cfg_autotune()) {
                    uint8_t v = (CLKCTRL.OSCHFCTRLA & (uint8_t)~0x03) | CLKCTRL_AUTOTUNE_SOF_gc;
                    CPU_CCP = CCP_IOREG_gc; CLKCTRL.OSCHFCTRLA = v;
                }
            }
            uart_task();
            i2c_task();
        }
    }
}
