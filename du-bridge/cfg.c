/* cfg.c - persistent identity/config in USERROW (survives chip erase)
 * plus SIGROW-derived default serial.  Serial applies at next enumeration.
 *
 * USERROW layout: [0]'D' [1]'B' [2..13] name (NUL-padded) [14] port mode
 * (0 = UPDI one-wire, 1 = UART2 two-wire, 2 = gpio/adc+alert) [15] OSCHFTUNE
 * [16] led mode [17] autotune [18] pc3 role [19] reset-pin role
 * [20] twi slave addr [21] flags.
 *
 * DU USERROW is FLASH-domain: EEPROM commands return INVALIDCMD.  Write
 * with FLPER (page erase via dummy store) then FLWR word stores. */
#include <avr/io.h>
#include <avr/interrupt.h>
#include <string.h>
#include "cfg.h"

#define CFG_MAGIC0 'D'
#define CFG_MAGIC1 'B'
#define NAME_MAX   12

uint8_t serial_desc[2 + NAME_MAX * 2];   /* USB string descriptor, RAM */

static inline void ccp_spm(volatile uint8_t *reg, uint8_t val)
{
    CPU_CCP = CCP_SPM_gc;
    *reg = val;
}

static const volatile uint8_t *ur = (const volatile uint8_t *)0x1200;
static inline uint8_t cfg_valid(void)
{ return ur[0] == CFG_MAGIC0 && ur[1] == CFG_MAGIC1; }

const char *cfg_name(void)          /* NULL if unset */
{
    static char name[NAME_MAX + 1];
    if (!cfg_valid()) return 0;
    for (uint8_t i = 0; i < NAME_MAX; i++) name[i] = (char)ur[2 + i];
    name[NAME_MAX] = 0;
    return name[0] ? name : 0;
}

uint8_t cfg_mode(void)
{ return (cfg_valid() && ur[14] == 1) ? 1 : 0; }

int8_t cfg_tune(void)               /* persisted OSCHFTUNE, 0 if unset */
{ return cfg_valid() ? (int8_t)ur[15] : 0; }
uint8_t cfg_led(void)               /* persisted LED mode, 0 auto if unset */
{ return (cfg_valid() && ur[16] <= 3) ? ur[16] : 0; }
uint8_t cfg_autotune(void)          /* persisted autotune on/off */
{ return (cfg_valid() && ur[17] == 1) ? 1 : 0; }

/* Hardware topology (bytes 18..21) - describes the PCB this firmware is
 * on, so the same image serves the dev board and a bare DU14 on some
 * other PCB.  Roles without a driver yet are accepted and reported. */
uint8_t cfg_pc3_role(void)   /* 0 led+pps(dev board) 1 led 2 ws2812 3 alert */
{ return (cfg_valid() && ur[18] <= 3) ? ur[18] : 0; }
uint8_t cfg_rst_role(void)   /* 0 reset 1 pps input 2 gpio input  (needs RSTPINCFG=GPIO for 1/2) */
{ return (cfg_valid() && ur[19] <= 2) ? ur[19] : 0; }
uint8_t cfg_twi_addr(void)   /* 7-bit slave address, 0 = slave off */
{ return (cfg_valid() && ur[20] < 0x78) ? ur[20] : 0; }
uint8_t cfg_flags(void)      /* bit0 synth-break off */
{ return cfg_valid() ? ur[21] : 0; }

void cfg_sigrow_hex(char *out)     /* 32 hex chars + NUL */
{
    const volatile uint8_t *sn = &SIGROW.SERNUM0;
    const char hex[] = "0123456789abcdef";
    for (uint8_t i = 0; i < 16; i++) {
        out[2*i] = hex[sn[i] >> 4]; out[2*i+1] = hex[sn[i] & 15];
    }
    out[32] = 0;
}

void cfg_default_id(char *s)       /* "dbXXXXp": fold of factory serial */
{
    const volatile uint8_t *sn = &SIGROW.SERNUM0;
    uint8_t a = 0, b = 0;
    for (uint8_t i = 0; i < 16; i += 2) { a ^= sn[i]; b ^= sn[i + 1]; }
    const char hex[] = "0123456789abcdef";
    s[0] = 'd'; s[1] = 'b';
    s[2] = hex[a >> 4]; s[3] = hex[a & 15];
    s[4] = hex[b >> 4]; s[5] = hex[b & 15];
    s[6] = 'p'; s[7] = 0;          /* trailing letter separates the digit */
}

uint8_t cfg_save(const char *s, uint8_t mode, int8_t tune,
                 uint8_t led, uint8_t autotune)               /* 0 ok */
{
    return cfg_save_topo(s, mode, tune, led, autotune,
                         cfg_pc3_role(), cfg_rst_role(), cfg_twi_addr(), cfg_flags());
}
uint8_t cfg_save_topo(const char *s, uint8_t mode, int8_t tune, uint8_t led,
                      uint8_t autotune, uint8_t pc3, uint8_t rst,
                      uint8_t twi, uint8_t flags)
{
    uint8_t buf[22];
    buf[0] = CFG_MAGIC0; buf[1] = CFG_MAGIC1;
    for (uint8_t i = 0; i < NAME_MAX; i++)
        buf[2 + i] = (uint8_t)(s && s[i] ? s[i] : 0);
    buf[14] = mode; buf[15] = (uint8_t)tune; buf[16] = led; buf[17] = autotune;
    buf[18] = pc3; buf[19] = rst; buf[20] = twi; buf[21] = flags;

    volatile uint16_t *w = (volatile uint16_t *)0x1200;
    NVMCTRL.STATUS = 0;
    cli();
    ccp_spm(&NVMCTRL.CTRLA, NVMCTRL_CMD_FLPER_gc);
    w[0] = 0xFFFF;                             /* dummy store = erase */
    while (NVMCTRL.STATUS & NVMCTRL_FLBUSY_bm) { }
    ccp_spm(&NVMCTRL.CTRLA, NVMCTRL_CMD_NONE_gc);
    ccp_spm(&NVMCTRL.CTRLA, NVMCTRL_CMD_FLWR_gc);
    for (uint8_t i = 0; i < sizeof buf; i += 2) {
        w[i / 2] = (uint16_t)(buf[i] | ((uint16_t)buf[i + 1] << 8));
        while (NVMCTRL.STATUS & NVMCTRL_FLBUSY_bm) { }
    }
    uint8_t err = NVMCTRL.STATUS & 0x70;
    ccp_spm(&NVMCTRL.CTRLA, NVMCTRL_CMD_NONE_gc);
    sei();
    return err;
}

void cfg_build_serial(void)
{
    char s[NAME_MAX + 1];
    const char *nm = cfg_name();
    if (nm) { strncpy(s, nm, NAME_MAX); s[NAME_MAX] = 0; }
    else    { cfg_default_id(s); }
    uint8_t n = (uint8_t)strlen(s);
    serial_desc[0] = (uint8_t)(2 + 2 * n);
    serial_desc[1] = 3;
    for (uint8_t i = 0; i < n; i++) {
        serial_desc[2 + 2 * i] = (uint8_t)s[i];
        serial_desc[3 + 2 * i] = 0;
    }
}
