/* USART2 on PA2 (TX) and PA3 (RX), the ST-LINK virtual COM port (UM1724 7.10),
 * 115200 8N1. One interrupt handler and the main loop share one ring buffer
 * per direction. */
#ifndef BRIDGE_UART_H
#define BRIDGE_UART_H
#include <stdbool.h>
#include <stdint.h>

void uart_init(void);
/* Queue bytes; waits only while the TX buffer is full. */
void uart_write(const uint8_t *data, unsigned length);
bool uart_getc(uint8_t *byte);
/* Sleep until an interrupt if no received byte is waiting. */
void uart_wait(void);
/* Bytes lost to a full RX buffer, and hardware overruns (ORE). */
uint32_t uart_rx_dropped(void);
uint32_t uart_rx_overruns(void);

void USART2_IRQHandler(void);
#endif
