/*==========================================================================*
 * i2c.h - software I2C master for 24Cxx EEPROMs in the SPI socket
 *
 * The 8-pin socket is shared between 25-series (SPI) and 24-series (I2C)
 * parts, and the pinout happens to land on usable CH552 pins:
 *
 *     socket pin 24Cxx   CH552   note
 *     ---------- ------  ------  -------------------------------------
 *         5      SDA     P1.5    MOSI pin, quasi-bidirectional + pull-up
 *         6      SCL     P1.7    SCK pin,  quasi-bidirectional + pull-up
 *         1      A0      P1.4    CS pin, driven as a plain output
 *         2      A1      P1.6    MISO pin, driven as a plain output
 *         3      A2      P3.2    /WP pin, driven as a plain output
 *         7      WP      P3.4    /HOLD pin, driven low while writing
 *
 * There are no external pull-ups on the board, so SDA/SCL use the CH552
 * quasi-bidirectional mode (MOD_OC=1, DIR_PU=1: open drain with the
 * internal pull-up).  100 kHz-class timing only; see i2c.c.
 *==========================================================================*/

#ifndef __I2C_H__
#define __I2C_H__

#include <stdint.h>

/* Take the shared pins over for I2C.  dev7 is the 7-bit device address
 * (1010 A2 A1 A0); its low three bits drive the address pins, so the part
 * answers at that address.  WP is driven low (writes enabled). */
void i2c_begin(uint8_t dev7);

/* Release the bus and hand the pins back to the board's idle state.  The
 * caller still has to re-run spi_init() to restore the SPI pin mux. */
void i2c_end(void);

void i2c_start(void);
void i2c_stop(void);

/* Send one byte, return 1 if the slave acknowledged. */
uint8_t i2c_tx(uint8_t b);

/* Receive one byte.  ack: 1 = master ACK (more bytes follow), 0 = NACK. */
uint8_t i2c_rx(uint8_t ack);

/* Address probe: 1 if a device answers at dev7. */
uint8_t i2c_probe(uint8_t dev7);

/* Wait until the EEPROM finishes its internal write cycle (ACK polling).
 * Returns 1 when ready, 0 on timeout (~5 ms). */
uint8_t i2c_wait_ready(uint8_t dev7);

#endif /* __I2C_H__ */
