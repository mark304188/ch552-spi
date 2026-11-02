/*==========================================================================*
 * i2c.c - software I2C master (24Cxx EEPROM support)
 *
 * Bit-banged on the SPI pins: SDA = P1.5 (MOSI), SCL = P1.7 (SCK).
 * Both are switched to the CH552 quasi-bidirectional mode, which the
 * datasheet describes as "open drain with an internal pull-up" - the only
 * way to get a bidirectional bus on a board that has no external pull-ups.
 *
 * Timing: each half bit is ~240 CPU cycles, so roughly 50 kHz at
 * Fsys = 24 MHz and 25 kHz at 12 MHz.  That is inside the 100 kHz limit of
 * the slowest 24C01/02/04/08/16 parts and leaves margin for the weak
 * internal pull-up; there is no lower bound on I2C.  Clock stretching is handled by
 * waiting (bounded) for SCL to actually read high after releasing it.
 *==========================================================================*/

#include <ch552.h>
#include <stdint.h>

#include "board.h"
#include "debug.h"
#include "i2c.h"

/* SDA/SCL share the SPI data/clock pins. */
#define I2C_SDA bMOSI /* P1.5 */
#define I2C_SCL bSCK  /* P1.7 */

/* Address pins (see i2c.h) and the write-protect pin. */
#define I2C_A0_MASK BOARD_CS_MASK /* P1.4 */
#define I2C_A1_MASK bMISO         /* P1.6 */
#define I2C_A2_MASK 0x04u         /* P3.2 */
#define I2C_WP_MASK 0x10u         /* P3.4 */

/* iRAM is full (see AGENTS.md constraint 6): every loop counter lives in
 * the indirect area instead of the static DSEG frame SDCC would allocate. */
static __idata uint8_t i2c_i;
static __idata uint8_t i2c_v;
static __idata uint8_t i2c_spins;
static __idata uint8_t i2c_tries;

/* One half bit: dec+jnz is 3 cycles per iteration on the E8051 core. */
static void i2c_delay(void)
{
    __asm
        push acc
        mov  a, #80
00001$:
        dec  a
        jnz  00001$
        pop  acc
    __endasm;
}

static void sda_release(void)
{
    P1 |= I2C_SDA;
}

static void sda_low(void)
{
    P1 &= (uint8_t)~I2C_SDA;
}

/* Release SCL and wait until it really is high (clock stretching). */
static void scl_release_wait(void)
{
    i2c_spins = 200;

    P1 |= I2C_SCL;
    while (!(P1 & I2C_SCL)) {
        if (--i2c_spins == 0) {
            break;
        }
    }
    i2c_delay();
}

void i2c_begin(uint8_t dev7)
{
    /* Detach the SPI peripheral from the shared pins first: SPI0_CTRL's
     * SCK/MOSI output enables keep driving P1.7/P1.5 regardless of the
     * GPIO mode, so SCL would stay at the mode-0 idle level (low) and the
     * bus would never clock.  spi_init() re-enables them in i2c_end(). */
    SPI0_CTRL = 0;

    /* SDA/SCL: quasi-bidirectional (open drain + internal pull-up). */
    P1_MOD_OC |= (uint8_t)(I2C_SDA | I2C_SCL);
    P1_DIR_PU |= (uint8_t)(I2C_SDA | I2C_SCL);
    P1 |= (uint8_t)(I2C_SDA | I2C_SCL); /* idle high */

    /* A0/A1: plain push-pull outputs, driven from the address. */
    P1_MOD_OC &= (uint8_t)~(I2C_A0_MASK | I2C_A1_MASK);
    P1_DIR_PU |= (uint8_t)(I2C_A0_MASK | I2C_A1_MASK);
    if (dev7 & 0x01u) {
        P1 |= I2C_A0_MASK;
    } else {
        P1 &= (uint8_t)~I2C_A0_MASK;
    }
    if (dev7 & 0x02u) {
        P1 |= I2C_A1_MASK;
    } else {
        P1 &= (uint8_t)~I2C_A1_MASK;
    }

    /* A2: push-pull.  WP: push-pull low (writes enabled). */
    P3_MOD_OC &= (uint8_t)~(I2C_A2_MASK | I2C_WP_MASK);
    P3_DIR_PU |= (uint8_t)(I2C_A2_MASK | I2C_WP_MASK);
    if (dev7 & 0x04u) {
        P3 |= I2C_A2_MASK;
    } else {
        P3 &= (uint8_t)~I2C_A2_MASK;
    }
    P3 &= (uint8_t)~I2C_WP_MASK;
}

void i2c_end(void)
{
    /* Leave the bus idle, then restore the board's flash idle levels.
     * spi_init() still has to run afterwards to restore the SPI pin mux. */
    P1 |= (uint8_t)(I2C_SDA | I2C_SCL);
    board_gpio_write(0, 1); /* A2/!WP back high */
    board_gpio_write(1, 1); /* !HOLD high      */
}

void i2c_start(void)
{
    sda_release();
    scl_release_wait();
    sda_low();
    i2c_delay();
    P1 &= (uint8_t)~I2C_SCL;
    i2c_delay();
}

void i2c_stop(void)
{
    sda_low();
    i2c_delay();
    scl_release_wait();
    sda_release();
    i2c_delay();
}

uint8_t i2c_tx(uint8_t b)
{
    uint8_t ack;

    for (i2c_i = 0; i2c_i < 8; i2c_i++) {
        if (b & 0x80u) {
            sda_release();
        } else {
            sda_low();
        }
        b <<= 1;
        i2c_delay();
        scl_release_wait();
        P1 &= (uint8_t)~I2C_SCL;
        i2c_delay();
    }

    /* Ninth clock: release SDA and sample the slave's ACK. */
    sda_release();
    i2c_delay();
    scl_release_wait();
    ack = (P1 & I2C_SDA) ? 0 : 1;
    P1 &= (uint8_t)~I2C_SCL;
    i2c_delay();
    return ack;
}

uint8_t i2c_rx(uint8_t ack)
{
    sda_release();
    i2c_v = 0;
    for (i2c_i = 0; i2c_i < 8; i2c_i++) {
        i2c_delay();
        scl_release_wait();
        i2c_v = (uint8_t)((i2c_v << 1) | ((P1 & I2C_SDA) ? 1 : 0));
        P1 &= (uint8_t)~I2C_SCL;
        i2c_delay();
    }

    if (ack) {
        sda_low();
    } else {
        sda_release();
    }
    i2c_delay();
    scl_release_wait();
    P1 &= (uint8_t)~I2C_SCL;
    i2c_delay();
    sda_release();
    return i2c_v;
}

uint8_t i2c_probe(uint8_t dev7)
{
    uint8_t ack;

    i2c_start();
    ack = i2c_tx((uint8_t)(dev7 << 1));
    i2c_stop();
    return ack;
}

uint8_t i2c_wait_ready(uint8_t dev7)
{
    /* 100 x 100 us = 10 ms, covers the 5 ms write cycle.  Uses its own
     * counter: i2c_spins belongs to scl_release_wait(). */
    i2c_tries = 100;
    while (i2c_tries--) {
        if (i2c_probe(dev7)) {
            return 1;
        }
        mDelayuS(100);
    }
    return 0;
}
