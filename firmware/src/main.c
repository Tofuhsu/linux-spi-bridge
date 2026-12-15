/* UART to SPI bridge for the Linux driver in drivers/lsb_spi.c. */
#include "bridge.h"
#include "spi1.h"
#include "uart.h"

int main(void)
{
    static const bridge_ops_t ops = {
        .spi = spi1_transfer, .send = uart_write,
        .dropped = uart_rx_dropped, .overruns = uart_rx_overruns, .spi_khz = SPI1_KHZ,
    };
    uint8_t byte;
    bridge_init(&ops);
    spi1_init();
    uart_init();
    for (;;) {
        while (uart_getc(&byte)) bridge_byte(byte);
        uart_wait();
    }
}
