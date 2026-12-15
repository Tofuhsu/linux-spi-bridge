#include "bridge.h"

#include "lsb_frame.h"

static const bridge_ops_t *ops;

static uint8_t in[LSB_MAX_COBS];
static unsigned in_length;
static bool in_overflow;

/* The last XFER reply as sent, for a repeated request. */
static uint8_t kept[LSB_MAX_WIRE];
static unsigned kept_length; /* 0: nothing kept */
static uint8_t kept_seq;

static uint32_t good, damaged, transfers, repeats;

uint32_t bridge_crc32(const uint8_t *data, unsigned length)
{
    /* CRC-32, reflected polynomial 0xEDB88320, four bits at a time. */
    static const uint32_t table[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u,
        0x4DB26158u, 0x5005713Cu, 0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
    };
    uint32_t crc = 0xFFFFFFFFu;
    for (unsigned i = 0; i < length; ++i) {
        crc ^= data[i];
        crc = (crc >> 4) ^ table[crc & 15u];
        crc = (crc >> 4) ^ table[crc & 15u];
    }
    return ~crc;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8u * i));
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* raw has the payload in place and room for the CRC. Returns the wire length. */
static unsigned build(uint8_t *raw, uint8_t type, uint8_t seq, uint8_t arg, unsigned length, uint8_t *wire)
{
    raw[0] = type;
    raw[1] = seq;
    raw[2] = arg;
    raw[3] = (uint8_t)length;
    put_le32(raw + LSB_HEADER + length, bridge_crc32(raw, LSB_HEADER + length));
    wire[0] = 0;
    unsigned n = 1u + lsb_cobs_encode(raw, LSB_HEADER + length + LSB_CRC, wire + 1);
    wire[n++] = 0;
    return n;
}

static void reply(uint8_t *raw, uint8_t type, uint8_t seq, uint8_t arg, unsigned length)
{
    uint8_t wire[LSB_MAX_WIRE];
    ops->send(wire, build(raw, type, seq, arg, length, wire));
}

static void transfer(const uint8_t *request, unsigned length)
{
    uint8_t raw[LSB_MAX_RAW], status = LSB_OK;
    if (kept_length && kept_seq == request[1]) {
        repeats++;
        ops->send(kept, kept_length);
        return;
    }
    if (length == 0 || request[2] > 3) {
        status = LSB_EINVAL;
        length = 0;
    } else {
        transfers++;
        if (!ops->spi(request[2], request + LSB_HEADER, raw + LSB_HEADER, length)) {
            status = LSB_EIO;
            length = 0;
        }
    }
    kept_seq = request[1];
    kept_length = build(raw, LSB_XFER | LSB_REPLY, kept_seq, status, length, kept);
    ops->send(kept, kept_length);
}

static void frame(uint8_t *f, int size)
{
    uint8_t raw[LSB_MAX_RAW];
    uint8_t *data = raw + LSB_HEADER;
    if (size < LSB_HEADER + LSB_CRC || size != LSB_HEADER + f[3] + LSB_CRC ||
        get_le32(f + size - LSB_CRC) != bridge_crc32(f, (unsigned)size - LSB_CRC)) {
        damaged++;
        reply(raw, LSB_NAK, 0, 0, 0); /* the sequence number cannot be trusted */
        return;
    }
    good++;
    /* Any other request means the host is done with the last transfer. Without
     * this, 255 STATS in a row bring the old sequence number back. */
    if (f[0] != LSB_XFER) kept_length = 0;
    switch (f[0]) {
    case LSB_HELLO:
        data[0] = LSB_VERSION;
        data[1] = LSB_MAX_DATA;
        data[2] = (uint8_t)ops->spi_khz;
        data[3] = (uint8_t)(ops->spi_khz >> 8);
        reply(raw, LSB_HELLO | LSB_REPLY, f[1], LSB_OK, 4);
        break;
    case LSB_XFER:
        transfer(f, f[3]);
        break;
    case LSB_STATS: {
        const uint32_t words[LSB_STATS_WORDS] = {good, damaged, transfers, repeats,
                                                 ops->dropped(), ops->overruns()};
        for (unsigned i = 0; i < LSB_STATS_WORDS; ++i) put_le32(data + 4u * i, words[i]);
        reply(raw, LSB_STATS | LSB_REPLY, f[1], LSB_OK, 4u * LSB_STATS_WORDS);
        break;
    }
    default:
        reply(raw, f[0] | LSB_REPLY, f[1], LSB_EINVAL, 0);
        break;
    }
}

void bridge_init(const bridge_ops_t *o)
{
    ops = o;
    in_length = kept_length = 0;
    in_overflow = false;
    good = damaged = transfers = repeats = 0;
}

void bridge_byte(uint8_t byte)
{
    if (byte != 0) {
        if (in_length < sizeof in) in[in_length++] = byte;
        else in_overflow = true;
        return;
    }
    if (in_length) frame(in, in_overflow ? -1 : lsb_cobs_decode(in, in_length));
    in_length = 0;
    in_overflow = false;
}
