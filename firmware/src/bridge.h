/* Protocol side of the bridge (drivers/lsb_frame.h). No register access, so
 * the host tests run this file as it is. */
#ifndef BRIDGE_H
#define BRIDGE_H
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool (*spi)(unsigned mode, const uint8_t *tx, uint8_t *rx, unsigned length);
    void (*send)(const uint8_t *data, unsigned length);
    uint32_t (*dropped)(void);
    uint32_t (*overruns)(void);
    uint16_t spi_khz;
} bridge_ops_t;

void bridge_init(const bridge_ops_t *ops);
/* Feed one received byte. A complete request is answered before this returns. */
void bridge_byte(uint8_t byte);
uint32_t bridge_crc32(const uint8_t *data, unsigned length);
#endif
