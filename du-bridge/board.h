/* board.h - pin plan.
 *
 * Deliberately uses ONLY resources that exist identically on the AVR32DU14,
 * so the CNano AVR64DU32 (EV59F82A) prove-out exercises the final layout:
 *
 *   USART0  ALT3  TX=PD4  RX=PD5   -> general-purpose UART   (CDC port 1)
 *   USART1  ALT2  TX=PD6 (one-wire, LBME+ODME) -> UPDI       (CDC port 0)
 *              PD7 freed by one-wire mode      -> VTG sense (ADC AIN7)
 *   TWI0    ALT3  SDA=PA0 SCL=PA1  -> I2C master/slave       (CDC port 2)
 *   PC3                            -> activity LED (DU14 plan)
 *
 * On the Curiosity Nano the user LED is on PF2 (active low) - we drive BOTH
 * PC3 and PF2 so the same binary shows life on either board.  Verify LED
 * pin against the CNano schematic; PF2 is believed correct but harmless if
 * not.
 */
#ifndef BOARD_H
#define BOARD_H

#define F_CPU 24000000UL

/* --- activity LED ------------------------------------------------------ */
#define LED_STRETCH_MS   100u

static inline void led_init(void)
{
    PORTC.DIRSET = PIN3_bm;
    PORTC.OUTCLR = PIN3_bm;
#ifndef BUILD_DU14
    PORTF.DIRSET = PIN2_bm;     /* CNano LED0, active low */
    PORTF.OUTSET = PIN2_bm;
#endif
}
#ifdef BUILD_DU14
static inline void led_on(void)  { PORTC.OUTSET = PIN3_bm; }
static inline void led_off(void) { PORTC.OUTCLR = PIN3_bm; }
#else
static inline void led_on(void)  { PORTC.OUTSET = PIN3_bm; PORTF.OUTCLR = PIN2_bm; }
static inline void led_off(void) { PORTC.OUTCLR = PIN3_bm; PORTF.OUTSET = PIN2_bm; }
#endif
/* DU14 board r1 note: PD7 is wired as RX2 (two-wire USART1 option), not
 * a vsense divider - cmd 0x30 reads that line; interpret accordingly. */

/* --- UPDI one-wire pin (USART1 ALT2 TX) -------------------------------- */
#define UPDI_PORT        PORTD
#define UPDI_PIN_bm      PIN6_bm
#define UPDI_PINCTRL     PORTD.PIN6CTRL

/* --- UART pins (USART0 ALT3) ------------------------------------------- */
#define UART_PORT        PORTD
#define UART_TX_bm       PIN4_bm
#define UART_RX_bm       PIN5_bm

/* --- I2C pins (TWI0 ALT3) ---------------------------------------------- */
/* PA0=SDA PA1=SCL; also the XTAL pins - fine, DU runs crystal-less USB.   */

/* --- VTG sense --------------------------------------------------------- */
#define VSENSE_AIN       7          /* PD7 = AIN7 */

#endif
