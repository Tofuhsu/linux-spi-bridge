// SPDX-License-Identifier: GPL-2.0
/*
 * IIO driver for the Bosch BME280 on SPI. Every read starts one forced-mode
 * measurement, so the sensor sleeps in between and keeps no state that a power
 * cut could lose. Register references are to BST-BME280-DS001-23.
 */
#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/iio/iio.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/seq_file.h>
#include <linux/spi/spi.h>

#include "lsb_bme280_comp.h"

#define BME280_TRIM_LOW		0x88
#define BME280_TRIM_HIGH	0xe1
#define BME280_ID		0xd0
#define BME280_ID_VALUE		0x60
#define BME280_RESET		0xe0
#define BME280_RESET_VALUE	0xb6
#define BME280_CTRL_HUM		0xf2
#define BME280_STATUS		0xf3
#define BME280_STATUS_UPDATE	BIT(0)	/* trimming values still being copied */
#define BME280_STATUS_BUSY	BIT(3)
#define BME280_CTRL_MEAS	0xf4
#define BME280_OSRS_T		GENMASK(7, 5)
#define BME280_OSRS_P		GENMASK(4, 2)
#define BME280_MODE_FORCED	1
#define BME280_DATA		0xf7

/* Section 6.3: bit 7 of the address is the direction, 0 to write. */
#define BME280_WR(reg)		((reg) & 0x7f)

enum { BME280_TEMP, BME280_PRESS, BME280_HUMID };

struct bme280 {
	struct spi_device *spi;
	struct mutex lock;	/* a measurement and the fields below */
	unsigned int ratio[3];	/* oversampling, indexed by channel */
	u8 trim_low[26], trim_high[7];
	struct bme280_trim trim;
	struct bme280_sample last;
};

static int bme280_read(struct bme280 *b, u8 reg, void *buf, unsigned int len)
{
	return spi_write_then_read(b->spi, &reg, 1, buf, len);
}

/* Appendix 9.1, maximum values. */
static unsigned int bme280_measure_us(const struct bme280 *b)
{
	return 1250 + 2300 * b->ratio[BME280_TEMP] + 2300 * b->ratio[BME280_PRESS] + 575 +
	       2300 * b->ratio[BME280_HUMID] + 575;
}

static int bme280_measure(struct bme280 *b)
{
	/* Register value 1 is x1, 2 is x2, 3 is x4 and so on (tables 20, 23, 24). */
	u8 hum = ilog2(b->ratio[BME280_HUMID]) + 1;
	u8 meas = FIELD_PREP(BME280_OSRS_T, ilog2(b->ratio[BME280_TEMP]) + 1) |
		  FIELD_PREP(BME280_OSRS_P, ilog2(b->ratio[BME280_PRESS]) + 1);
	/* ctrl_hum takes effect with the ctrl_meas write after it (5.4.3). */
	u8 start[] = {
		BME280_WR(BME280_CTRL_HUM), hum,
		BME280_WR(BME280_CTRL_MEAS), meas | BME280_MODE_FORCED,
	};
	u8 regs[BME280_DATA + 8 - BME280_STATUS];
	int ret;

	ret = spi_write_then_read(b->spi, start, sizeof(start), NULL, 0);
	if (ret)
		return ret;
	fsleep(bme280_measure_us(b));
	ret = bme280_read(b, BME280_STATUS, regs, sizeof(regs));
	if (ret)
		return ret;
	/*
	 * The sensor goes back to sleep by itself, so ctrl_meas must read as
	 * written with the mode cleared. A missing sensor reads as all ones.
	 */
	if (regs[BME280_CTRL_MEAS - BME280_STATUS] != meas || regs[0] & BME280_STATUS_BUSY)
		return -EIO;
	bme280_parse_adc(&b->last, regs + BME280_DATA - BME280_STATUS);
	return bme280_compensate(&b->trim, &b->last) ? 0 : -ERANGE;
}

static int bme280_read_raw(struct iio_dev *indio_dev, struct iio_chan_spec const *chan,
			   int *val, int *val2, long mask)
{
	struct bme280 *b = iio_priv(indio_dev);
	int ret;

	guard(mutex)(&b->lock);
	switch (mask) {
	case IIO_CHAN_INFO_OVERSAMPLING_RATIO:
		*val = b->ratio[chan->address];
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_PROCESSED:
		ret = bme280_measure(b);
		if (ret)
			return ret;
		switch (chan->address) {
		case BME280_TEMP:	/* milli degC */
			*val = b->last.temp_centi * 10;
			return IIO_VAL_INT;
		case BME280_PRESS:	/* kPa */
			*val = b->last.press_pa / 1000;
			*val2 = b->last.press_pa % 1000 * 1000;
			return IIO_VAL_INT_PLUS_MICRO;
		case BME280_HUMID:	/* milli percent */
			*val = b->last.humid_q10 * 1000 / 1024;
			return IIO_VAL_INT;
		}
		return -EINVAL;
	default:
		return -EINVAL;
	}
}

static int bme280_write_raw(struct iio_dev *indio_dev, struct iio_chan_spec const *chan,
			    int val, int val2, long mask)
{
	struct bme280 *b = iio_priv(indio_dev);

	if (mask != IIO_CHAN_INFO_OVERSAMPLING_RATIO)
		return -EINVAL;
	if (val < 1 || val > 16 || !is_power_of_2(val) || val2)
		return -EINVAL;
	guard(mutex)(&b->lock);
	b->ratio[chan->address] = val;
	return 0;
}

static int bme280_read_avail(struct iio_dev *indio_dev, struct iio_chan_spec const *chan,
			     const int **vals, int *type, int *length, long mask)
{
	static const int ratios[] = { 1, 2, 4, 8, 16 };

	if (mask != IIO_CHAN_INFO_OVERSAMPLING_RATIO)
		return -EINVAL;
	*vals = ratios;
	*type = IIO_VAL_INT;
	*length = ARRAY_SIZE(ratios);
	return IIO_AVAIL_LIST;
}

static const struct iio_info bme280_info = {
	.read_raw = bme280_read_raw,
	.write_raw = bme280_write_raw,
	.read_avail = bme280_read_avail,
};

#define BME280_CHANNEL(_type, _address) {					\
	.type = _type,								\
	.address = _address,							\
	.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED) |			\
			      BIT(IIO_CHAN_INFO_OVERSAMPLING_RATIO),		\
	.info_mask_separate_available = BIT(IIO_CHAN_INFO_OVERSAMPLING_RATIO),	\
}

static const struct iio_chan_spec bme280_channels[] = {
	BME280_CHANNEL(IIO_TEMP, BME280_TEMP),
	BME280_CHANNEL(IIO_PRESSURE, BME280_PRESS),
	BME280_CHANNEL(IIO_HUMIDITYRELATIVE, BME280_HUMID),
};

/* Registers next to the results, to check them with another implementation. */
static int bme280_last_show(struct seq_file *s, void *unused)
{
	struct bme280 *b = s->private;

	guard(mutex)(&b->lock);
	seq_printf(s, "%26phN %7phN\n", b->trim_low, b->trim_high);
	seq_printf(s, "%u %u %u %d %u %u\n", b->last.adc_t, b->last.adc_p, b->last.adc_h,
		   b->last.temp_centi, b->last.press_pa, b->last.humid_q10);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bme280_last);

static void bme280_remove_debugfs(void *dir)
{
	debugfs_remove(dir);
}

static int bme280_start(struct bme280 *b)
{
	u8 reset[] = { BME280_WR(BME280_RESET), BME280_RESET_VALUE };
	u8 id, status;
	int ret;

	ret = bme280_read(b, BME280_ID, &id, 1);
	if (ret)
		return ret;
	if (id != BME280_ID_VALUE)
		return dev_err_probe(&b->spi->dev, -ENODEV, "no BME280: chip id 0x%02x\n", id);

	ret = spi_write_then_read(b->spi, reset, sizeof(reset), NULL, 0);
	if (ret)
		return ret;
	fsleep(2000);	/* start-up time, table 1 */
	ret = bme280_read(b, BME280_STATUS, &status, 1);
	if (ret)
		return ret;
	if (status & BME280_STATUS_UPDATE)
		return -EIO;

	ret = bme280_read(b, BME280_TRIM_LOW, b->trim_low, sizeof(b->trim_low));
	if (ret)
		return ret;
	ret = bme280_read(b, BME280_TRIM_HIGH, b->trim_high, sizeof(b->trim_high));
	if (ret)
		return ret;
	bme280_parse_trim(&b->trim, b->trim_low, b->trim_high);
	return 0;
}

static int bme280_probe(struct spi_device *spi)
{
	struct iio_dev *indio_dev;
	struct dentry *dir;
	struct bme280 *b;
	int ret;

	indio_dev = devm_iio_device_alloc(&spi->dev, sizeof(*b));
	if (!indio_dev)
		return -ENOMEM;
	b = iio_priv(indio_dev);
	b->spi = spi;
	b->ratio[BME280_TEMP] = 1;
	b->ratio[BME280_PRESS] = 1;
	b->ratio[BME280_HUMID] = 1;
	ret = devm_mutex_init(&spi->dev, &b->lock);
	if (ret)
		return ret;
	ret = bme280_start(b);
	if (ret)
		return ret;

	indio_dev->name = "bme280";
	indio_dev->info = &bme280_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = bme280_channels;
	indio_dev->num_channels = ARRAY_SIZE(bme280_channels);

	/* The IIO core makes a debugfs directory only for debugfs_reg_access. */
	dir = debugfs_create_dir("lsb_bme280", NULL);
	debugfs_create_file("last_sample", 0400, dir, b, &bme280_last_fops);
	ret = devm_add_action_or_reset(&spi->dev, bme280_remove_debugfs, dir);
	if (ret)
		return ret;
	return devm_iio_device_register(&spi->dev, indio_dev);
}

static const struct of_device_id bme280_of_match[] = {
	{ .compatible = "bosch,bme280" },
	{ }
};
MODULE_DEVICE_TABLE(of, bme280_of_match);

static const struct spi_device_id bme280_id[] = {
	{ "bme280" },
	{ }
};
MODULE_DEVICE_TABLE(spi, bme280_id);

static struct spi_driver bme280_driver = {
	.probe = bme280_probe,
	.id_table = bme280_id,
	.driver = {
		.name = "lsb_bme280",
		.of_match_table = bme280_of_match,
	},
};
module_spi_driver(bme280_driver);

MODULE_DESCRIPTION("Bosch BME280 temperature, pressure and humidity sensor");
MODULE_LICENSE("GPL");
