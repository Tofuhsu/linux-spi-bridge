#include "firmware_comp.h"

/* The Bosch formulas shift negative int32 values right. C leaves that to the
 * implementation; GCC and Clang shift arithmetically, and this assert stops
 * the build on a compiler that does not. Left shifts of possibly negative
 * values are written as multiplications to avoid undefined behaviour. */
/* cppcheck calls this undefined; C11 6.5.7p5 makes it implementation-defined,
 * which is exactly what the assert pins down. */
// cppcheck-suppress shiftNegativeLHS
_Static_assert((-8 >> 1) == -4 && (-1 >> 1) == -1, "arithmetic right shift of negative ints");

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static int16_t s16(const uint8_t *p) { uint16_t v = u16(p); return v >= 0x8000u ? (int16_t)((int32_t)v - 65536) : (int16_t)v; } // NOLINT(bugprone-narrowing-conversions): value is in int16 range

void bme280_parse_calibration(const uint8_t a[26], const uint8_t b[7], bme280_calib_t *c)
{
    c->t1 = u16(a + 0); c->t2 = s16(a + 2); c->t3 = s16(a + 4);
    c->p1 = u16(a + 6); c->p2 = s16(a + 8); c->p3 = s16(a + 10); c->p4 = s16(a + 12);
    c->p5 = s16(a + 14); c->p6 = s16(a + 16); c->p7 = s16(a + 18); c->p8 = s16(a + 20);
    c->p9 = s16(a + 22);
    c->h1 = a[25];                                   /* 0xA1 (0xA0 is unused) */
    c->h2 = s16(b + 0);                              /* 0xE1/0xE2 */
    c->h3 = b[2];                                    /* 0xE3 */
    int32_t h4 = ((int32_t)b[3] << 4) | (b[4] & 0x0F);       /* 0xE4[11:4], 0xE5[3:0] */
    int32_t h5 = ((int32_t)b[5] << 4) | (b[4] >> 4);         /* 0xE6[11:4], 0xE5[7:4] */
    c->h4 = (int16_t)(h4 >= 2048 ? h4 - 4096 : h4);          /* signed 12-bit */
    c->h5 = (int16_t)(h5 >= 2048 ? h5 - 4096 : h5);
    c->h6 = (int8_t)(b[6] >= 128 ? (int32_t)b[6] - 256 : b[6]);
}

void bme280_parse_raw(const uint8_t d[8], uint32_t *p, uint32_t *t, uint32_t *h)
{
    *p = ((uint32_t)d[0] << 12) | ((uint32_t)d[1] << 4) | (d[2] >> 4);
    *t = ((uint32_t)d[3] << 12) | ((uint32_t)d[4] << 4) | (d[5] >> 4);
    *h = ((uint32_t)d[6] << 8) | d[7];
}

bool bme280_temperature(const bme280_calib_t *c, uint32_t adc_t, int32_t *t_fine, int32_t *centi)
{
    if (adc_t == 0x80000u || adc_t > 0xFFFFFu) return false;
    int32_t var1 = ((((int32_t)(adc_t >> 3) - (int32_t)c->t1 * 2)) * c->t2) >> 11;
    int32_t x = (int32_t)(adc_t >> 4) - (int32_t)c->t1;
    int32_t var2 = (((x * x) >> 12) * c->t3) >> 14;
    int32_t fine = var1 + var2;
    int32_t t = (fine * 5 + 128) >> 8;
    if (t < -4000 || t > 8500) return false;
    *t_fine = fine;
    *centi = t;
    return true;
}

bool bme280_pressure(const bme280_calib_t *c, uint32_t adc_p, int32_t t_fine, uint32_t *pa)
{
    if (adc_p == 0x80000u || adc_p > 0xFFFFFu) return false;
    int32_t var1 = (t_fine >> 1) - 64000;
    int32_t var2 = (((var1 >> 2) * (var1 >> 2)) >> 11) * c->p6;
    var2 = var2 + ((var1 * c->p5) * 2);
    var2 = (var2 >> 2) + ((int32_t)c->p4 * 65536);
    var1 = (((c->p3 * (((var1 >> 2) * (var1 >> 2)) >> 13)) >> 3) + ((c->p2 * var1) >> 1)) >> 18;
    var1 = ((32768 + var1) * (int32_t)c->p1) >> 15;
    if (var1 == 0) return false; /* avoid division by zero */
    uint32_t p = ((uint32_t)(1048576 - (int32_t)adc_p) - (uint32_t)(var2 >> 12)) * 3125u;
    if (p < 0x80000000u) p = (p << 1) / (uint32_t)var1;
    else p = (p / (uint32_t)var1) * 2u;
    var1 = (c->p9 * (int32_t)(((p >> 3) * (p >> 3)) >> 13)) >> 12;
    var2 = ((int32_t)(p >> 2) * c->p8) >> 13;
    p = (uint32_t)((int32_t)p + ((var1 + var2 + c->p7) >> 4));
    if (p < 30000u || p > 110000u) return false;
    *pa = p;
    return true;
}

bool bme280_humidity(const bme280_calib_t *c, uint32_t adc_h, int32_t t_fine, uint32_t *q10)
{
    if (adc_h == 0x8000u || adc_h > 0xFFFFu) return false;
    int32_t x = t_fine - 76800;
    int32_t a = (((int32_t)adc_h * 16384) - ((int32_t)c->h4 * 1048576) - ((int32_t)c->h5 * x) + 16384) >> 15;
    int32_t b = ((((((x * c->h6) >> 10) * (((x * (int32_t)c->h3) >> 11) + 32768)) >> 10) + 2097152) *
                 c->h2 + 8192) >> 14;
    int32_t v = a * b;
    v = v - (((((v >> 15) * (v >> 15)) >> 7) * (int32_t)c->h1) >> 4);
    if (v < 0) v = 0;
    if (v > 419430400) v = 419430400;
    *q10 = (uint32_t)v >> 12;
    return true;
}

uint16_t bme280_humidity_centi(uint32_t q10)
{
    return (uint16_t)((q10 * 100u + 512u) / 1024u);
}
