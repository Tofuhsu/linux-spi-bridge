/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Frame format between the Linux SPI controller driver and the STM32 bridge.
 * Both sides compile this file; tests/link.py implements it a second time.
 *
 *   0x00 | COBS( type seq arg len | payload | crc32 LE ) | 0x00
 *
 * COBS removes every zero byte from a frame, so 0x00 always marks a frame
 * boundary and the receiver finds the next frame after any damage. The frame
 * starts with a zero too: a retry is then readable even when the end marker of
 * the frame before it was lost. The CRC is the usual CRC-32 (IEEE 802.3) over
 * header and payload.
 *
 * The host sends one request and waits for the reply with the same type and
 * sequence number. It sends the same bytes again after a NAK or a timeout. The
 * bridge keeps its last XFER reply and repeats it for a repeated sequence
 * number, so a retry never clocks the SPI bus twice. Any other request clears
 * that memory. The host sends HELLO at start and after every failed request.
 */
#ifndef LSB_FRAME_H
#define LSB_FRAME_H

#define LSB_VERSION	1

/* Requests. A reply has LSB_REPLY set in the type. */
#define LSB_HELLO	0x01	/* reply: version, max data, SPI clock in kHz LE16 */
#define LSB_XFER	0x02	/* arg: SPI mode 0-3; payload: MOSI bytes; reply: MISO bytes */
#define LSB_STATS	0x03	/* reply: LSB_STATS_WORDS counters, LE32 each */
#define LSB_REPLY	0x80
#define LSB_NAK		0x7f	/* bridge received a damaged frame */

/* The arg byte of a reply. */
#define LSB_OK		0
#define LSB_EINVAL	1	/* unknown type, bad length or SPI mode */
#define LSB_EIO		2	/* SPI peripheral did not finish */

#define LSB_STATS_WORDS	6	/* good, damaged, transfers, repeats, dropped, overruns */

#define LSB_HEADER	4
#define LSB_CRC		4
#define LSB_MAX_DATA	64
#define LSB_MAX_RAW	(LSB_HEADER + LSB_MAX_DATA + LSB_CRC)
#define LSB_MAX_COBS	(LSB_MAX_RAW + 1)	/* one code byte up to 254 bytes */
#define LSB_MAX_WIRE	(LSB_MAX_COBS + 2)

/* Zero bytes become the distance to the next zero. in and out must not overlap. */
static inline unsigned int lsb_cobs_encode(const unsigned char *in, unsigned int len,
					   unsigned char *out)
{
	unsigned int code_at = 0, at = 1, i;
	unsigned char code = 1;

	for (i = 0; i < len; i++) {
		if (in[i]) {
			out[at++] = in[i];
			code++;
		} else {
			out[code_at] = code;
			code_at = at++;
			code = 1;
		}
	}
	out[code_at] = code;
	return at;
}

/* Decodes in place. Returns the length, or -1 if the block is malformed. */
static inline int lsb_cobs_decode(unsigned char *buf, unsigned int len)
{
	unsigned int in = 0, at = 0;

	while (in < len) {
		unsigned char code = buf[in++];
		unsigned int i;

		if (!code || in + code - 1 > len)
			return -1;
		for (i = 1; i < code; i++) {
			if (!buf[in])
				return -1;
			buf[at++] = buf[in++];
		}
		if (in < len)
			buf[at++] = 0;
	}
	return (int)at;
}

#endif
