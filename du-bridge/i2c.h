#ifndef I2C_H
#define I2C_H
#include <stdint.h>
void i2c_init(void);
void i2c_task(void);
uint16_t vsense_read_mv(void);
#endif
