// Desktop tests for main/kiss_fido.c, against an emulated FIDO2 key that
// speaks CTAP 2 over ISO 7816 the way a YubiKey does on its smartcard
// interface: select, command chaining, 61xx replies, 9100 while it waits for
// a touch, makeCredential, getKeyAgreement and getAssertion with
// hmac-secret.
//
// What matters most is the answer. It must be exactly the key's HMAC of the
// salt, decrypted, and a reply that is anything else (another key, a
// truncated or oversized field, an assertion shaped like a credential) must
// be refused rather than read. The ECDH is a stand-in here (the board's PSA
// P-256 is proven against a real key on the bench); everything around it is
// the real code.
#include <stdio.h>
#include <string.h>

#include <wally_crypto.h>

#include "kiss_fido.h"

static int ffails;

static void fchk(const char *name, int ok)
{
    if (ok) printf("PASS: %s\n", name);
    else { printf("FAIL: %s\n", name); ffails++; }
}

// ---- the stand-in ECDH: z = SHA-256(min(a,b) || max(a,b)), both sides ----

static void sym(const uint8_t a[64], const uint8_t b[64], uint8_t z[32])
{
    uint8_t buf[128];
    bool lo = memcmp(a, b, 64) < 0;
    memcpy(buf, lo ? a : b, 64);
    memcpy(buf + 64, lo ? b : a, 64);
    wally_sha256(buf, sizeof buf, z, 32);
}

static uint8_t plat_ctr;
static int plat_ecdh(const uint8_t peer[64], uint8_t mine[64], uint8_t z[32])
{
    for (int i = 0; i < 64; i++) mine[i] = (uint8_t)(plat_ctr + i);
    plat_ctr += 7;
    sym(peer, mine, z);
    return 0;
}

static void rng(uint8_t *out, size_t n)
{
    static uint8_t c = 0x55;
    for (size_t i = 0; i < n; i++) out[i] = c++;
}

static void cbc(const uint8_t key[32], bool enc, const uint8_t *in,
                uint8_t *out, size_t n)
{
    uint8_t prev[16] = { 0 }, blk[16], c[16];
    for (size_t i = 0; i < n; i += 16) {
        if (enc) {
            for (int j = 0; j < 16; j++) blk[j] = in[i + j] ^ prev[j];
            wally_aes(key, 32, blk, 16, AES_FLAG_ENCRYPT, out + i, 16);
            memcpy(prev, out + i, 16);
        } else {
            memcpy(c, in + i, 16);
            wally_aes(key, 32, c, 16, AES_FLAG_DECRYPT, blk, 16);
            for (int j = 0; j < 16; j++) out[i + j] = blk[j] ^ prev[j];
            memcpy(prev, c, 16);
        }
    }
}

// ---- a small CBOR reader of its own, so the emulator does not borrow the
// code under test ----

typedef struct { const uint8_t *p, *e; } cur;

static bool hd(cur *c, int *mj, uint32_t *v)
{
    if (c->p >= c->e) return false;
    uint8_t b = *c->p++;
    int ai = b & 31;
    *mj = b >> 5;
    if (ai < 24) { *v = (uint32_t)ai; return true; }
    int n = ai == 24 ? 1 : ai == 25 ? 2 : ai == 26 ? 4 : 0;
    if (!n || c->e - c->p < n) return false;
    *v = 0;
    while (n--) *v = *v << 8 | *c->p++;
    return true;
}

static bool sk(cur *c)
{
    int mj;
    uint32_t v;
    if (!hd(c, &mj, &v)) return false;
    if (mj == 2 || mj == 3) { if ((uint32_t)(c->e - c->p) < v) return false; c->p += v; return true; }
    if (mj == 4) { while (v--) if (!sk(c)) return false; return true; }
    if (mj == 5) { while (v--) if (!sk(c) || !sk(c)) return false; return true; }
    return true;
}

// The value under an int key (text NULL) or a text key in the map at c.
static bool fnd(cur c, int key, const char *text, cur *out)
{
    int mj;
    uint32_t n;
    if (!hd(&c, &mj, &n) || mj != 5) return false;
    while (n--) {
        cur k = c;
        int km;
        uint32_t kv;
        if (!hd(&k, &km, &kv)) return false;
        bool hit = false;
        if (!text && km == 0) hit = (int)kv == key;
        else if (!text && km == 1) hit = -1 - (int)kv == key;
        else if (text && km == 3) hit = kv == strlen(text) && memcmp(k.p, text, kv) == 0;
        if (!sk(&c)) return false;
        if (hit) { *out = c; return true; }
        if (!sk(&c)) return false;
    }
    return false;
}

static bool byt(cur c, const uint8_t **d, uint32_t *n)
{
    int mj;
    if (!hd(&c, &mj, n) || mj != 2) return false;
    *d = c.p;
    return true;
}

// ---- the emulated key ----

static struct {
    uint8_t devkey[32];          // the key's own secret
    uint8_t pub[64];             // its key agreement point
    bool not_fido;
    bool uv_needed;              // a key with a PIN set
    int keepalives;              // 9100s before the answer
    int ka_left;
    bool saw_cancel;
    bool saw_chain;
    size_t max_apdu;
    int chunk;                   // reply bytes per APDU before 61xx
    bool endless_61;
    // makeCredential mischief
    bool mc_no_ext;
    int mc_cred_len;             // 0: 64
    size_t mc_pad;               // an attestation statement this long
    // getAssertion mischief
    bool ga_no_ext, ga_at_flag, ga_no_up, ga_short_ad, ga_huge_len, ga_trunc, ga_ed_clear;
    int ga_out_len;              // 0: 32
    bool ga_lenient;             // answers for any credential, under devkey
    int ka_crv;                  // 0: 1
    int status;                  // a CTAP error to return instead
    // the exchange
    uint8_t in[2048];
    size_t in_n;
    uint8_t out[4096];
    size_t out_n, out_pos;
    bool cancelled;
} E;

static void emu_reset(uint8_t seed)
{
    memset(&E, 0, sizeof E);
    for (int i = 0; i < 32; i++) E.devkey[i] = (uint8_t)(seed + i);
    for (int i = 0; i < 64; i++) E.pub[i] = (uint8_t)(seed * 3 + i);
    E.chunk = 256;
}

static void cred_random(const uint8_t *cred, size_t n, uint8_t out[32])
{
    wally_hmac_sha256(E.devkey, 32, cred, n, out, 32);
}

// A credential is a nonce and a tag only this key can make.
static void make_cred(uint8_t cred[64])
{
    uint8_t tag[32];
    rng(cred, 16);
    wally_hmac_sha256(E.devkey, 32, cred, 16, tag, 32);
    memcpy(cred + 16, tag, 32);
    memset(cred + 48, 0xC5, 16);
}
static bool cred_ok(const uint8_t *cred, size_t n)
{
    uint8_t tag[32];
    if (n != 64) return false;
    wally_hmac_sha256(E.devkey, 32, cred, 16, tag, 32);
    return memcmp(cred + 16, tag, 32) == 0;
}

// Output builders (raw CBOR, hand assembled).
static void o(uint8_t b) { if (E.out_n < sizeof E.out) E.out[E.out_n++] = b; }
static void od(const void *d, size_t n) { for (size_t i = 0; i < n; i++) o(((const uint8_t *)d)[i]); }
static void oh(int mj, uint32_t v)
{
    if (v < 24) o((uint8_t)(mj << 5 | v));
    else if (v < 256) { o((uint8_t)(mj << 5 | 24)); o((uint8_t)v); }
    else { o((uint8_t)(mj << 5 | 25)); o((uint8_t)(v >> 8)); o((uint8_t)v); }
}
static void otext(const char *s) { oh(3, (uint32_t)strlen(s)); od(s, strlen(s)); }
static void ocose(const uint8_t pub[64], int crv)
{
    oh(5, 5);
    o(0x01); o(0x02);
    o(0x03); o(0x38); o(0x18);            // -25
    o(0x20); o((uint8_t)crv);
    o(0x21); oh(2, 32); od(pub, 32);
    o(0x22); oh(2, 32); od(pub + 32, 32);
}

static void rp_hash(uint8_t h[32]) { wally_sha256((const uint8_t *)"kiss", 4, h, 32); }

static void do_make(cur req)
{
    cur v;
    if (E.uv_needed) { o(0x36); return; }
    if (!fnd(req, 6, NULL, &v) || !fnd(v, 0, "hmac-secret", &v) || *v.p != 0xF5) { o(0x2B); return; }
    uint8_t cred[64], h[32];
    make_cred(cred);
    int cl = E.mc_cred_len ? E.mc_cred_len : 64;
    o(0x00);
    oh(5, 3);
    o(0x01); otext("packed");
    // authData
    size_t ad_len = 37 + 16 + 2 + (size_t)cl + 78 + (E.mc_no_ext ? 0 : 14);
    o(0x02); oh(2, (uint32_t)ad_len);
    rp_hash(h); od(h, 32);
    o((uint8_t)(0x41 | (E.mc_no_ext ? 0 : 0x80)));
    o(0); o(0); o(0); o(1);
    for (int i = 0; i < 16; i++) o(0xAA);
    o((uint8_t)(cl >> 8)); o((uint8_t)cl);
    for (int i = 0; i < cl; i++) o(i < 64 ? cred[i] : 0);
    ocose(E.pub, 1);
    if (!E.mc_no_ext) { oh(5, 1); otext("hmac-secret"); o(0xF5); }
    o(0x03); oh(5, 1); otext("x5c"); oh(2, (uint32_t)E.mc_pad);
    for (size_t i = 0; i < E.mc_pad; i++) o((uint8_t)i);
}

static void do_client_pin(cur req)
{
    cur v;
    if (!fnd(req, 2, NULL, &v) || *v.p != 0x02) { o(0x01); return; }
    o(0x00);
    oh(5, 1);
    o(0x01); ocose(E.pub, E.ka_crv ? E.ka_crv : 1);
}

static void do_assert(cur req)
{
    cur al, ext, hs, v;
    const uint8_t *cred, *x, *y, *enc, *auth;
    uint32_t cl, xn, yn, en, an;
    if (E.uv_needed) { o(0x36); return; }
    if (!fnd(req, 3, NULL, &al)) { o(0x2E); return; }
    al.p++;                                   // the one entry
    if (!fnd(al, 0, "id", &v) || !byt(v, &cred, &cl)) { o(0x2E); return; }
    if (!E.ga_lenient && !cred_ok(cred, cl)) { o(0x2E); return; }
    if (!fnd(req, 4, NULL, &ext) || !fnd(ext, 0, "hmac-secret", &hs) ||
        !fnd(hs, 1, NULL, &v) ||
        !fnd(v, -2, NULL, &v)) { o(0x2B); return; }
    byt(v, &x, &xn);
    fnd(hs, 1, NULL, &v); fnd(v, -3, NULL, &v); byt(v, &y, &yn);
    fnd(hs, 2, NULL, &v); byt(v, &enc, &en);
    fnd(hs, 3, NULL, &v); byt(v, &auth, &an);
    uint8_t theirs[64], z[32], shared[32], mac[32], salt[32], cr[32], out[32], oenc[32];
    memcpy(theirs, x, 32); memcpy(theirs + 32, y, 32);
    sym(E.pub, theirs, z);
    wally_sha256(z, 32, shared, 32);
    wally_hmac_sha256(shared, 32, enc, en, mac, 32);
    if (en != 32 || an != 16 || memcmp(mac, auth, 16) != 0) { o(0x33); return; }
    cbc(shared, false, enc, salt, 32);
    cred_random(cred, cl, cr);
    wally_hmac_sha256(cr, 32, salt, 32, out, 32);
    cbc(shared, true, out, oenc, 32);

    int olen = E.ga_out_len ? E.ga_out_len : 32;
    uint8_t h[32];
    o(0x00);
    oh(5, 3);
    o(0x01); oh(5, 2); otext("id"); oh(2, cl); od(cred, cl); otext("type"); otext("public-key");
    if (E.ga_huge_len) {                      // a byte string that claims 4 GB
        o(0x02); o(0x5A); o(0xFF); o(0xFF); o(0xFF); o(0xFF);
        return;
    }
    size_t ad_len = E.ga_short_ad ? 36 : 37 + (E.ga_no_ext ? 0 : 1 + 12 + (olen < 24 ? 1 : 2) + (size_t)olen);
    o(0x02); oh(2, (uint32_t)ad_len);
    size_t ad_start = E.out_n;
    rp_hash(h); od(h, E.ga_short_ad ? 31 : 32);
    uint8_t fl = (uint8_t)((E.ga_no_up ? 0 : 0x01) |
                           (E.ga_no_ext || E.ga_ed_clear ? 0 : 0x80) |
                           (E.ga_at_flag ? 0x40 : 0));
    o(fl);
    o(0); o(0); o(0); o(2);
    if (E.ga_trunc) {                         // the reply ends inside authData
        (void)ad_start;
        return;
    }
    if (!E.ga_short_ad && !E.ga_no_ext) {
        oh(5, 1); otext("hmac-secret"); oh(2, (uint32_t)olen);
        for (int i = 0; i < olen; i++) o(i < 32 ? oenc[i] : 0);
    }
    o(0x03); oh(2, 8); od("sigsigsi", 8);
}

static void process(void)
{
    E.out_n = E.out_pos = 0;
    if (E.status) { o((uint8_t)E.status); return; }
    cur req = { E.in + 1, E.in + E.in_n };
    switch (E.in[0]) {
    case 0x01: do_make(req); break;
    case 0x02: do_assert(req); break;
    case 0x06: do_client_pin(req); break;
    default:   o(0x01); break;
    }
}

static void deliver(uint8_t *resp, size_t *rlen, uint16_t *sw)
{
    if (E.endless_61) { *rlen = 0; *sw = 0x6100; return; }
    size_t left = E.out_n - E.out_pos;
    size_t n = left > (size_t)E.chunk ? (size_t)E.chunk : left;
    memcpy(resp, E.out + E.out_pos, n);
    E.out_pos += n;
    *rlen = n;
    left -= n;
    *sw = left ? (uint16_t)(0x6100 | (left > 255 ? 0 : left)) : 0x9000;
}

static int emu_xfer(void *ctx, const uint8_t *cmd, size_t n, uint8_t *resp,
                    size_t cap, size_t *rlen, uint16_t *sw)
{
    (void)ctx; (void)cap;
    *rlen = 0;
    if (n > E.max_apdu) E.max_apdu = n;
    if (n < 4) { *sw = 0x6700; return 0; }
    uint8_t cla = cmd[0], ins = cmd[1];
    if (ins == 0xA4) {
        static const uint8_t aid[] = { 0xA0, 0x00, 0x00, 0x06, 0x47, 0x2F, 0x00, 0x01 };
        if (E.not_fido || n < 13 || memcmp(cmd + 5, aid, 8) != 0) { *sw = 0x6A82; return 0; }
        memcpy(resp, "FIDO_2_0", 8);
        *rlen = 8;
        *sw = 0x9000;
        return 0;
    }
    if (ins == 0xC0) { deliver(resp, rlen, sw); return 0; }
    if (ins == 0x10) {
        size_t lc = cmd[4];
        if (E.in_n + lc > sizeof E.in) { *sw = 0x6700; return 0; }
        memcpy(E.in + E.in_n, cmd + 5, lc);
        E.in_n += lc;
        if (cla & 0x10) { E.saw_chain = true; *sw = 0x9000; return 0; }
        process();
        E.in_n = 0;
        E.ka_left = E.keepalives;
        E.cancelled = false;
    } else if (ins == 0x11) {
        if (cmd[2] == 0x11) {
            E.saw_cancel = true;
            E.cancelled = true;
            E.out_n = E.out_pos = 0;
            o(0x2D);
            E.ka_left = 0;
        }
    } else {
        *sw = 0x6D00;
        return 0;
    }
    if (E.ka_left > 0) {
        E.ka_left--;
        resp[0] = 0x02;                      // waiting for a touch
        *rlen = 1;
        *sw = 0x9100;
        return 0;
    }
    deliver(resp, rlen, sw);
    return 0;
}

static int polls;
static int stop_after = -1;
static bool keep_going(void) { return stop_after < 0 || polls++ < stop_after; }

static const kiss_fido_io IO = { emu_xfer, NULL, rng, plat_ecdh, keep_going, NULL };

// What the key should answer: HMAC(its secret for the credential, salt).
static void expected(const uint8_t *cred, size_t n, const uint8_t salt[32],
                     uint8_t out[32])
{
    uint8_t cr[32];
    cred_random(cred, n, cr);
    wally_hmac_sha256(cr, 32, salt, 32, out, 32);
}

int test_fido(void)
{
    ffails = 0;
    uint8_t cred[FIDO_CRED_MAX], salt[32], salt2[32], a[32], b[32], want[32];
    size_t cl = 0;
    for (int i = 0; i < 32; i++) { salt[i] = (uint8_t)i; salt2[i] = (uint8_t)(i + 1); }

    emu_reset(1);
    fchk("fido: select finds the FIDO part", kiss_fido_select(&IO) == FIDO_OK);
    E.not_fido = true;
    fchk("fido: a device without one is not FIDO", kiss_fido_select(&IO) == FIDO_ERR_NOT_FIDO);
    E.not_fido = false;

    fchk("fido: make returns a credential",
         kiss_fido_make(&IO, cred, &cl) == FIDO_OK && cl == 64);
    fchk("fido: answer works", kiss_fido_answer(&IO, cred, cl, salt, a) == FIDO_OK);
    expected(cred, cl, salt, want);
    fchk("fido: the answer is the key's HMAC of the salt", memcmp(a, want, 32) == 0);
    fchk("fido: the same salt gives the same answer",
         kiss_fido_answer(&IO, cred, cl, salt, b) == FIDO_OK && memcmp(a, b, 32) == 0);
    fchk("fido: another salt gives another answer",
         kiss_fido_answer(&IO, cred, cl, salt2, b) == FIDO_OK && memcmp(a, b, 32) != 0);
    fchk("fido: a long request goes in chained pieces, none too long",
         E.saw_chain && E.max_apdu <= 261);

    // Another key, same credential: it does not know it.
    uint8_t keep_cred[64];
    memcpy(keep_cred, cred, 64);
    emu_reset(2);
    fchk("fido: another key does not know the credential",
         kiss_fido_answer(&IO, keep_cred, 64, salt, b) == FIDO_ERR_NOT_MINE);
    // A key that answers for any credential cannot answer like the owner's.
    E.ga_lenient = true;
    fchk("fido: a key answering anything answers differently",
         kiss_fido_answer(&IO, keep_cred, 64, salt, b) == FIDO_OK && memcmp(a, b, 32) != 0);

    // Waiting for a touch, then the answer; and a cancel while waiting.
    emu_reset(1);
    E.keepalives = 5;
    fchk("fido: it waits through the touch",
         kiss_fido_answer(&IO, keep_cred, 64, salt, b) == FIDO_OK && memcmp(a, b, 32) == 0);
    stop_after = 2; polls = 0;
    E.keepalives = 50;
    fchk("fido: stopping while it blinks cancels it",
         kiss_fido_answer(&IO, keep_cred, 64, salt, b) == FIDO_ERR_CANCEL && E.saw_cancel);
    stop_after = -1;

    // A long reply comes in pieces.
    emu_reset(1);
    E.mc_pad = 900;
    E.chunk = 200;
    fchk("fido: a long reply is read through 61xx",
         kiss_fido_make(&IO, cred, &cl) == FIDO_OK && cl == 64);
    E.endless_61 = true;
    fchk("fido: an endless 61xx is refused, not looped on",
         kiss_fido_make(&IO, cred, &cl) == FIDO_ERR_REPLY);

    // The key says no.
    emu_reset(1);
    E.uv_needed = true;
    fchk("fido: a key that wants its PIN says so", kiss_fido_make(&IO, cred, &cl) == FIDO_ERR_PIN);
    emu_reset(1);
    E.status = 0x2F;
    fchk("fido: no touch in time", kiss_fido_answer(&IO, keep_cred, 64, salt, b) == FIDO_ERR_TOUCH);

    // Replies that must be refused, from makeCredential...
    emu_reset(1);
    E.mc_no_ext = true;
    fchk("fido: a credential made without hmac-secret is refused",
         kiss_fido_make(&IO, cred, &cl) == FIDO_ERR_NO_HMAC && cl == 0);
    emu_reset(1);
    E.mc_cred_len = 200;
    fchk("fido: a credential id longer than the record is refused",
         kiss_fido_make(&IO, cred, &cl) == FIDO_ERR_REPLY && cl == 0);
    emu_reset(1);
    E.mc_cred_len = 8;
    fchk("fido: a credential id too short is refused",
         kiss_fido_make(&IO, cred, &cl) == FIDO_ERR_REPLY && cl == 0);

    // ...from the key agreement...
    emu_reset(1);
    E.ka_crv = 2;
    fchk("fido: a key agreement on another curve is refused",
         kiss_fido_answer(&IO, keep_cred, 64, salt, b) == FIDO_ERR_REPLY);

    // ...and from getAssertion.
    struct { const char *name; bool *flag; int want; } bad[] = {
        { "fido: an assertion without hmac-secret", &E.ga_no_ext, FIDO_ERR_NO_HMAC },
        { "fido: an assertion that claims a new credential", &E.ga_at_flag, FIDO_ERR_REPLY },
        { "fido: an assertion nobody was present for", &E.ga_no_up, FIDO_ERR_REPLY },
        { "fido: authData cut short", &E.ga_short_ad, FIDO_ERR_REPLY },
        { "fido: a length that runs off the reply", &E.ga_huge_len, FIDO_ERR_REPLY },
        { "fido: authData longer than the reply holding it", &E.ga_trunc, FIDO_ERR_REPLY },
        { "fido: extensions the flags do not announce are not read", &E.ga_ed_clear, FIDO_ERR_NO_HMAC },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        emu_reset(1);
        *bad[i].flag = true;
        memset(b, 0xEE, sizeof b);
        int rc = kiss_fido_answer(&IO, keep_cred, 64, salt, b);
        fchk(bad[i].name, rc == bad[i].want);
    }
    emu_reset(1);
    E.ga_out_len = 48;
    fchk("fido: an output for two salts is refused",
         kiss_fido_answer(&IO, keep_cred, 64, salt, b) == FIDO_ERR_REPLY);
    emu_reset(1);
    E.ga_out_len = 16;
    fchk("fido: an output too short is refused",
         kiss_fido_answer(&IO, keep_cred, 64, salt, b) == FIDO_ERR_REPLY);

    // Arguments.
    fchk("fido: a credential outside the sizes is refused before any I/O",
         kiss_fido_answer(&IO, keep_cred, FIDO_CRED_MIN - 1, salt, b) == FIDO_ERR_ARG &&
         kiss_fido_answer(&IO, keep_cred, FIDO_CRED_MAX + 1, salt, b) == FIDO_ERR_ARG);

    return ffails;
}
