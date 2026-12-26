// A Satochip or SeedKeeper that answers with whatever it likes, before the
// encrypted channel is up and inside it. Inside, this file plays the card and
// encrypts the answers itself, so they reach the code behind the channel.
//
// Input: [which][its answers]
#include <wally_core.h>
#include <wally_crypto.h>

#include "fuzz.h"
#include "kiss_satocard.h"
#include "kiss_satochip.h"
#include "kiss_seedkeeper.h"

static fz_in g_in;
static int g_inside;
static const uint8_t KEY[16] = { 1, 2, 3 };

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    (void)argc; (void)argv;
    MUST(wally_init(0) == WALLY_OK, "libwally did not start");
    return 0;
}

static int xfer(void *ctx, const uint8_t *cmd, size_t cmd_len, uint8_t *resp,
                size_t cap, size_t *resp_len, uint16_t *sw)
{
    (void)ctx; (void)cmd; (void)cmd_len;
    if (!g_in.n) return -1;
    uint8_t f = fz_u8(&g_in);
    size_t n = fz_u8(&g_in) | (size_t)(f & 1) << 8;
    *sw = f & 6 ? 0x9000 : fz_u16(&g_in);
    uint8_t plain[512];
    n = fz_take(&g_in, plain, n);
    if (g_inside && n && !(f & 8)) {
        // [IV 16][length 2][ciphertext], as the card sends it
        size_t ct = 0, room = cap < 18 ? 0 : (cap - 18) & ~(size_t)15;
        if (n / 16 * 16 + 16 > room) return -1;
        memset(resp, 5, 16);
        MUST(wally_aes_cbc(KEY, 16, resp, 16, plain, n, AES_FLAG_ENCRYPT,
                           resp + 18, room, &ct) == WALLY_OK, "harness encryption");
        resp[16] = (uint8_t)(ct >> 8);
        resp[17] = (uint8_t)ct;
        *resp_len = 18 + ct;
        return 0;
    }
    if (n > cap) n = cap;
    memcpy(resp, plain, n);
    *resp_len = n;
    return 0;
}

static uint8_t g_rng;
static void rng(uint8_t *o, size_t n) { while (n--) o[n] = ++g_rng; }

static void ended(const char *words, size_t words_cap, const char *pass, size_t pass_cap, int rc)
{
    MUST(memchr(words, 0, words_cap) && memchr(pass, 0, pass_cap), "text without an end");
    if (rc) MUST(!words[0] && !pass[0], "words left behind after a refusal");
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 3) return 0;
    char words[256], pass[128];
    int which = data[0] % 5, seedkeeper = data[0] >> 7;
    g_in = (fz_in){ data + 1, size - 1 };
    g_rng = 0;

    if (which == 0) {                            // an exported entry on its own
        uint8_t type = fz_u8(&g_in), sub = fz_u8(&g_in);
        uint8_t *x = fz_copy(g_in.p, g_in.n);
        int rc = kiss_sk_decode(type, sub, x, g_in.n, words, sizeof words, pass, sizeof pass);
        ended(words, sizeof words, pass, sizeof pass, rc);
        free(x);
        return 0;
    }
    if (which == 1) {                            // a certificate on its own
        static const uint8_t ANCHOR[65] = {      // the curve's own base point
            0x04, 0x79,0xBE,0x66,0x7E,0xF9,0xDC,0xBB,0xAC,0x55,0xA0,0x62,0x95,0xCE,0x87,0x0B,0x07,
            0x02,0x9B,0xFC,0xDB,0x2D,0xCE,0x28,0xD9,0x59,0xF2,0x81,0x5B,0x16,0xF8,0x17,0x98,
            0x48,0x3A,0xDA,0x77,0x26,0xA3,0xC4,0x65,0x5D,0xA4,0xFB,0xFC,0x0E,0x11,0x08,0xA8,
            0xFD,0x17,0xB4,0x48,0xA6,0x85,0x54,0x19,0x9C,0x47,0xD0,0x8F,0xFB,0x10,0xD4,0xB8 };
        uint8_t pub[65];
        uint8_t *x = fz_copy(g_in.p, g_in.n);
        kiss_satocard_check_cert(x, g_in.n, ANCHOR, pub);
        free(x);
        return 0;
    }

    kiss_satocard c;
    kiss_satocard_init(&c, seedkeeper ? SC_APPLET_SEEDKEEPER : SC_APPLET_SATOCHIP, xfer, NULL, rng);
    g_inside = 0;
    if (which == 2) {                            // from the first command on
        int tries = 0;
        // A card its owner flashed passes the check with no certificate, so
        // passing is allowed. Passing without saying so is not.
        int ok = 0;
        if (kiss_satocard_open(&c) == 0 && kiss_satocard_verify_pin(&c, "1234", 4, &tries) == 0)
            ok = kiss_satocard_genuine(&c) == SC_OK;
        MUST(c.genuine == ok, "the check's answer and the session disagree");
        if (ok) MUST(kiss_satocard_channel_signed_by(&c, c.authentikey),
                     "passed on a key that did not sign this channel");
        kiss_satocard_close(&c);
        return 0;
    }
    g_inside = 1;
    c.channel = c.pin_ok = c.genuine = c.setup_done = true;
    c.iv_counter = 1;
    memcpy(c.enc_key, KEY, sizeof KEY);
    c.authentikey[0] = 0x04;                     // no point: nothing it signs can hold
    if (which == 3) {
        kiss_sk_header list[8];
        int n = 0;
        if (kiss_sk_list(&c, list, 8, &n) == 0) {
            MUST(n >= 0 && n <= 8, "entry count");
            for (int i = 0; i < n; i++)
                MUST(memchr(list[i].label, 0, sizeof list[i].label), "label without an end");
        }
        int rc = kiss_sk_load(&c, 1, words, sizeof words, pass, sizeof pass);
        MUST(rc, "loaded a seed the card's key did not sign");
        ended(words, sizeof words, pass, sizeof pass, rc);
    } else {
        static const uint32_t PATH[] = { 0x80000054, 0x80000000, 0x80000000, 0, 5 };
        uint8_t pub[33], chain[32], hash[32] = { 9 }, der[72];
        size_t n = 0;
        MUST(kiss_satochip_pubkey(&c, PATH, 5, pub, chain) != 0, "took a key the card did not sign");
        MUST(kiss_satochip_sign(&c, PATH, 5, hash, der, &n) != 0, "took a signature from no key");
    }
    kiss_satocard_close(&c);
    return 0;
}
