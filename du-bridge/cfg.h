#ifndef CFG_H
#define CFG_H
#include <stdint.h>
extern uint8_t serial_desc[];
const char *cfg_name(void);
uint8_t cfg_mode(void);
uint8_t cfg_save(const char *s, uint8_t mode, int8_t tune, uint8_t led, uint8_t autotune);
uint8_t cfg_led(void);
uint8_t cfg_pc3_role(void);
uint8_t cfg_rst_role(void);
uint8_t cfg_twi_addr(void);
uint8_t cfg_flags(void);
uint8_t cfg_save_topo(const char *s, uint8_t mode, int8_t tune, uint8_t led,
                      uint8_t autotune, uint8_t pc3, uint8_t rst,
                      uint8_t twi, uint8_t flags);
uint8_t cfg_autotune(void);
int8_t cfg_tune(void);
void cfg_build_serial(void);
void cfg_default_id(char *s);
void cfg_sigrow_hex(char *out);
#endif
