# M5Stack StickS3

Board-specific GhostESP target for the M5Stack StickS3 (ESP32-S3-PICO-1-N8R8).

## Board wiring

- LCD: ST7789P3, 135x240; MOSI 39, SCLK 40, DC 45, CS 41, reset 21, backlight 38.
- Internal I2C: SDA 47, SCL 48; M5PM1 at 0x6E and ES8311 at 0x18.
- Navigation: KEY1 GPIO11 and KEY2 GPIO12, active low.
- I2S0 speaker: MCLK 18, DOUT 14, BCLK 17, LRCK 15.

## Boot diagnostics

The StickS3 boot hook probes and wakes M5PM1, enables L3B through PM1 PYG2, configures the ST7789P3 panel using M5GFX-derived parameters, and plays a brief original retro chime through ES8311. The chime is an original test tone sequence, not a copied Windows XP recording.

The boot chime is a diagnostic only: a successful CI build does not prove that the physical LCD, codec, amplifier, or buttons work. Confirm those on the device after flashing.
