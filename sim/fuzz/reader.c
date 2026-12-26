// A USB card reader or a FIDO key that answers with whatever it likes.
//
// Input: [which][its answers]
#include "fuzz.h"
#include "kiss_ccid.h"
#include "kiss_fido.h"

static fz_in g_in;

// One bulk transfer. flags: 0xff the reader is gone; bit 1 fix the header so
// the block inside it gets read; bit 2 fix the block's length and checksum;
// bit 3 report no error.
static uint8_t g_seq;
static int bulk(void *ctx, const uint8_t *out, size_t out_len, uint8_t *in,
                size_t cap, size_t *in_len, uint32_t timeout)
{
    (void)ctx; (void)timeout;
    if (out && out_len > 6) g_seq = out[6];
    if (!g_in.n) return -1;
    uint8_t flags = fz_u8(&g_in);
    size_t n = fz_u8(&g_in) | (size_t)(flags & 1) << 8;
    if (flags == 0xff) return -1;
    n = in ? fz_take(&g_in, in, n < cap ? n : cap) : 0;
    *in_len = n;
    if (in && flags & 2 && n >= 10) {
        size_t body = n - 10;
        in[0] = 0x80;
        in[1] = (uint8_t)body; in[2] = (uint8_t)(body >> 8); in[3] = in[4] = 0;
        in[6] = g_seq;
        if (flags & 4 && n >= 14) {
            uint8_t x = 0;
            in[12] = (uint8_t)(n - 14);
            for (size_t i = 10; i < n - 1; i++) x ^= in[i];
            in[n - 1] = x;
        }
        if (flags & 8) in[7] = in[8] = 0;
    }
    return 0;
}

static void use_reader(void)
{
    kiss_ccid c;
    kiss_ccid_reader r;
    memset(&r, 0, sizeof r);
    r.bulk_in_mps = r.bulk_out_mps = 64;
    r.protocols = 3;
    uint8_t f = fz_u8(&g_in);
    r.features = f & 1 ? 0x20000 | 0x40 : f & 2 ? 0x40000 : 0x10000;
    r.max_msg = f & 4 ? 271 : fz_u16(&g_in);
    r.max_ifsd = fz_u8(&g_in);
    kiss_ccid_init(&c, &r, fz_u16(&g_in), 1, bulk, NULL);
    if (kiss_ccid_power_on(&c) == 0) {
        static const size_t CMD[] = { 20, 20, 261 }, CAP[] = { 258, 16, 258 };
        uint8_t apdu[261] = { 0, 0xA4, 4, 0 };
        for (int i = 0; i < 3; i++) {
            uint8_t *out = malloc(CAP[i]);
            size_t n = 0;
            uint16_t sw;
            if (kiss_ccid_apdu(&c, apdu, CMD[i], out, CAP[i], &n, &sw) == 0)
                MUST(n <= CAP[i], "a card answer past the buffer");
            free(out);
        }
    }
    kiss_ccid_slot_status(&c);
    kiss_ccid_power_off(&c);
}

static int fido_xfer(void *ctx, const uint8_t *cmd, size_t cmd_len, uint8_t *resp,
                     size_t cap, size_t *resp_len, uint16_t *sw)
{
    (void)ctx; (void)cmd; (void)cmd_len;
    if (!g_in.n) return -1;
    uint8_t f = fz_u8(&g_in);
    size_t n = fz_u8(&g_in) | (size_t)(f & 3) << 8;
    *sw = f & 4 ? 0x9000 : f & 8 ? (uint16_t)(0x6100 | fz_u8(&g_in)) : fz_u16(&g_in);
    *resp_len = resp ? fz_take(&g_in, resp, n < cap ? n : cap) : 0;
    return 0;
}

static uint8_t g_rng;
static void rng(uint8_t *o, size_t n) { while (n--) o[n] = ++g_rng; }
static int ecdh(const uint8_t peer[64], uint8_t mine[64], uint8_t z[32])
{
    memset(mine, 3, 64);
    memcpy(z, peer, 32);
    return 0;
}
static int g_polls;
static bool keep_going(void) { return ++g_polls < 50; }
static void no_sleep(int ms) { (void)ms; }

static void use_fido(void)
{
    kiss_fido_io io = { fido_xfer, NULL, rng, ecdh, keep_going, no_sleep };
    uint8_t cred[FIDO_CRED_MAX], salt[32] = { 1 }, answer[32];
    size_t n = 0;
    uint8_t what = fz_u8(&g_in);
    g_rng = 0;
    g_polls = 0;
    if (what & 1 && kiss_fido_select(&io)) return;
    if (what & 2) {
        if (kiss_fido_make(&io, cred, &n) == 0) MUST(n <= FIDO_CRED_MAX, "credential length");
    } else {
        memset(cred, 7, 64);
        kiss_fido_answer(&io, cred, 64, salt, answer);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2) return 0;
    g_in = (fz_in){ data + 1, size - 1 };
    kiss_ccid_reader r;
    kiss_ccid c;
    uint8_t *x = fz_copy(g_in.p, g_in.n);
    memset(&r, 0, sizeof r);
    switch (data[0] % 4) {
    case 0: kiss_ccid_parse_config(x, g_in.n, &r); break;
    case 1: use_reader(); break;
    case 2:
        kiss_ccid_init(&c, &r, 0, 0, bulk, NULL);
        // 00 and FF are reserved, so an ATR that parses leaves neither as the
        // block size. The header says nothing about one that does not parse.
        if (kiss_ccid_parse_atr(&c, x, g_in.n) == 0)
            MUST(c.ifsc != 0x00 && c.ifsc != 0xFF, "a reserved block size was taken");
        break;
    case 3: use_fido(); break;
    }
    free(x);
    return 0;
}
