/* usb_descriptors.c - composite: 3x CDC-ACM behind Interface Association
 * Descriptors.  EP map (fits DU14/DU32 identically, 7 of 16 addresses):
 *   EP0     control 64
 *   EP1-3   bulk IN/OUT pairs, 64 B    (UPDI, UART, I2C-CTL)
 *   EP4-6   interrupt IN notifications, 8 B
 *
 * VID/PID 0x1209/0x0001 is the pid.codes TEST pair: fine on your bench,
 * not allowed to ship.  Get a real pid.codes PID (free) before releasing.
 */
#include <avr/io.h>
#include "usb.h"
#include "usb_descriptors.h"

#define LE16(x) ((x) & 0xFF), ((x) >> 8)

const uint8_t dev_desc[18] = {
    18, 1, LE16(0x0200),
    0xEF, 0x02, 0x01,          /* composite w/ IAD */
    64,                        /* EP0 size */
    LE16(0x1209), LE16(0x0001),/* pid.codes test PID - bench only! */
    LE16(0x0100),
    1, 2, 3,                   /* iManufacturer, iProduct, iSerial */
    1
};

/* one CDC function = IAD + comm IF (hdr+call mgmt+ACM+union, int EP)
 *                  + data IF (bulk OUT, bulk IN)  = 66 bytes            */
#define CDC_FUNC(if0, str, epnote, epbulk)                                 \
    /* IAD */                                                              \
    8, 11, (if0), 2, 0x02, 0x02, 0x00, (str),                              \
    /* comm interface */                                                   \
    9, 4, (if0), 0, 1, 0x02, 0x02, 0x00, (str),                            \
    5, 0x24, 0x00, LE16(0x0110),        /* header */                       \
    5, 0x24, 0x01, 0x00, (uint8_t)((if0)+1), /* call mgmt */               \
    4, 0x24, 0x02, 0x02,                /* ACM: line coding + break */     \
    5, 0x24, 0x06, (if0), (uint8_t)((if0)+1), /* union */                  \
    7, 5, (uint8_t)(0x80|(epnote)), 0x03, LE16(8), 16, /* int IN */        \
    /* data interface */                                                   \
    9, 4, (uint8_t)((if0)+1), 0, 2, 0x0A, 0x00, 0x00, (str),               \
    7, 5, (epbulk),              0x02, LE16(64), 0,    /* bulk OUT */      \
    7, 5, (uint8_t)(0x80|(epbulk)), 0x02, LE16(64), 0  /* bulk IN  */

const uint8_t cfg_desc[9 + 3*66] = {
    9, 2, LE16(9 + 3*66), 6, 1, 0, 0x80, 50,   /* bus powered, 100 mA */
    CDC_FUNC(0, 4, 4, 1),      /* UART    : IF0/1, note EP4, bulk EP1 */
    CDC_FUNC(2, 5, 5, 2),      /* I2C-CTL : IF2/3, note EP5, bulk EP2 */
    CDC_FUNC(4, 6, 6, 3),      /* UPDI    : IF4/5, note EP6, bulk EP3 */
};

/* string descriptors (UTF-16LE) */
#define STRDESC(name, chars...) static const uint8_t name[] = { \
    sizeof((uint8_t[]){chars})+2, 3, chars }
#define U(c) (c), 0

static const uint8_t str_lang[] = { 4, 3, 0x09, 0x04 };
STRDESC(str_mfg,  U('p'),U('r'),U('o'),U('t'),U('o'),U('f'),U('a'),U('b'));
STRDESC(str_prod, U('D'),U('U'),U(' '),U('b'),U('r'),U('i'),U('d'),U('g'),U('e'));
#ifdef BUILD_DU14
STRDESC(str_ser,  U('D'),U('U'),U('1'),U('4'),U('B'),U('R'),U('I'),U('D'),U('G'),U('E'));
#else
STRDESC(str_ser,  U('D'),U('U'),U('3'),U('2'),U('P'),U('R'),U('O'),U('T'),U('O'),U('1'));
#endif
STRDESC(str_updi, U('U'),U('P'),U('D'),U('I'));
STRDESC(str_uart, U('U'),U('A'),U('R'),U('T'));
STRDESC(str_ctl,  U('I'),U('2'),U('C'),U('-'),U('C'),U('T'),U('L'));

const uint8_t * const str_desc[7] = {
    str_lang, str_mfg, str_prod, str_ser, str_uart, str_ctl, str_updi
};
const uint8_t str_desc_count = 7;
