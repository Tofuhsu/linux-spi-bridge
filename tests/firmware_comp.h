/* BME280 integer compensation (Bosch BST-BME280-DS002, section 4.2.3 and
 * appendix 8.2/8.3 32-bit forms). Pure logic. Temperature in 0.01 C,
 * pressure in Pa (32-bit formula, about 1 Pa resolution), humidity in
 * 1/1024 %RH (Q22.10) and converted to 0.01 %RH by the caller.
 */
#ifndef LOGGER_BME280_COMP_H
#define LOGGER_BME280_COMP_H
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint16_t t1; int16_t t2, t3;
    uint16_t p1; int16_t p2, p3, p4, p5, p6, p7, p8, p9;
    uint8_t h1; int16_t h2; uint8_t h3; int16_t h4, h5; int8_t h6;
} bme280_calib_t;

/* Parse calibration from registers 0x88..0xA1 (26 bytes) and 0xE1..0xE7
 * (7 bytes). */
void bme280_parse_calibration(const uint8_t a[26], const uint8_t b[7], bme280_calib_t *cal);
/* Raw 20/20/16-bit values from the 8-byte burst at 0xF7. */
void bme280_parse_raw(const uint8_t d[8], uint32_t *adc_p, uint32_t *adc_t, uint32_t *adc_h);

/* t_fine is needed by pressure and humidity. False for a skipped
 * measurement (0x80000) or out-of-range result. */
bool bme280_temperature(const bme280_calib_t *cal, uint32_t adc_t, int32_t *t_fine, int32_t *centi);
bool bme280_pressure(const bme280_calib_t *cal, uint32_t adc_p, int32_t t_fine, uint32_t *pa);
bool bme280_humidity(const bme280_calib_t *cal, uint32_t adc_h, int32_t t_fine, uint32_t *q10);
/* Q22.10 %RH to 0.01 %RH, rounded. */
uint16_t bme280_humidity_centi(uint32_t q10);
#endif
