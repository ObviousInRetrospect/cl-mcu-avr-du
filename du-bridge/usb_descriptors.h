#ifndef USB_DESCRIPTORS_H
#define USB_DESCRIPTORS_H
#include <stdint.h>
extern const uint8_t dev_desc[18];
extern const uint8_t cfg_desc[9 + 3*66];
extern const uint8_t * const str_desc[7];
extern const uint8_t str_desc_count;
#endif
