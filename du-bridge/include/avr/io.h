/* io.h shim: this toolchain (avr-gcc 7.3 / avr-libc 2.0, -mmcu=avrxmega2)
 * predates the AVR DU family, so we shadow <avr/io.h> and pull in the
 * vendored Microchip device header directly.  Everything else from
 * avr-libc (interrupt.h, sfr_defs.h, common.h) works unmodified.
 *
 * When building with a DU-aware toolchain (MPLAB X / xc8-avr / avr-gcc +
 * AVR-Du_DFP), delete this directory and build with -mmcu=avr64du32.
 */
#ifndef _AVR_IO_H_
#define _AVR_IO_H_ 1

#include <avr/sfr_defs.h>

#ifdef BUILD_DU14
#  ifndef __AVR_AVR32DU14__
#  define __AVR_AVR32DU14__ 1
#  endif
#  include "../../ioavr32du14.h"
#else
#  ifndef __AVR_AVR64DU32__
#  define __AVR_AVR64DU32__ 1
#  endif
#  include "../../ioavr64du32.h"
#endif

#include <avr/common.h>   /* SP/SREG fallbacks (guarded, harmless) */
#include <avr/version.h>

#endif /* _AVR_IO_H_ */
