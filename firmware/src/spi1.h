/* SPI1 master on PB3 (SCK), PB4 (MISO), PB5 (MOSI), all AF5, with a software
 * chip select on PB6. 8-bit frames, MSB first, 1 MHz. Polled. */
#ifndef BRIDGE_SPI1_H
#define BRIDGE_SPI1_H
#include <stdbool.h>
#include <stdint.h>

#define SPI1_KHZ 1000u

void spi1_init(void);
/* Full-duplex transfer with the chip select held low. mode is the usual SPI
 * mode number, CPOL << 1 | CPHA. False if a flag never came. */
bool spi1_transfer(unsigned mode, const uint8_t *tx, uint8_t *rx, unsigned length);
#endif
