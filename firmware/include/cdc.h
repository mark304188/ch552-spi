/*==========================================================================*
 * cdc.h - USB CDC-ACM serial personality
 *
 * Compiled by default (`make CDC=0` excludes it).  At boot P3.3 selects the
 * personality:
 *
 *     P3.3 high (or floating, internal pull-up) -> USB-SPI bridge
 *     P3.3 low                                 -> CDC serial on P1.6/P1.7
 *
 * UART1 defaults to RXD1/TXD1 on P1.6/P1.7 (PIN_FUNC bUART1_PIN_X = 0), so
 * no pin muxing is needed; those are the SPI MISO/SCK pins, which is fine
 * because the two personalities never run at the same time.
 *==========================================================================*/

#ifndef __CDC_H__
#define __CDC_H__

#include <stdint.h>

/* 1 if P3.3 is pulled low: boot as the serial port instead of the bridge. */
uint8_t cdc_mode_selected(void);

/* Run the CDC-ACM bridge.  Never returns. */
void cdc_main(void);

/* Apply the baud rate from SET_LINE_CODING.  The EP0 ISR only hands the
 * value over (32-bit division from an interrupt would share the library's
 * static parameter block with the main loop); cdc_main() applies it. */
extern volatile uint8_t cdc_baud_pending;
extern volatile uint32_t cdc_baud_req;
void cdc_set_baud(uint32_t baud);

#endif /* __CDC_H__ */
