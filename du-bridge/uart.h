#ifndef UART_H
#define UART_H
#include <stdint.h>
void uart_init(void);
void uart_task(void);
void uart_tick_1ms(void);
uint8_t uart_tunnel_write(uint8_t port, const uint8_t *d, uint8_t n);
uint8_t uart_tunnel_read(uint8_t port, uint8_t *d, uint8_t maxlen);
void uart_set_mode(uint8_t port, uint8_t flags);
void uart_set_updi_mode(uint8_t updi);
uint8_t uart_is_updi_mode(void);
void uart_pintest(uint8_t *res);
void uart_tunnel_status(uint8_t port, uint8_t *rx_avail, uint8_t *tx_free);
extern volatile uint8_t uart_activity;
extern uint8_t synth_break_enabled;
#endif
