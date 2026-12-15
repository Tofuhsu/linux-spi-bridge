/* Register access. Host tests do not include this file. */
#ifndef BRIDGE_MMIO_H
#define BRIDGE_MMIO_H
#include <stdint.h>

static inline uint32_t read32(uint32_t address) { return *(volatile uint32_t *)address; }
static inline void write32(uint32_t address, uint32_t value) { *(volatile uint32_t *)address = value; }
static inline void set_field(uint32_t address, uint32_t mask, uint32_t value)
{
    write32(address, (read32(address) & ~mask) | value);
}

/* RM0390 2.2.2 (memory map) and 6.3 (RCC registers). */
#define RCC_AHB1ENR 0x40023830u
#define RCC_APB1ENR 0x40023840u
#define RCC_APB2ENR 0x40023844u
#define GPIOA_BASE  0x40020000u
#define GPIOB_BASE  0x40020400u
#define USART2_BASE 0x40004400u
#define SPI1_BASE   0x40013000u
#define NVIC_ISER1  0xE000E104u
#endif
