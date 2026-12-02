#ifndef USB_H
#define USB_H
#include <stdint.h>
#include <stdbool.h>

#define NUM_CDC 3
/* v0.7 port order (tty suffix on macOS = 2*port+1):
 *   port 0 -> ...11 = UART, port 1 -> ...13 = I2C-CTL, port 2 -> ...15 = UPDI */
#define CDC_UART 0
#define CDC_CTL  1
#define CDC_UPDI 2

typedef struct {
    uint32_t dwDTERate;
    uint8_t  bCharFormat;   /* 0=1 stop, 1=1.5, 2=2 stop */
    uint8_t  bParityType;   /* 0=none 1=odd 2=even 3=mark 4=space */
    uint8_t  bDataBits;     /* 5..8 */
} __attribute__((packed)) cdc_line_coding_t;

void usb_init(void);
void usb_task(void);
bool usb_configured(void);

/* CDC pipe access, polled from the main loop */
uint8_t cdc_read(uint8_t port, uint8_t *dst, uint8_t maxlen); /* returns n */
bool    cdc_write_ready(uint8_t port);                        /* IN ep free  */
bool    cdc_write(uint8_t port, const uint8_t *src, uint8_t len); /* <=64 */

extern cdc_line_coding_t cdc_line[NUM_CDC];
extern uint8_t           cdc_dtr;     /* bit n = DTR of port n */

/* implemented elsewhere; called from EP0 handling */
void cdc_on_set_line_coding(uint8_t port);
void cdc_on_break(uint8_t port, uint16_t duration_ms);

#endif
