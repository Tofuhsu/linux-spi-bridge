#include "uart.h"

#include "mmio.h"
#include "ringbuf.h"

#define USART_SR  (USART2_BASE + 0x00u)
#define USART_DR  (USART2_BASE + 0x04u)
#define USART_BRR (USART2_BASE + 0x08u)
#define USART_CR1 (USART2_BASE + 0x0Cu)
/* RM0390 25.6.1 and 25.6.4. */
#define SR_ORE     (1u << 3)
#define SR_RXNE    (1u << 5)
#define SR_TXE     (1u << 7)
#define CR1_RE     (1u << 2)
#define CR1_TE     (1u << 3)
#define CR1_RXNEIE (1u << 5)
#define CR1_TXEIE  (1u << 7)
#define CR1_UE     (1u << 13)
#define USART2_IRQ 38u /* RM0390 table 38 */

/* RM0390 25.4.4, OVER8 = 0: BRR holds the rounded PCLK1 / baud. PCLK1 is the
 * 16 MHz HSI after reset, so this is 139 and the rate is 0.08 % low. */
#define PCLK1_HZ 16000000u
#define BAUD     115200u
#define BRR      ((PCLK1_HZ + BAUD / 2u) / BAUD)
_Static_assert(BRR >= 16u && BRR <= 0xFFFFu, "divider out of range");

static ringbuf_t tx, rx;
static volatile uint32_t dropped, overruns;

static uint32_t irq_save(void)
{
    uint32_t mask;
    __asm__ volatile("mrs %0, primask\ncpsid i" : "=r"(mask) :: "memory");
    return mask;
}

static void irq_restore(uint32_t mask) { __asm__ volatile("msr primask, %0" :: "r"(mask) : "memory"); }

void uart_init(void)
{
    ringbuf_init(&tx);
    ringbuf_init(&rx);
    set_field(RCC_AHB1ENR, 0u, 1u);         /* GPIOA */
    set_field(RCC_APB1ENR, 0u, 1u << 17);   /* USART2 */
    (void)read32(RCC_APB1ENR);
    set_field(GPIOA_BASE + 0x00u, 0xFu << 4, 0xAu << 4);    /* MODER: PA2, PA3 alternate */
    set_field(GPIOA_BASE + 0x20u, 0xFFu << 8, 0x77u << 8);  /* AFRL: AF7 */
    write32(USART_BRR, BRR);
    write32(USART_CR1, CR1_UE | CR1_TE | CR1_RE | CR1_RXNEIE);
    write32(NVIC_ISER1, 1u << (USART2_IRQ - 32u));
}

void USART2_IRQHandler(void)
{
    uint32_t sr = read32(USART_SR);
    if (sr & (SR_RXNE | SR_ORE)) {
        /* Reading SR and then DR clears RXNE and ORE. */
        uint8_t byte = (uint8_t)read32(USART_DR);
        if (sr & SR_ORE) overruns++;
        if ((sr & SR_RXNE) && !ringbuf_put(&rx, byte)) dropped++;
    }
    uint32_t cr1 = read32(USART_CR1);
    if ((cr1 & CR1_TXEIE) && (sr & SR_TXE)) {
        uint8_t byte;
        if (ringbuf_get(&tx, &byte)) write32(USART_DR, byte);
        else write32(USART_CR1, cr1 & ~CR1_TXEIE);
    }
}

static void tx_start(void)
{
    uint32_t mask = irq_save(); /* the handler writes CR1 too */
    write32(USART_CR1, read32(USART_CR1) | CR1_TXEIE);
    irq_restore(mask);
}

void uart_write(const uint8_t *data, unsigned length)
{
    for (unsigned i = 0; i < length; ++i)
        while (!ringbuf_put(&tx, data[i])) tx_start();
    tx_start();
}

bool uart_getc(uint8_t *byte) { return ringbuf_get(&rx, byte); }

void uart_wait(void)
{
    /* With interrupts masked, a byte that arrives after the check still wakes
     * WFI (PM0214 2.5.2), and its handler runs once the mask is restored. */
    uint32_t mask = irq_save();
    if (ringbuf_empty(&rx)) __asm__ volatile("wfi");
    irq_restore(mask);
}

uint32_t uart_rx_dropped(void) { return dropped; }
uint32_t uart_rx_overruns(void) { return overruns; }
