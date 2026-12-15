#include "spi1.h"

#include "mmio.h"

#define SPI_CR1 (SPI1_BASE + 0x00u)
#define SPI_SR  (SPI1_BASE + 0x08u)
#define SPI_DR  (SPI1_BASE + 0x0Cu)
/* RM0390 26.7.1 and 26.7.3. */
#define CR1_MODE_MASK 3u            /* bit 0 CPHA, bit 1 CPOL: the mode number */
#define CR1_MSTR      (1u << 2)
#define CR1_BR_DIV16  (3u << 3)     /* PCLK2 16 MHz / 16 = 1 MHz */
#define CR1_SPE       (1u << 6)
#define CR1_SSI       (1u << 8)
#define CR1_SSM       (1u << 9)
#define SR_RXNE (1u << 0)
#define SR_TXE  (1u << 1)
#define SR_BSY  (1u << 7)
#define CR1_BASE (CR1_MSTR | CR1_BR_DIV16 | CR1_SSM | CR1_SSI)

#define CS_PIN 6u
#define GPIOB_BSRR (GPIOB_BASE + 0x18u)

/* One frame takes 128 core cycles at 1 MHz. Each loop below takes more than
 * four, so this is at least 30 frame times. */
#define SPIN_LIMIT 1000u

void spi1_init(void)
{
    set_field(RCC_AHB1ENR, 0u, 1u << 1);    /* GPIOB */
    set_field(RCC_APB2ENR, 0u, 1u << 12);   /* SPI1 */
    (void)read32(RCC_APB2ENR);
    write32(GPIOB_BSRR, 1u << CS_PIN);      /* high before it becomes an output */
    set_field(GPIOB_BASE + 0x20u, 0xFFFu << 12, 0x555u << 12); /* AFRL: PB3-PB5 AF5 */
    set_field(GPIOB_BASE + 0x00u, 0xFFu << 6, 0x6Au << 6);     /* MODER: PB3-PB5 AF, PB6 output */
    write32(SPI_CR1, CR1_BASE);
    write32(SPI_CR1, CR1_BASE | CR1_SPE);
}

static bool wait_flags(uint32_t mask, uint32_t value)
{
    for (unsigned i = 0; i < SPIN_LIMIT; ++i)
        if ((read32(SPI_SR) & mask) == value) return true;
    return false;
}

bool spi1_transfer(unsigned mode, const uint8_t *tx, uint8_t *rx, unsigned length)
{
    if ((read32(SPI_CR1) & CR1_MODE_MASK) != mode) {
        /* CPOL and CPHA may only change with SPE = 0 (RM0390 26.3.6). The clock idles
         * at its new level before the chip select falls. */
        write32(SPI_CR1, CR1_BASE | mode);
        write32(SPI_CR1, CR1_BASE | mode | CR1_SPE);
    }
    while (read32(SPI_SR) & SR_RXNE) (void)read32(SPI_DR);
    write32(GPIOB_BSRR, 1u << (CS_PIN + 16u));
    bool ok = true;
    for (unsigned i = 0; i < length && ok; ++i) {
        ok = wait_flags(SR_TXE, SR_TXE);
        write32(SPI_DR, tx[i]);
        ok = ok && wait_flags(SR_RXNE, SR_RXNE);
        rx[i] = (uint8_t)read32(SPI_DR);
    }
    /* RM0390 26.3.10: TXE = 1 and then BSY = 0 before the bus is released. */
    ok = ok && wait_flags(SR_TXE | SR_BSY, SR_TXE);
    write32(GPIOB_BSRR, 1u << CS_PIN);
    return ok;
}
