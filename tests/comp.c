/*
 * The driver's compensation next to the STM32 logger's own code, on the same
 * registers. Built as a library for test_system.py and as a program that
 * compares both on random input:  comp <count> <seed> [room]
 * With `room` every input is near room conditions, where nothing may overflow.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lsb_bme280_comp.h"
#include "firmware_comp.h"

/* out: centi degC, Pa, %RH * 1024. Returns 1 if every value is in range. */
int firmware_result(const uint8_t low[26], const uint8_t high[7], const uint32_t adc_tph[3], int32_t out[3])
{
    bme280_calib_t c;
    int32_t t_fine;
    uint32_t pa = 0, q10 = 0;
    out[0] = out[1] = out[2] = 0;
    bme280_parse_calibration(low, high, &c);
    if (!bme280_temperature(&c, adc_tph[0], &t_fine, &out[0])) return 0;
    if (!bme280_pressure(&c, adc_tph[1], t_fine, &pa)) return 0;
    if (!bme280_humidity(&c, adc_tph[2], t_fine, &q10)) return 0;
    out[1] = (int32_t)pa;
    out[2] = (int32_t)q10;
    return 1;
}

static int driver_result(const uint8_t low[26], const uint8_t high[7], const uint32_t adc_tph[3], int32_t out[3])
{
    struct bme280_trim t;
    struct bme280_sample s = {.adc_t = adc_tph[0], .adc_p = adc_tph[1], .adc_h = adc_tph[2]};
    bme280_parse_trim(&t, low, high);
    int ok = bme280_compensate(&t, &s);
    out[0] = s.temp_centi;
    out[1] = (int32_t)s.press_pa;
    out[2] = (int32_t)s.humid_q10;
    return ok;
}

#ifndef LIBRARY
/* Datasheet 4.2.3, 64-bit version, in Pa * 256. The in-tree driver uses it. */
static int64_t press64(const struct bme280_trim *t, uint32_t adc, int32_t t_fine)
{
    int64_t a = (int64_t)t_fine - 128000, b = a * a * t->p6, p;
    b += a * t->p5 * 131072;
    b += (int64_t)t->p4 * 34359738368;
    a = ((a * a * t->p3) >> 8) + a * t->p2 * 4096;
    a = (((int64_t)1 << 47) + a) * t->p1 >> 33;
    if (a == 0) return 0;
    p = (((int64_t)1048576 - adc) * 2147483648 - b) * 3125 / a;
    a = (t->p9 * (p >> 13) * (p >> 13)) >> 25;
    b = (t->p8 * p) >> 19;
    return ((p + a + b) >> 8) + (int64_t)t->p7 * 16;
}

static uint64_t state;
static uint32_t rnd(void)
{
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    return (uint32_t)(state >> 32);
}

/* value +- spread, stored little endian */
static void around(uint8_t *p, int32_t value, int32_t spread)
{
    int32_t v = value + (int32_t)(rnd() % (2u * (uint32_t)spread + 1u)) - spread;
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

int main(int argc, char **argv)
{
    int room = argc > 3;
    unsigned long n = argc > 1 ? strtoul(argv[1], NULL, 0) : 1000000, valid = 0, invalid = 0;
    double worst = 0, sum = 0;
    state = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    for (unsigned long i = 0; i < n; ++i) {
        /* Trimming values spread around a typical part (the example in the
         * Bosch datasheet family), every sign and the split 12-bit fields
         * included; raw values over the full 20 and 16 bits. */
        uint8_t low[26], high[7];
        around(low + 0, 27504, 2000); around(low + 2, 26435, 2000); around(low + 4, -1000, 1500);
        around(low + 6, 36477, 2000); around(low + 8, -10685, 2000); around(low + 10, 3024, 500);
        around(low + 12, 2855, 5000); around(low + 14, 140, 300); around(low + 16, -7, 60);
        around(low + 18, 15500, 5000); around(low + 20, -14600, 3000); around(low + 22, 6000, 2000);
        low[24] = (uint8_t)rnd(); low[25] = (uint8_t)(60 + rnd() % 40);
        around(high, 360, 60); high[2] = (uint8_t)(rnd() % 3);
        high[3] = (uint8_t)(10 + rnd() % 20); high[4] = (uint8_t)rnd();
        high[5] = (uint8_t)((int)(rnd() % 17) - 8); high[6] = (uint8_t)(20 + rnd() % 21);
        uint32_t adc[3] = {rnd() & 0xFFFFFu, rnd() & 0xFFFFFu, rnd() & 0xFFFFu};
        if (room || i % 2) { /* near room conditions, so most are valid */
            adc[0] = 480000u + rnd() % 80000u;
            adc[1] = 300000u + rnd() % 200000u;
            adc[2] = 20000u + rnd() % 20000u;
        }
        int32_t a[3], b[3];
        int ok_a = driver_result(low, high, adc, a), ok_b = firmware_result(low, high, adc, b);
        if (ok_a != ok_b || (ok_a && memcmp(a, b, sizeof a))) {
            printf("differ at %lu: driver %d %d %d %d, firmware %d %d %d %d\n", i, ok_a, (int)a[0],
                   (int)a[1], (int)a[2], ok_b, (int)b[0], (int)b[1], (int)b[2]);
            return 1;
        }
        if (ok_a) {
            struct bme280_trim t;
            bme280_parse_trim(&t, low, high);
            double gap = a[1] - (double)press64(&t, adc[1], bme280_t_fine(&t, adc[0])) / 256;
            if (gap < 0) gap = -gap;
            if (gap > worst) worst = gap;
            sum += gap;
            valid++;
        }
        else invalid++;
    }
    printf("%lu inputs: %lu valid results equal, %lu rejected by both\n", n, valid, invalid);
    printf("pressure in 32 bits against 64 bits: mean %.2f Pa, largest %.2f Pa\n", sum / (double)valid, worst);
    return 0;
}
#endif
