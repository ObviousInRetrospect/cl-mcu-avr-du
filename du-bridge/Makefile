# du-bridge - dual-target: AVR64DU32 CNano and AVR32DU14 board
CC      = avr-gcc
OBJCOPY = avr-objcopy
ARCH    = -mmcu=avrxmega2
CF      = $(ARCH) -DF_CPU=24000000UL -Os -std=gnu11 -Wall -Wextra \
          -ffunction-sections -fdata-sections -Iinclude -I.
SRC     = main.c cfg.c usb.c usb_descriptors.c uart.c i2c.c crt0.S

all: du-bridge-du32.hex du-bridge-du14.hex

du-bridge-du32.elf: $(SRC)
	$(CC) $(CF) -nostartfiles -Wl,--gc-sections -Wl,-Tdata=0x806000 $(SRC) -o $@
du-bridge-du14.elf: $(SRC)
	$(CC) $(CF) -DBUILD_DU14 -nostartfiles -Wl,--gc-sections -Wl,-Tdata=0x807000 $(SRC) -o $@

%.hex: %.elf
	$(OBJCOPY) -O ihex -R .eeprom $< $@
	avr-size $<

flash-du32: du-bridge-du32.hex
	pymcuprog write -t nedbg -d avr64du32 --erase --verify -f $<
# DU14 via any SerialUPDI adapter (another du-bridge works):
#   pymcuprog write -t uart -u /dev/cu.usbmodemXXXX5 -d avr32du14 --erase --verify -f du-bridge-du14.hex
# needs ../tools/avr32du14.py in pymcuprog/deviceinfo/devices/

clean:
	rm -f *.elf *.hex
.PHONY: all clean flash-du32
