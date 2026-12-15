// SPDX-License-Identifier: GPL-2.0
/*
 * SPI controller behind a UART: every SPI message becomes one request to an
 * STM32 that clocks the bytes out. lsb_frame.h describes the frames.
 */
#include <linux/cleanup.h>
#include <linux/crc32.h>
#include <linux/debugfs.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/random.h>
#include <linux/seq_file.h>
#include <linux/serdev.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include <linux/wait.h>

#include "lsb_frame.h"

#define LSB_BAUD	115200
#define LSB_TRIES	5
/*
 * The longest request and reply are 75 bytes each, 13 ms together at 115200
 * baud. The rest is for USB and scheduling on both sides.
 */
#define LSB_TIMEOUT_MS	100
/*
 * After damage, wait this long before sending again. One bad frame can arrive
 * as several pieces, and each piece looks like new damage. The longest frame
 * takes 6.5 ms.
 */
#define LSB_SETTLE_MS	15

enum lsb_state { LSB_IDLE, LSB_WAITING, LSB_DAMAGED, LSB_DONE };

struct lsb {
	struct serdev_device *serdev;
	struct dentry *debugfs;
	u16 spi_khz;

	struct mutex lock;	/* one request at a time; also the fields below */
	u8 seq;
	bool synced;		/* HELLO answered and no request failed since */
	u8 raw[LSB_MAX_RAW];
	u8 wire[LSB_MAX_WIRE];
	u8 reply[LSB_MAX_DATA];	/* valid after lsb_request() returned >= 0 */
	u8 reply_arg;
	u32 requests, retries, timeouts, failures;

	spinlock_t rx_lock;	/* the fields below, shared with receive_buf */
	u8 rx[LSB_MAX_COBS];
	unsigned int rx_len;
	bool rx_overflow;
	enum lsb_state state;
	u8 want_type, want_seq;
	u8 reply_len;
	u32 damaged, naks, stale;
	wait_queue_head_t wait;	/* woken when state changes */
};

static bool lsb_is_waiting(const struct lsb *lsb)
{
	return lsb->state == LSB_WAITING || lsb->state == LSB_DAMAGED;
}

/* One complete frame without its zero markers is in lsb->rx. */
static void lsb_rx_frame(struct lsb *lsb)
{
	u8 *f = lsb->rx;
	int len = lsb->rx_overflow ? -1 : lsb_cobs_decode(f, lsb->rx_len);

	if (len < LSB_HEADER + LSB_CRC || len != LSB_HEADER + f[3] + LSB_CRC ||
	    get_unaligned_le32(f + len - LSB_CRC) != ~crc32_le(~0, f, len - LSB_CRC)) {
		lsb->damaged++;
	} else if (f[0] == LSB_NAK) {
		lsb->naks++;
	} else {
		if (lsb_is_waiting(lsb) && f[0] == lsb->want_type && f[1] == lsb->want_seq) {
			lsb->reply_arg = f[2];
			lsb->reply_len = f[3];
			memcpy(lsb->reply, f + LSB_HEADER, f[3]);
			WRITE_ONCE(lsb->state, LSB_DONE);
			wake_up(&lsb->wait);
		} else {
			/* The second reply to a request that was sent twice. */
			lsb->stale++;
		}
		return;
	}
	if (lsb->state == LSB_WAITING) {
		WRITE_ONCE(lsb->state, LSB_DAMAGED);
		wake_up(&lsb->wait);
	}
}

static size_t lsb_receive(struct serdev_device *serdev, const u8 *buf, size_t count)
{
	struct lsb *lsb = serdev_device_get_drvdata(serdev);
	size_t i;

	guard(spinlock)(&lsb->rx_lock);
	for (i = 0; i < count; i++) {
		if (buf[i]) {
			if (lsb->rx_len < sizeof(lsb->rx))
				lsb->rx[lsb->rx_len++] = buf[i];
			else
				lsb->rx_overflow = true;
			continue;
		}
		if (lsb->rx_len)
			lsb_rx_frame(lsb);
		lsb->rx_len = 0;
		lsb->rx_overflow = false;
	}
	return count;
}

static const struct serdev_device_ops lsb_serdev_ops = {
	.receive_buf = lsb_receive,
	.write_wakeup = serdev_device_write_wakeup,
};

/* Returns the reply length. The reply to an earlier try is just as good. */
static int lsb_try(struct lsb *lsb, unsigned int wire_len)
{
	enum lsb_state state;
	int ret;

	scoped_guard(spinlock, &lsb->rx_lock)
		WRITE_ONCE(lsb->state, LSB_WAITING);
	ret = serdev_device_write(lsb->serdev, lsb->wire, wire_len,
				  msecs_to_jiffies(LSB_TIMEOUT_MS));
	if (ret == wire_len &&
	    wait_event_timeout(lsb->wait, READ_ONCE(lsb->state) != LSB_WAITING,
			       msecs_to_jiffies(LSB_TIMEOUT_MS)))
		wait_event_timeout(lsb->wait, READ_ONCE(lsb->state) == LSB_DONE,
				   msecs_to_jiffies(LSB_SETTLE_MS));

	guard(spinlock)(&lsb->rx_lock);
	state = lsb->state;
	WRITE_ONCE(lsb->state, LSB_IDLE);
	if (state == LSB_DONE)
		return lsb->reply_len;
	if (ret < 0)
		return ret;
	return state == LSB_DAMAGED ? -EBADMSG : -ETIMEDOUT;
}

/*
 * Send the payload that is already in lsb->raw. Returns the reply length.
 * Gives up after LSB_TRIES * 2 * LSB_TIMEOUT_MS at most.
 */
static int lsb_request(struct lsb *lsb, u8 type, u8 arg, unsigned int len)
{
	u8 *raw = lsb->raw;
	unsigned int wire_len, i;
	int ret;

	raw[0] = type;
	raw[1] = ++lsb->seq;
	raw[2] = arg;
	raw[3] = len;
	put_unaligned_le32(~crc32_le(~0, raw, LSB_HEADER + len), raw + LSB_HEADER + len);
	lsb->wire[0] = 0;
	wire_len = 1 + lsb_cobs_encode(raw, LSB_HEADER + len + LSB_CRC, lsb->wire + 1);
	lsb->wire[wire_len++] = 0;

	scoped_guard(spinlock, &lsb->rx_lock) {
		lsb->want_type = type | LSB_REPLY;
		lsb->want_seq = lsb->seq;
	}
	lsb->requests++;
	for (i = 0; i < LSB_TRIES; i++) {
		lsb->retries += i > 0;
		ret = lsb_try(lsb, wire_len);
		if (ret >= 0)
			return ret;
		lsb->timeouts += ret == -ETIMEDOUT;
	}
	lsb->failures++;
	lsb->synced = false;
	return ret;
}

/*
 * Make the bridge forget its last reply. A sequence number that comes round
 * again after an outage would otherwise get an old answer.
 */
static int lsb_sync(struct lsb *lsb)
{
	int ret = lsb_request(lsb, LSB_HELLO, 0, 0);

	if (ret < 0)
		return ret;
	if (ret != 4 || lsb->reply[0] != LSB_VERSION || lsb->reply[1] < LSB_MAX_DATA)
		return -EPROTO;
	lsb->spi_khz = get_unaligned_le16(lsb->reply + 2);
	lsb->synced = true;
	return 0;
}

/* The bridge holds the chip select for one request, so a message is one request. */
static int lsb_message(struct lsb *lsb, struct spi_message *msg)
{
	struct spi_transfer *xfer;
	unsigned int len = 0;
	int ret;

	if (!lsb->synced) {
		ret = lsb_sync(lsb);
		if (ret)
			return ret;
	}
	list_for_each_entry(xfer, &msg->transfers, transfer_list) {
		if (xfer->cs_change || xfer->delay.value || xfer->word_delay.value)
			return -EOPNOTSUPP;
		if (xfer->len > LSB_MAX_DATA - len)
			return -EMSGSIZE;
		if (xfer->tx_buf)
			memcpy(lsb->raw + LSB_HEADER + len, xfer->tx_buf, xfer->len);
		else
			memset(lsb->raw + LSB_HEADER + len, 0, xfer->len);
		len += xfer->len;
	}
	if (!len)
		return 0;

	ret = lsb_request(lsb, LSB_XFER, msg->spi->mode & SPI_MODE_X_MASK, len);
	if (ret < 0)
		return ret;
	if (lsb->reply_arg != LSB_OK || ret != len)
		return -EIO;

	len = 0;
	list_for_each_entry(xfer, &msg->transfers, transfer_list) {
		if (xfer->rx_buf)
			memcpy(xfer->rx_buf, lsb->reply + len, xfer->len);
		xfer->effective_speed_hz = lsb->spi_khz * 1000;
		len += xfer->len;
	}
	msg->actual_length = len;
	return 0;
}

static int lsb_transfer_one_message(struct spi_controller *ctlr, struct spi_message *msg)
{
	struct lsb *lsb = spi_controller_get_devdata(ctlr);

	scoped_guard(mutex, &lsb->lock)
		msg->status = lsb_message(lsb, msg);
	spi_finalize_current_message(ctlr);
	return 0;
}

static size_t lsb_max_size(struct spi_device *spi)
{
	return LSB_MAX_DATA;
}

static int lsb_stats_show(struct seq_file *s, void *unused)
{
	static const char * const names[LSB_STATS_WORDS] = {
		"good", "damaged", "transfers", "repeats", "dropped", "overruns",
	};
	struct lsb *lsb = s->private;
	int ret, i;

	guard(mutex)(&lsb->lock);
	seq_printf(s, "host requests %u\nhost retries %u\nhost timeouts %u\nhost failures %u\n",
		   lsb->requests, lsb->retries, lsb->timeouts, lsb->failures);
	scoped_guard(spinlock, &lsb->rx_lock)
		seq_printf(s, "host damaged %u\nhost naks %u\nhost stale %u\n",
			   lsb->damaged, lsb->naks, lsb->stale);
	ret = lsb_request(lsb, LSB_STATS, 0, 0);
	if (ret < 0)
		return ret;
	if (ret != 4 * LSB_STATS_WORDS)
		return -EPROTO;
	for (i = 0; i < LSB_STATS_WORDS; i++)
		seq_printf(s, "bridge %s %u\n", names[i], get_unaligned_le32(lsb->reply + 4 * i));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(lsb_stats);

static void lsb_remove_debugfs(void *dir)
{
	debugfs_remove(dir);
}

static int lsb_probe(struct serdev_device *serdev)
{
	struct device *dev = &serdev->dev;
	struct spi_controller *ctlr;
	struct lsb *lsb;
	int ret;

	ctlr = devm_spi_alloc_host(dev, sizeof(*lsb));
	if (!ctlr)
		return -ENOMEM;
	lsb = spi_controller_get_devdata(ctlr);
	lsb->serdev = serdev;
	lsb->seq = get_random_u8();
	spin_lock_init(&lsb->rx_lock);
	init_waitqueue_head(&lsb->wait);
	ret = devm_mutex_init(dev, &lsb->lock);
	if (ret)
		return ret;

	serdev_device_set_drvdata(serdev, lsb);
	serdev_device_set_client_ops(serdev, &lsb_serdev_ops);
	ret = devm_serdev_device_open(dev, serdev);
	if (ret)
		return dev_err_probe(dev, ret, "cannot open the UART\n");
	serdev_device_set_baudrate(serdev, LSB_BAUD);
	serdev_device_set_flow_control(serdev, false);

	scoped_guard(mutex, &lsb->lock)
		ret = lsb_sync(lsb);
	if (ret)
		return dev_err_probe(dev, ret, "no answer from the bridge\n");

	lsb->debugfs = debugfs_create_dir("lsb_spi", NULL);
	debugfs_create_file("stats", 0400, lsb->debugfs, lsb, &lsb_stats_fops);
	ret = devm_add_action_or_reset(dev, lsb_remove_debugfs, lsb->debugfs);
	if (ret)
		return ret;

	ctlr->dev.of_node = dev->of_node;
	ctlr->bus_num = -1;
	ctlr->num_chipselect = 1;
	ctlr->mode_bits = SPI_CPOL | SPI_CPHA;
	ctlr->bits_per_word_mask = SPI_BPW_MASK(8);
	/* One fixed clock. The core refuses a device that needs a slower one. */
	ctlr->min_speed_hz = lsb->spi_khz * 1000;
	ctlr->max_speed_hz = lsb->spi_khz * 1000;
	ctlr->max_transfer_size = lsb_max_size;
	ctlr->max_message_size = lsb_max_size;
	ctlr->transfer_one_message = lsb_transfer_one_message;

	/*
	 * Registered last, so it goes away first: SPI devices can still reach
	 * the bridge from their remove().
	 */
	ret = devm_spi_register_controller(dev, ctlr);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register the SPI controller\n");
	dev_info(dev, "SPI bridge version %d, %u kHz\n", LSB_VERSION, lsb->spi_khz);
	return 0;
}

static const struct of_device_id lsb_of_match[] = {
	{ .compatible = "lsb,uart-spi-bridge" },
	{ }
};
MODULE_DEVICE_TABLE(of, lsb_of_match);

static struct serdev_device_driver lsb_driver = {
	.probe = lsb_probe,
	.driver = {
		.name = "lsb_spi",
		.of_match_table = lsb_of_match,
	},
};
module_serdev_device_driver(lsb_driver);

MODULE_DESCRIPTION("SPI controller behind an STM32 on a UART");
MODULE_LICENSE("GPL");
