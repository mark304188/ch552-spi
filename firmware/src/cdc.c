/*==========================================================================*
 * cdc.c - USB CDC-ACM <-> UART1 bridge (default build, `make CDC=0` excludes it)
 *
 * The device enumerates as a plain CDC-ACM serial port (PID 0x5508) and
 * forwards bytes between the USB bulk endpoints and UART1 on P1.6/P1.7:
 *
 *     P1.6 = RXD1 (input)   P1.7 = TXD1 (output)
 *
 * PIN_FUNC.bUART1_PIN_X is left at its reset value 0, which is exactly the
 * P1.6/P1.7 mapping - no pin switching needed.
 *
 * Throughput is deliberately simple: 64-byte USB frames are pushed out of
 * SBUF1 one byte at a time, and received bytes are batched into one bulk IN
 * packet.  USB is serviced between bytes so the opposite direction never
 * stalls for more than a byte time.
 *==========================================================================*/

#include <ch552.h>
#include <stdint.h>

#include "board.h"
#include "debug.h"
#include "usb.h"
#include "cdc.h"

/* Set by cdc_main() before usb_init(); usb.c uses it to pick the descriptor
 * set and the PID. */
extern uint8_t usb_cdc_mode;

volatile uint8_t cdc_baud_pending;
volatile uint32_t cdc_baud_req;

uint8_t cdc_mode_selected(void)
{
    uint8_t i;
    uint8_t low = 0;

    /* P3.3 in quasi-bidirectional mode: open drain plus the internal
     * pull-up, so an unconnected pin reads high (bridge personality). */
    P3_MOD_OC |= 0x08;
    P3_DIR_PU |= 0x08;
    P3 |= 0x08;

    /* Sample three times, 1 ms apart, and take the majority.  A single
     * read could be corrupted by whatever the pin is connected to (a
     * probe, a jumper being plugged in, supply ramp) and would select the
     * wrong personality until the next power cycle. */
    for (i = 0; i < 3; i++) {
        mDelaymS(1);
        if (!(P3 & 0x08)) {
            low++;
        }
    }
    return (uint8_t)(low >= 2);
}

void cdc_set_baud(uint32_t baud)
{
    uint32_t __xdata div;

    RESET_KEEP = 0x24;
    if (baud < 300) {
        baud = 115200;
    }
    /* U1SMOD = 1: baud = Fsys / (16 * div), div = 256 - SBAUD1. */
    div = ((uint32_t)FREQ_SYS / 16UL + baud / 2) / baud;
    if (div < 1) {
        div = 1;
    }
    if (div > 255) {
        div = 255;
    }
    U1SMOD = 1;
    SBAUD1 = (uint8_t)(256UL - div);
    RESET_KEEP = 0x25;
}

static void uart1_init(uint32_t baud)
{
    /* TXD1 (P1.7) push-pull output, RXD1 (P1.6) high-impedance input.
     *
     * The reset default for both pins is quasi-bidirectional (open drain
     * with a weak internal pull-up).  That is fine for a direct 5 V UART
     * cable but marginal through the board's TXB0106 level translator: a
     * weak pull-up on RX forms a divider with the translator's 4 kOhm weak
     * buffer and softens the edge its one-shot must detect, while an
     * open-drain TX cannot drive the translator cleanly at all.
     *
     * TXD1: push-pull (bSCK = bit 7) for sharp edges.  Set the latch high
     * first so UART idle stays high and no spurious start bit is generated
     * while switching modes.
     * RXD1: pure high-Z input (bMISO = bit 6, MOD_OC=0 / DIR_PU=0), exactly
     * the SPI MISO configuration - no pull-up to fight the translator.
     *
     * Only P1 bits 6 and 7 are touched.  This is a CDC-only path: spi_init()
     * (which configures P1.5/6/7 for SPI) never runs in this personality, so
     * SPI and I2C/EEPROM modes are unaffected. */
    P1 |= (uint8_t)bSCK;
    P1_MOD_OC &= ~(uint8_t)(bSCK | bMISO);
    P1_DIR_PU |= (uint8_t)bSCK;
    P1_DIR_PU &= ~(uint8_t)bMISO;

    /* 8-bit UART, receive enabled; bit 6 is a reserved read-only 1. */
    SCON1 = 0x70;
    cdc_set_baud(baud);
    U1RI = 0;
    U1TI = 1; /* ready for the first byte */
}

/* TX ring: USB delivers 64-byte frames much faster than 115200 baud
 * drains them, so the bytes are queued here and a frame is only taken
 * from the endpoint when it fits completely.  A slow write therefore
 * never blocks the receive direction (an echo test would lose bytes
 * otherwise). */
#define CDC_TX_RING 128

static __xdata uint8_t cdc_tx[CDC_TX_RING];
static __xdata uint8_t cdc_tx_head;
static __xdata uint8_t cdc_tx_tail;
static __xdata uint8_t cdc_tx_len;

void cdc_main(void)
{
    uint8_t __xdata *frame;
    uint8_t __xdata *buf;
    uint8_t __xdata n;
    uint8_t __xdata i;
    uint8_t __xdata space;

    /* Flash pins idle: no /CS assert, /WP and /HOLD high for whatever is in
     * the socket. */
    board_init();

    usb_cdc_mode = 1;
    uart1_init(115200);
    usb_init();

    cdc_tx_head = 0;
    cdc_tx_tail = 0;
    cdc_tx_len = 0;

    for (;;) {
        if (cdc_baud_pending) {
            cdc_baud_pending = 0;
            cdc_set_baud(cdc_baud_req);
        }

        /* 1. UART TX: never blocks, one byte per loop pass. */
        if (U1TI && cdc_tx_len) {
            U1TI = 0;
            SBUF1 = cdc_tx[cdc_tx_tail];
            cdc_tx_tail = (uint8_t)((cdc_tx_tail + 1) & (CDC_TX_RING - 1));
            cdc_tx_len--;
        }

        /* 2. Host -> UART: copy the frame only when the ring can hold all
         * of it, otherwise leave it in the endpoint (natural backpressure). */
        if (ep3_frame_ready) {
            frame = usb_out_frame();
            n = ep3_frame_len;
            space = (uint8_t)(CDC_TX_RING - cdc_tx_len);
            if (n <= space) {
                for (i = 0; i < n; i++) {
                    cdc_tx[cdc_tx_head] = frame[i];
                    cdc_tx_head = (uint8_t)((cdc_tx_head + 1) &
                                            (CDC_TX_RING - 1));
                }
                cdc_tx_len = (uint8_t)(cdc_tx_len + n);
                ep3_frame_ready = 0;
                ep3_had_frame = 1;
                usb_service();
            }
        }

        /* 3. UART -> host: batch whatever arrived into one bulk packet. */
        if (U1RI) {
            buf = usb_in_claim();
            if (buf) {
                n = 0;
                while (n < MAX_PACKET_SIZE && U1RI) {
                    buf[n++] = SBUF1;
                    U1RI = 0;
                }
                if (n) {
                    usb_in_send(n);
                }
            }
        }

        usb_service();
    }
}
