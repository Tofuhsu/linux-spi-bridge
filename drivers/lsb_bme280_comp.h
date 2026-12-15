/* SPDX-License-Identifier: GPL-2.0 */
/*
 * BME280 trimming values and compensation in 32-bit integers, from the Bosch
 * datasheet BST-BME280-DS001-23: 4.2.2 (trimming registers), 4.2.3
 * (temperature, humidity) and 8.2 (pressure). Shifts of values that can be
 * negative are right shifts only, which GCC defines as arithmetic. No kernel
 * calls, so the host tests compile this file too.
 */
#ifndef LSB_BME280_COMP_H
#define LSB_BME280_COMP_H

#include <linux/types.h>

struct bme280_trim {
	__u16 t1;
	__s16 t2, t3;
	__u16 p1;
	__s16 p2, p3, p4, p5, p6, p7, p8, p9;
	__u8 h1;
	__s16 h2;
	__u8 h3;
	__s16 h4, h5;
	__s8 h6;
};

struct bme280_sample {
	__u32 adc_p, adc_t, adc_h;
	__s32 temp_centi;	/* 0.01 degC */
	__u32 press_pa;
	__u32 humid_q10;	/* %RH * 1024 */
};

static inline __u16 bme280_le16(const __u8 *p)
{
	return p[0] | p[1] << 8;
}

/* low is 0x88..0xA1 (26 bytes), high is 0xE1..0xE7 (7 bytes). */
static inline void bme280_parse_trim(struct bme280_trim *t, const __u8 *low, const __u8 *high)
{
	t->t1 = bme280_le16(low);
	t->t2 = (__s16)bme280_le16(low + 2);
	t->t3 = (__s16)bme280_le16(low + 4);
	t->p1 = bme280_le16(low + 6);
	t->p2 = (__s16)bme280_le16(low + 8);
	t->p3 = (__s16)bme280_le16(low + 10);
	t->p4 = (__s16)bme280_le16(low + 12);
	t->p5 = (__s16)bme280_le16(low + 14);
	t->p6 = (__s16)bme280_le16(low + 16);
	t->p7 = (__s16)bme280_le16(low + 18);
	t->p8 = (__s16)bme280_le16(low + 20);
	t->p9 = (__s16)bme280_le16(low + 22);
	t->h1 = low[25];
	t->h2 = (__s16)bme280_le16(high);
	t->h3 = high[2];
	/* Two signed 12-bit values share 0xE5. The top byte carries the sign. */
	t->h4 = (__s8)high[3] * 16 + (high[4] & 0x0f);
	t->h5 = (__s8)high[5] * 16 + (high[4] >> 4);
	t->h6 = (__s8)high[6];
}

/* data is 0xF7..0xFE. */
static inline void bme280_parse_adc(struct bme280_sample *s, const __u8 *data)
{
	s->adc_p = (__u32)data[0] << 12 | (__u32)data[1] << 4 | data[2] >> 4;
	s->adc_t = (__u32)data[3] << 12 | (__u32)data[4] << 4 | data[5] >> 4;
	s->adc_h = (__u32)data[6] << 8 | data[7];
}

static inline __s32 bme280_t_fine(const struct bme280_trim *t, __u32 adc)
{
	__s32 a = (__s32)(adc >> 3) - (__s32)t->t1 * 2;
	__s32 b = (__s32)(adc >> 4) - (__s32)t->t1;

	return ((a * t->t2) >> 11) + ((((b * b) >> 12) * t->t3) >> 14);
}

/* Pa, or 0 if the trimming values would divide by zero. */
static inline __u32 bme280_press(const struct bme280_trim *t, __u32 adc, __s32 t_fine)
{
	__s32 half = (t_fine >> 1) - 64000;
	__s32 quarter = half >> 2;
	__s32 square = quarter * quarter;
	__s32 a, b;
	__u32 p;

	b = (square >> 11) * t->p6;
	b += half * t->p5 * 2;
	b = (b >> 2) + t->p4 * 65536;
	a = (((t->p3 * (square >> 13)) >> 3) + ((t->p2 * half) >> 1)) >> 18;
	a = ((32768 + a) * t->p1) >> 15;
	if (!a)
		return 0;

	p = ((__u32)(1048576 - (__s32)adc) - (b >> 12)) * 3125;
	if (p < 0x80000000)
		p = (p << 1) / (__u32)a;
	else
		p = p / (__u32)a * 2;
	a = (t->p9 * (__s32)(((p >> 3) * (p >> 3)) >> 13)) >> 12;
	b = ((__s32)(p >> 2) * t->p8) >> 13;
	return p + ((a + b + t->p7) >> 4);
}

static inline __u32 bme280_humid(const struct bme280_trim *t, __u32 adc, __s32 t_fine)
{
	__s32 x = t_fine - 76800;
	__s32 a, b, v;

	a = ((__s32)adc * 16384 - t->h4 * 1048576 - t->h5 * x + 16384) >> 15;
	b = (((((x * t->h6) >> 10) * (((x * t->h3) >> 11) + 32768)) >> 10) + 2097152) * t->h2;
	v = a * ((b + 8192) >> 14);
	v -= (((v >> 15) * (v >> 15)) >> 7) * t->h1 >> 4;
	if (v < 0)
		v = 0;
	if (v > 419430400)	/* 100 %RH */
		v = 419430400;
	return (__u32)v >> 12;
}

/*
 * Fill in the results from the adc fields. False if a channel was not measured
 * or a value is outside what the sensor can report (datasheet 1.2 to 1.4).
 */
static inline bool bme280_compensate(const struct bme280_trim *t, struct bme280_sample *s)
{
	__s32 t_fine;

	if (s->adc_t == 0x80000 || s->adc_p == 0x80000 || s->adc_h == 0x8000)
		return false;
	t_fine = bme280_t_fine(t, s->adc_t);
	s->temp_centi = (t_fine * 5 + 128) >> 8;
	s->press_pa = bme280_press(t, s->adc_p, t_fine);
	s->humid_q10 = bme280_humid(t, s->adc_h, t_fine);
	return s->temp_centi >= -4000 && s->temp_centi <= 8500 &&
	       s->press_pa >= 30000 && s->press_pa <= 110000;
}

#endif
