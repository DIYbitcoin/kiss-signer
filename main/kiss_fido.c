// FIDO2 hmac-secret over the smartcard path. See kiss_fido.h.
#include "kiss_fido.h"

#include <string.h>

#include "kiss_wipe.h"
#include "wally_crypto.h"

static const uint8_t FIDO_AID[] = { 0xA0, 0x00, 0x00, 0x06, 0x47, 0x2F, 0x00, 0x01 };
// The relying party the credential is made for. Never shown anywhere: a
// non-resident credential leaves no entry on the key to list.
static const char RP_ID[] = "kiss";

#define CMD_MAKE_CREDENTIAL 0x01
#define CMD_GET_ASSERTION   0x02
#define CMD_CLIENT_PIN      0x06

#define AD_UP 0x01   // authData flags: user present
#define AD_AT 0x40   //                 attested credential data follows
#define AD_ED 0x80   //                 extensions follow

#define SW_OK        0x9000
#define SW_UPDATE    0x9100  // NFCCTAP: still working, ask again
#define CHUNK        250

// One task talks to the key at a time (kiss_ykwatch), so these live here
// rather than on its stack. A makeCredential reply carries an attestation
// certificate and runs to about 1 KB.
static uint8_t s_tx[512];
static uint8_t s_rx[2048];

// ---- CBOR, just the parts CTAP needs ----

typedef struct { uint8_t *p; size_t n, cap; bool bad; } wbuf;

static void w_raw(wbuf *w, const void *d, size_t n)
{
    if (w->bad || n > w->cap - w->n) { w->bad = true; return; }
    memcpy(w->p + w->n, d, n);
    w->n += n;
}
static void w_head(wbuf *w, int major, uint32_t v)
{
    uint8_t b[5];
    size_t n;
    b[0] = (uint8_t)(major << 5);
    if (v < 24)          { b[0] |= (uint8_t)v; n = 1; }
    else if (v < 0x100)  { b[0] |= 24; b[1] = (uint8_t)v; n = 2; }
    else if (v < 0x10000){ b[0] |= 25; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)v; n = 3; }
    else { b[0] |= 26; b[1] = (uint8_t)(v >> 24); b[2] = (uint8_t)(v >> 16);
           b[3] = (uint8_t)(v >> 8); b[4] = (uint8_t)v; n = 5; }
    w_raw(w, b, n);
}
static void w_int(wbuf *w, int v)
{
    if (v >= 0) w_head(w, 0, (uint32_t)v);
    else        w_head(w, 1, (uint32_t)(-1 - v));
}
static void w_bytes(wbuf *w, const uint8_t *d, size_t n)
{
    w_head(w, 2, (uint32_t)n);
    w_raw(w, d, n);
}
static void w_text(wbuf *w, const char *s)
{
    size_t n = strlen(s);
    w_head(w, 3, (uint32_t)n);
    w_raw(w, s, n);
}
static void w_bool(wbuf *w, bool v)
{
    uint8_t b = v ? 0xF5 : 0xF4;
    w_raw(w, &b, 1);
}

typedef struct { const uint8_t *p, *end; } rbuf;

static bool r_head(rbuf *r, int *major, uint64_t *v)
{
    if (r->p >= r->end) return false;
    uint8_t ib = *r->p++;
    int ai = ib & 31;
    *major = ib >> 5;
    size_t extra = ai < 24 ? 0 : ai == 24 ? 1 : ai == 25 ? 2 : ai == 26 ? 4
                 : ai == 27 ? 8 : 99;
    if (extra == 99 || extra > (size_t)(r->end - r->p))
        return false;                    // indefinite lengths: never from CTAP
    uint64_t x = ai < 24 ? (uint64_t)ai : 0;
    for (size_t i = 0; i < extra; i++)
        x = x << 8 | *r->p++;
    *v = x;
    return true;
}

static size_t left(const rbuf *r) { return (size_t)(r->end - r->p); }

static bool r_skip(rbuf *r, int depth)
{
    int major;
    uint64_t v;
    if (depth > 8 || !r_head(r, &major, &v))
        return false;
    switch (major) {
    case 2: case 3:
        if (v > left(r)) return false;
        r->p += v;
        return true;
    case 4: case 5: {
        uint64_t items = major == 5 ? v * 2 : v;
        if (v > left(r) || items > left(r)) return false;   // each takes a byte
        for (uint64_t i = 0; i < items; i++)
            if (!r_skip(r, depth + 1)) return false;
        return true;
    }
    case 6:
        return r_skip(r, depth + 1);
    default:                              // ints, simple values, floats
        return true;
    }
}

static bool r_int(rbuf *r, int64_t *out)
{
    int major;
    uint64_t v;
    if (!r_head(r, &major, &v) || (major != 0 && major != 1) || v > 0x7FFFFFFF)
        return false;
    *out = major == 0 ? (int64_t)v : -1 - (int64_t)v;
    return true;
}

static bool r_bytes(rbuf *r, const uint8_t **d, size_t *n)
{
    int major;
    uint64_t v;
    if (!r_head(r, &major, &v) || major != 2 || v > left(r))
        return false;
    *d = r->p;
    *n = (size_t)v;
    r->p += v;
    return true;
}

// In the map at m, the value under an integer key (int_key) or a text key
// (text_key non-NULL). The value's cursor goes in *val.
static bool map_find(rbuf m, int64_t int_key, const char *text_key, rbuf *val)
{
    int major;
    uint64_t n;
    if (!r_head(&m, &major, &n) || major != 5 || n > left(&m))
        return false;
    for (uint64_t i = 0; i < n; i++) {
        bool hit = false;
        rbuf k = m;
        int km;
        uint64_t kv;
        if (!r_head(&k, &km, &kv))
            return false;
        if (!text_key && (km == 0 || km == 1)) {
            int64_t x;
            k = m;
            if (!r_int(&k, &x)) return false;
            hit = x == int_key;
        } else if (text_key && km == 3) {
            if (kv > left(&k)) return false;
            hit = kv == strlen(text_key) && memcmp(k.p, text_key, kv) == 0;
        }
        if (!r_skip(&m, 0)) return false;          // past the key
        if (hit) { *val = m; return true; }
        if (!r_skip(&m, 0)) return false;          // past the value
    }
    return false;
}

// ---- APDUs ----

// One APDU, following 61xx with GET RESPONSE until the whole reply is in.
static int exchange(const kiss_fido_io *io, const uint8_t *apdu, size_t n,
                    uint8_t *out, size_t cap, size_t *out_n, uint16_t *sw)
{
    uint8_t r[258];
    uint8_t get[5] = { 0x00, 0xC0, 0x00, 0x00, 0x00 };
    size_t rl = 0;
    *out_n = 0;
    int rc = io->xfer(io->ctx, apdu, n, r, sizeof r, &rl, sw);
    for (int rounds = 0; rc == 0; rounds++) {
        if (rl > sizeof r || rl > cap - *out_n) { rc = FIDO_ERR_REPLY; break; }
        memcpy(out + *out_n, r, rl);
        *out_n += rl;
        if ((*sw >> 8) != 0x61)
            break;
        if (rounds > 32) { rc = FIDO_ERR_REPLY; break; }
        get[4] = (uint8_t)*sw;
        rc = io->xfer(io->ctx, get, sizeof get, r, sizeof r, &rl, sw);
    }
    kiss_wipe(r, sizeof r);
    if (rc != 0)
        return rc == FIDO_ERR_REPLY ? FIDO_ERR_REPLY : FIDO_ERR_IO;
    return FIDO_OK;
}

static int ctap_status(uint8_t st)
{
    switch (st) {
    case 0x00: return FIDO_OK;
    case 0x2E: return FIDO_ERR_NOT_MINE;   // NO_CREDENTIALS
    case 0x27:                             // OPERATION_DENIED
    case 0x2F:                             // USER_ACTION_TIMEOUT
    case 0x3B: return FIDO_ERR_TOUCH;      // UP_REQUIRED
    case 0x2D: return FIDO_ERR_CANCEL;     // KEEPALIVE_CANCEL
    case 0x31: case 0x33: case 0x35:
    case 0x36: return FIDO_ERR_PIN;        // PIN_REQUIRED, PIN_AUTH_INVALID, ...
    case 0x2B: return FIDO_ERR_NO_HMAC;    // UNSUPPORTED_EXTENSION
    default:   return FIDO_ERR_REPLY;
    }
}

// Send one CTAP command (s_tx[0..len)) and wait for its reply, polling while
// the key waits for a touch. On FIDO_OK the reply's CBOR is in *resp.
static int ctap(const kiss_fido_io *io, size_t len, rbuf *resp)
{
    uint8_t apdu[5 + CHUNK + 1];
    size_t off = 0, n = 0;
    uint16_t sw = 0;
    int rc;
    // Command chaining (ISO 7816-4 CLA bit 0x10) for anything over a chunk.
    while (len - off > CHUNK) {
        apdu[0] = 0x90; apdu[1] = 0x10; apdu[2] = 0x80; apdu[3] = 0x00;
        apdu[4] = CHUNK;
        memcpy(apdu + 5, s_tx + off, CHUNK);
        rc = exchange(io, apdu, 5 + CHUNK, s_rx, sizeof s_rx, &n, &sw);
        if (rc) goto out;
        if (sw != SW_OK) { rc = FIDO_ERR_REPLY; goto out; }
        off += CHUNK;
    }
    // P1 0x80: this side polls with NFCCTAP_GETRESPONSE, so the key answers
    // 9100 at once while it waits for a touch instead of holding the line.
    apdu[0] = 0x80; apdu[1] = 0x10; apdu[2] = 0x80; apdu[3] = 0x00;
    apdu[4] = (uint8_t)(len - off);
    memcpy(apdu + 5, s_tx + off, len - off);
    apdu[5 + (len - off)] = 0x00;
    rc = exchange(io, apdu, 6 + (len - off), s_rx, sizeof s_rx, &n, &sw);
    // About a minute: the key gives up on a touch well before that itself.
    for (int polls = 0; rc == FIDO_OK && sw == SW_UPDATE; polls++) {
        bool stop = polls > 600 || (io->keep_going && !io->keep_going());
        if (!stop && io->sleep_ms) io->sleep_ms(100);
        uint8_t get[5] = { 0x80, 0x11, (uint8_t)(stop ? 0x11 : 0x00), 0x00, 0x00 };
        rc = exchange(io, get, sizeof get, s_rx, sizeof s_rx, &n, &sw);
        if (stop && rc == FIDO_OK && sw == SW_UPDATE) { rc = FIDO_ERR_CANCEL; break; }
    }
    if (rc) goto out;
    if (sw != SW_OK || n < 1) { rc = FIDO_ERR_REPLY; goto out; }
    rc = ctap_status(s_rx[0]);
    resp->p = s_rx + 1;
    resp->end = s_rx + n;
out:
    kiss_wipe(apdu, sizeof apdu);
    kiss_wipe(s_tx, sizeof s_tx);
    return rc;
}

int kiss_fido_select(const kiss_fido_io *io)
{
    if (!io || !io->xfer)
        return FIDO_ERR_ARG;
    uint8_t apdu[5 + sizeof FIDO_AID + 1] = { 0x00, 0xA4, 0x04, 0x00,
                                              sizeof FIDO_AID };
    memcpy(apdu + 5, FIDO_AID, sizeof FIDO_AID);
    size_t n;
    uint16_t sw;
    int rc = exchange(io, apdu, sizeof apdu, s_rx, sizeof s_rx, &n, &sw);
    if (rc) return rc;
    return sw == SW_OK ? FIDO_OK : FIDO_ERR_NOT_FIDO;
}

// ---- AES-256-CBC with a zero IV, no padding (protocol 1) ----

static void cbc(const uint8_t key[32], bool enc, const uint8_t *in,
                uint8_t *out, size_t n)
{
    uint8_t prev[16] = { 0 }, blk[16];
    for (size_t i = 0; i < n; i += 16) {
        if (enc) {
            for (int j = 0; j < 16; j++) blk[j] = in[i + j] ^ prev[j];
            wally_aes(key, 32, blk, 16, AES_FLAG_ENCRYPT, out + i, 16);
            memcpy(prev, out + i, 16);
        } else {
            uint8_t c[16];
            memcpy(c, in + i, 16);
            wally_aes(key, 32, c, 16, AES_FLAG_DECRYPT, blk, 16);
            for (int j = 0; j < 16; j++) out[i + j] = blk[j] ^ prev[j];
            memcpy(prev, c, 16);
        }
    }
    kiss_wipe(blk, sizeof blk);
    kiss_wipe(prev, sizeof prev);
}

// authData: the part after the fixed 37 bytes, at *ext; flags in *flags.
static bool auth_data(rbuf reply, const uint8_t **ad, size_t *ad_len)
{
    rbuf v;
    return map_find(reply, 2, NULL, &v) && r_bytes(&v, ad, ad_len) &&
           *ad_len >= 37;
}

// The hmac-secret value in an authData extensions map starting at ext.
static bool hmac_ext(const uint8_t *ext, size_t n, rbuf *val)
{
    rbuf m = { ext, ext + n };
    return map_find(m, 0, "hmac-secret", val);
}

int kiss_fido_make(const kiss_fido_io *io, uint8_t cred[FIDO_CRED_MAX],
                   size_t *cred_len)
{
    if (!io || !io->xfer || !io->rng || !cred || !cred_len)
        return FIDO_ERR_ARG;
    *cred_len = 0;
    uint8_t cdh[32];
    static const uint8_t user_id[1] = { 0x01 };
    io->rng(cdh, sizeof cdh);

    wbuf w = { s_tx, 0, sizeof s_tx, false };
    uint8_t cmd = CMD_MAKE_CREDENTIAL;
    w_raw(&w, &cmd, 1);
    w_head(&w, 5, 6);
    w_int(&w, 1); w_bytes(&w, cdh, sizeof cdh);
    w_int(&w, 2); w_head(&w, 5, 1); w_text(&w, "id"); w_text(&w, RP_ID);
    w_int(&w, 3); w_head(&w, 5, 2);
        w_text(&w, "id"); w_bytes(&w, user_id, sizeof user_id);
        w_text(&w, "name"); w_text(&w, RP_ID);
    w_int(&w, 4); w_head(&w, 4, 1); w_head(&w, 5, 2);
        w_text(&w, "alg"); w_int(&w, -7);
        w_text(&w, "type"); w_text(&w, "public-key");
    w_int(&w, 6); w_head(&w, 5, 1); w_text(&w, "hmac-secret"); w_bool(&w, true);
    w_int(&w, 7); w_head(&w, 5, 1); w_text(&w, "rk"); w_bool(&w, false);
    kiss_wipe(cdh, sizeof cdh);
    if (w.bad)
        return FIDO_ERR_ARG;

    rbuf reply;
    int rc = ctap(io, w.n, &reply);
    if (rc) return rc;
    const uint8_t *ad;
    size_t n;
    if (!auth_data(reply, &ad, &n))
        return FIDO_ERR_REPLY;
    uint8_t flags = ad[32];
    if (!(flags & AD_UP) || !(flags & AD_AT) || n < 37 + 16 + 2)
        return FIDO_ERR_REPLY;
    size_t cl = (size_t)ad[53] << 8 | ad[54];
    if (cl < FIDO_CRED_MIN || cl > FIDO_CRED_MAX || cl > n - 55)
        return FIDO_ERR_REPLY;
    rbuf rest = { ad + 55 + cl, ad + n };
    if (!r_skip(&rest, 0))                         // the credential's public key
        return FIDO_ERR_REPLY;
    // A key that ignored the request made a credential with no secret.
    rbuf v;
    int major;
    uint64_t val;
    if (!(flags & AD_ED) || !hmac_ext(rest.p, left(&rest), &v) ||
        !r_head(&v, &major, &val) || major != 7 || val != 21)
        return FIDO_ERR_NO_HMAC;
    memcpy(cred, ad + 55, cl);
    *cred_len = cl;
    return FIDO_OK;
}

static void w_cose(wbuf *w, const uint8_t pub[64])
{
    w_head(w, 5, 5);
    w_int(w, 1); w_int(w, 2);        // kty: EC2
    w_int(w, 3); w_int(w, -25);      // alg: ECDH-ES+HKDF-256, as the spec says
    w_int(w, -1); w_int(w, 1);       // crv: P-256
    w_int(w, -2); w_bytes(w, pub, 32);
    w_int(w, -3); w_bytes(w, pub + 32, 32);
}

// The key's half of the ECDH, from authenticatorClientPIN getKeyAgreement.
static int key_agreement(const kiss_fido_io *io, uint8_t peer[64])
{
    wbuf w = { s_tx, 0, sizeof s_tx, false };
    uint8_t cmd = CMD_CLIENT_PIN;
    w_raw(&w, &cmd, 1);
    w_head(&w, 5, 2);
    w_int(&w, 1); w_int(&w, 1);      // pinUvAuthProtocol 1
    w_int(&w, 2); w_int(&w, 2);      // getKeyAgreement
    rbuf reply, cose, v;
    int rc = ctap(io, w.n, &reply);
    if (rc) return rc;
    const uint8_t *x, *y;
    size_t xn, yn;
    int64_t crv;
    if (!map_find(reply, 1, NULL, &cose) ||
        !map_find(cose, -1, NULL, &v) || !r_int(&v, &crv) || crv != 1 ||
        !map_find(cose, -2, NULL, &v) || !r_bytes(&v, &x, &xn) || xn != 32 ||
        !map_find(cose, -3, NULL, &v) || !r_bytes(&v, &y, &yn) || yn != 32)
        return FIDO_ERR_REPLY;
    memcpy(peer, x, 32);
    memcpy(peer + 32, y, 32);
    return FIDO_OK;
}

int kiss_fido_answer(const kiss_fido_io *io, const uint8_t *cred,
                     size_t cred_len, const uint8_t salt[FIDO_SALT_LEN],
                     uint8_t answer[FIDO_ANSWER_LEN])
{
    if (!io || !io->xfer || !io->rng || !io->ecdh || !cred || !salt ||
        !answer || cred_len < FIDO_CRED_MIN || cred_len > FIDO_CRED_MAX)
        return FIDO_ERR_ARG;
    uint8_t peer[64], mine[64], z[32], shared[32], enc[32], mac[32], cdh[32];
    int rc = key_agreement(io, peer);
    if (rc) return rc;
    if (io->ecdh(peer, mine, z) != 0)
        return FIDO_ERR_ARG;
    wally_sha256(z, sizeof z, shared, sizeof shared);   // protocol 1's kdf
    kiss_wipe(z, sizeof z);
    cbc(shared, true, salt, enc, sizeof enc);
    wally_hmac_sha256(shared, sizeof shared, enc, sizeof enc, mac, sizeof mac);
    io->rng(cdh, sizeof cdh);

    wbuf w = { s_tx, 0, sizeof s_tx, false };
    uint8_t cmd = CMD_GET_ASSERTION;
    w_raw(&w, &cmd, 1);
    w_head(&w, 5, 4);
    w_int(&w, 1); w_text(&w, RP_ID);
    w_int(&w, 2); w_bytes(&w, cdh, sizeof cdh);
    w_int(&w, 3); w_head(&w, 4, 1); w_head(&w, 5, 2);
        w_text(&w, "id"); w_bytes(&w, cred, cred_len);
        w_text(&w, "type"); w_text(&w, "public-key");
    w_int(&w, 4); w_head(&w, 5, 1); w_text(&w, "hmac-secret"); w_head(&w, 5, 3);
        w_int(&w, 1); w_cose(&w, mine);
        w_int(&w, 2); w_bytes(&w, enc, sizeof enc);
        w_int(&w, 3); w_bytes(&w, mac, 16);          // protocol 1: first 16
    kiss_wipe(cdh, sizeof cdh);
    kiss_wipe(enc, sizeof enc);
    kiss_wipe(mac, sizeof mac);
    if (w.bad) { rc = FIDO_ERR_ARG; goto out; }

    rbuf reply, v;
    rc = ctap(io, w.n, &reply);
    if (rc) goto out;
    const uint8_t *ad, *out_enc;
    size_t n, on;
    rc = FIDO_ERR_REPLY;
    if (!auth_data(reply, &ad, &n))
        goto out;
    uint8_t flags = ad[32];
    // An assertion carries no attested credential data; one that claims to
    // is not a reply this file reads.
    if (!(flags & AD_UP) || (flags & AD_AT))
        goto out;
    if (!(flags & AD_ED) || !hmac_ext(ad + 37, n - 37, &v)) {
        rc = FIDO_ERR_NO_HMAC;
        goto out;
    }
    // One salt in, so exactly one encrypted 32 byte output back.
    if (!r_bytes(&v, &out_enc, &on) || on != FIDO_ANSWER_LEN)
        goto out;
    cbc(shared, false, out_enc, answer, FIDO_ANSWER_LEN);
    rc = FIDO_OK;
out:
    kiss_wipe(shared, sizeof shared);
    kiss_wipe(peer, sizeof peer);
    kiss_wipe(mine, sizeof mine);
    kiss_wipe(s_rx, sizeof s_rx);
    return rc;
}
