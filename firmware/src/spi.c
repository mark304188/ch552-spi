/*==========================================================================*
 * spi.c - CH552 hardware SPI0 master driver
 *
 * Completion detection
 * --------------------
 * The CH552 SPI0 status register exposes two candidate "byte done" bits:
 *
 *   S0_FREE    no shift in progress (documented as the master-mode way to
 *              wait for a byte, and what the vendor SDK uses)
 *   S0_R_FIFO  receive FIFO count
 *
 * S0_R_FIFO turned out to be unreliable in master mode on real hardware:
 * polling it hangs forever, because the FIFO counters are only maintained
 * for slave mode.  The loops below therefore wait on S0_FREE, exactly like
 * CH554SPIMasterWrite/Read in the WCH SDK.
 *
 * Dead-bus protection
 * -------------------
 * A failed SPI transfer must never wedge the bridge, so the first byte of
 * every transfer is waited for with a bounded spin.  If it times out the
 * function gives up and sets spi_bus_ok = 0, which the protocol layer turns
 * into an error reply.  The remaining bytes use the tight unbounded loop,
 * because a bus that clocked the first byte will clock the rest.
 *
 * Cycle budget: one byte at SCK = Fsys/4 is 32 Fsys cycles, and the tight
 * loop costs about 15, so the SPI clock, not the CPU, is the limit.
 *==========================================================================*/

#include <ch552.h>
#include <stdint.h>

#include "spi.h"
#include "board.h"

/* Pins owned by SPI0: P1.7 SCK, P1.6 MISO, P1.5 MOSI, plus the software
 * chip select from board.h. */
#define SPI_PIN_MASK (bSCK | bMISO | bMOSI | BOARD_CS_MASK)

/* Base SPI control word for 3-wire master mode with the outputs enabled.
 * bS0_MISO_OE stays 0 because MISO is an input in master mode. */
#define SPI_CTRL_BASE (bS0_SCK_OE | bS0_MOSI_OE)

/* Cleared when a transfer had to be abandoned (dead bus). */
uint8_t spi_bus_ok;

/* Wait for the shift engine to go idle.  Returns 0 on timeout. */
static uint8_t spi_wait_idle(void)
{
    uint16_t spins = 2000;

    while (S0_FREE == 0) {
        if (--spins == 0) {
            return 0;
        }
    }
    return 1;
}

void spi_init(uint8_t ck_se, uint8_t mode3)
{
    /* Flush the FIFOs and clear the slave-only flag bits. */
    SPI0_CTRL = bS0_CLR_ALL;
    SPI0_STAT = 0xFF; /* write 1 clears the RW flag bits */

    SPI0_SETUP = 0; /* master mode, MSB first, interrupts off */
    SPI0_CK_SE = ck_se;

    /* Mode 0 (idle low) or mode 3 (idle high). */
    if (mode3) {
        SPI0_CTRL = SPI_CTRL_BASE | bS0_MST_CLK;
    } else {
        SPI0_CTRL = SPI_CTRL_BASE;
    }

    /* Push-pull outputs for SCK/MOSI/CS, floating input for MISO (the
     * datasheet asks for MISO without a pull-up). */
    P1_MOD_OC &= ~(uint8_t)SPI_PIN_MASK;
    P1_DIR_PU |= (uint8_t)SPI_PIN_MASK;
    P1_DIR_PU &= ~(uint8_t)bMISO;

    CS_DEASSERT();
    spi_bus_ok = 1;
}

void spi_flush(void)
{
    SPI0_CTRL |= bS0_CLR_ALL;
    SPI0_CTRL &= ~(uint8_t)bS0_CLR_ALL;
}

/* Send one byte, discarding the reply, with the dead-bus guard applied to
 * every byte (used for the short command/address prefixes). */
uint8_t spi_put(uint8_t dat)
{
    SPI0_DATA = dat;
    if (!spi_wait_idle()) {
        spi_bus_ok = 0;
        return 0;
    }
    SPI0_DATA; /* drain */
    return 1;
}

uint8_t spi_xfer(uint8_t dat)
{
    SPI0_DATA = dat;
    if (!spi_wait_idle()) {
        spi_bus_ok = 0;
        return 0xFF;
    }
    return SPI0_DATA;
}

/* Scratch for the hand-written loop below: __asm blocks can only
 * reference static/global symbols, so the loop state (pointer low/high,
 * remaining count) lives here.  Filled once per packet, not per byte. */
static uint8_t spi_wr_lo;
static uint8_t spi_wr_hi;
static uint8_t spi_wr_cnt;

void spi_write(const uint8_t __xdata *buf, uint8_t len)
{
    /* C driver + hand-written inner loop.  Whole-function __asm variants
     * all corrupted the transfer even when the loop body was a
     * byte-for-byte copy of the SDCC code: without a C body SDCC does
     * not emit the calling-convention prologue the callers rely on, so
     * the two sides disagree about live registers.  Keeping the C frame
     * (SDCC handles parameters and register saving) and only writing
     * the per-byte body in assembly works correctly.
     *
     * Prefetch variant: the next byte is only FETCHED while the current
     * one shifts; the SPI0_DATA write happens after S0_FREE confirms the
     * current byte is done, so a second byte is never queued behind a
     * shifting one.
     *
     * A tx-FIFO variant was measured and rejected: polling S0_T_FIFO
     * right after the SPI0_DATA write never blocks (the FIFO count, like
     * S0_FREE, only updates some cycles after the write), so two bytes
     * got written back to back and only every second one reached the bus
     * (45.2 us/packet of half-data, verify failed from +0x2).  Making it
     * work would need the same "wait for the bit to first go active, then
     * go idle" treatment as S0_FREE; the prefetch version above is
     * simpler and already within ~20% of the pure shift time. */
    uint8_t n = len;

    if (n == 0) {
        return;
    }

    SPI0_DATA = *buf++;
    if (!spi_wait_idle()) {
        spi_bus_ok = 0; /* bus never clocked: give up */
        return;
    }
    SPI0_DATA; /* drain */

    n--;                    /* first byte already sent above */
    if (n == 0) {
        return;
    }
    spi_wr_lo = (uint8_t)(uintptr_t)buf;
    spi_wr_hi = (uint8_t)((uintptr_t)buf >> 8);
    spi_wr_cnt = n - 1;    /* loop body does n-1, the last byte is peeled */

    __asm
        mov  dpl, _spi_wr_lo
        mov  dph, _spi_wr_hi
        movx a, @dptr           ; prefetch the byte to send
        inc  dptr
        mov  r4, a
        mov  r5, _spi_wr_cnt
    wr_loop:
        mov  _SPI0_DATA, r4     ; start the prefetched byte
        movx a, @dptr           ; prefetch the next one while it shifts
        inc  dptr
        mov  r4, a
    wr_wait:
        jnb  _S0_FREE, wr_wait  ; wait for completion
        mov  a, _SPI0_DATA      ; drain
        djnz r5, wr_loop

        ; final byte: r4 holds it, start it and wait
        mov  _SPI0_DATA, r4
    wr_last:
        jnb  _S0_FREE, wr_last
        mov  a, _SPI0_DATA      ; drain
    __endasm;
}

void spi_xfer_buf(uint8_t __xdata *buf, uint8_t __xdata *rbuf, uint8_t len)
{
    uint8_t n = len;

    if (n == 0) {
        return;
    }

    SPI0_DATA = *buf++;
    if (!spi_wait_idle()) {
        spi_bus_ok = 0;
        return;
    }
    *rbuf++ = SPI0_DATA;

    while (--n) {
        SPI0_DATA = *buf++;
        while (S0_FREE == 0)
            ;
        *rbuf++ = SPI0_DATA;
    }
}

/* The two arguments are only referenced from the inline assembly below. */
#pragma disable_warning 85
void spi_read_fill(uint8_t __xdata *dst, uint8_t len)
{
    /* Hand-written loop: the C version makes SDCC spill dst to r6/r7 and
     * reload it through dpl/dph for every byte, which costs 8 of the 16
     * Fsys cycles a 12 MHz byte takes.  Keeping the pointer in dptr and
     * storing the previous byte while the next one shifts brings the loop
     * down to the SPI transfer time.
     *
     * Timing note: after a write to SPI0_DATA the engine needs about 7
     * Fsys cycles before it drops S0_FREE.  The mov a,r4 below is what
     * keeps the first S0_FREE poll at that point; removing it makes the
     * poll see the stale "idle" level and the read data shifts by one
     * byte (measured: 1 MiB verify failed from +0x1).  Do not shorten the
     * prologue of the loop without re-checking this.
     *
     * On entry dpl/dph hold dst and _spi_read_fill_PARM_2 holds len. */
    __asm
        mov  a, _spi_read_fill_PARM_2
        jz   rf_done
        mov  r5, a

        mov  _SPI0_DATA, #0xff
        mov  r4, #0xc8          ; bounded first-byte wait (~200 spins)
rf_wait0:
        jb   _S0_FREE, rf_first
        djnz r4, rf_wait0
        mov  _spi_bus_ok, #0x00
        ret

rf_first:
        mov  r4, _SPI0_DATA     ; v = first byte
        dec  r5
        jz   rf_last

rf_loop:
        mov  _SPI0_DATA, #0xff  ; start the next byte
        mov  a, r4              ; 1 cycle, see the S0_FREE note below
        movx @dptr, a           ; store the previous one while it shifts
        inc  dptr
rf_wait:
        jnb  _S0_FREE, rf_wait
        mov  r4, _SPI0_DATA     ; v = this byte
        djnz r5, rf_loop

rf_last:
        mov  a, r4
        movx @dptr, a
rf_done:
        ret
    __endasm;
}
