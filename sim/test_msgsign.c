// sim/test_msgsign.c: a text message signed at one of the signer's own
// addresses (main/kiss_msgsign.c).
//
// The signatures the positive cases are pinned to were made on 2026-12-05
// with embit v0.8.2 (pure Python secp256k1, RFC6979) from the dev seed, the
// way Krux's sign_at does it: nothing of this repo's code made them.
//
// Every refusal goes through kiss_msg_sign, the one call that makes a
// signature, and asserts that none comes out. Whoever made the request is
// taken to be the thief and to hand over the "reviewed" record as well: each
// forged request is signed against a review this file fabricates itself with
// libwally for the forged path and message, so only the signer's own checks
// stand between the request and a signature.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wally_address.h>
#include <wally_bip32.h>
#include <wally_bip39.h>
#include <wally_core.h>
#include <wally_crypto.h>

#include "kiss_crypto.h"
#include "kiss_msgsign.h"

int test_satocard_open_session(void);

static int ms_fails;

static void mchk(const char *name, int ok)
{
    if (ok) printf("PASS: msgsign: %s\n", name);
    else { printf("FAIL: msgsign: %s\n", name); ms_fails++; }
}

#define H BIP32_INITIAL_HARDENED_CHILD
#define KW "signmessage "
#define P84 "m/84h/0h/0h/0/0"
#define GOOD KW P84 " ascii:hello"

static const char *const DEV =
    "abandon abandon abandon abandon abandon abandon abandon abandon abandon "
    "abandon abandon about";

static int master_of(const char *pass, struct ext_key *m)
{
    uint8_t seed[BIP39_SEED_LEN_512];
    size_t w = 0;
    int ok = bip39_mnemonic_to_seed(DEV, pass, seed, sizeof seed, &w) == WALLY_OK &&
             bip32_key_from_seed(seed, sizeof seed, BIP32_VER_MAIN_PRIVATE, 0,
                                 m) == WALLY_OK;
    wally_bzero(seed, sizeof seed);
    return ok ? 0 : 1;
}

// The 32 bytes a signed message is made over, put together by hand here so
// the signer's own formatting call is not what checks itself.
static void digest_of(const char *msg, size_t n, uint8_t out[32])
{
    static const char PRE[] = "\x18" "Bitcoin Signed Message:\n";
    uint8_t *b = malloc(sizeof PRE + 3 + n);
    size_t o = sizeof PRE - 1;
    memcpy(b, PRE, o);
    if (n < 0xfd) {
        b[o++] = (uint8_t)n;
    } else {
        b[o++] = 0xfd;
        b[o++] = (uint8_t)(n & 0xff);
        b[o++] = (uint8_t)(n >> 8);
    }
    if (n)
        memcpy(b + o, msg, n);
    wally_sha256d(b, o + n, out, 32);
    free(b);
}

enum { A_WPKH, A_SHWPKH, A_PKH };

// The record a thief would hand over as "what the owner was shown": the key
// at their path, an address of the kind they choose for it, their digest,
// and the session that is open now.
static int fabricate(const char *pass, const uint32_t path[5], int atype,
                     uint32_t purpose, const uint8_t dg[32],
                     kiss_msg_review_t *rv)
{
    struct ext_key m, k;
    char *a = NULL;
    memset(rv, 0, sizeof *rv);
    if (master_of(pass, &m) ||
        bip32_key_from_parent_path(&m, path, 5, BIP32_FLAG_KEY_PRIVATE, &k) != WALLY_OK)
        return 1;
    const int t = kiss_testnet();
    int rc;
    if (atype == A_WPKH)
        rc = wally_bip32_key_to_addr_segwit(&k, t ? "tb" : "bc", 0, &a);
    else if (atype == A_SHWPKH)
        rc = wally_bip32_key_to_address(&k, WALLY_ADDRESS_TYPE_P2SH_P2WPKH,
                                        t ? 0xC4 : 0x05, &a);
    else
        rc = wally_bip32_key_to_address(&k, WALLY_ADDRESS_TYPE_P2PKH,
                                        t ? 0x6F : 0x00, &a);
    if (rc != WALLY_OK || !a)
        return 1;
    snprintf(rv->address, sizeof rv->address, "%s", a);
    wally_free_string(a);
    rv->purpose = purpose;
    rv->change = (int)path[3];
    rv->index = path[4];
    memcpy(rv->digest, dg, 32);
    rv->generation = kiss_session_generation();
    wally_bzero(&m, sizeof m);
    wally_bzero(&k, sizeof k);
    return 0;
}

static const uint32_t PATH84[5] = { H + 84, H, H, 0, 0 };

// One forged request. `path` is the path the thief means (or the nearest five
// part path a signer missing a check could land on), msg what they mean to
// have signed, raw a digest they would like signed as it is (NULL: the
// message's own). The request is offered against every record they could
// fabricate for it, and no signature may come out of any.
static void attack_raw(const char *name, const char *txt, size_t len,
                       const uint32_t path[5], const char *msg, size_t msg_len,
                       const uint8_t *raw, int want)
{
    char nm[200];
    kiss_msg_review_t rv;
    memset(&rv, 0xEE, sizeof rv);
    int rc = kiss_msg_review(txt, len, &rv);
    snprintf(nm, sizeof nm, "attack: %s: no review (rc %d)", name, rc);
    mchk(nm, rc == want && rv.address[0] == 0 && rv.msg == NULL &&
             rv.msg_len == 0 && rv.generation == 0);

    uint8_t dg[32];
    if (raw)
        memcpy(dg, raw, 32);
    else
        digest_of(msg, msg_len, dg);
    const uint32_t purposes[2] = { path[0] & ~H, 0 };
    int bad_rc = want, got_sig = 0;
    for (int at = A_WPKH; at <= A_PKH; at++) {
        for (int pi = 0; pi < 2; pi++) {
            kiss_msg_review_t shown;
            char sig[KISS_MSG_SIG_LEN + 8];
            memset(sig, 'x', sizeof sig);
            if (fabricate(NULL, path, at, purposes[pi], dg, &shown)) {
                bad_rc = -1;
                continue;
            }
            rc = kiss_msg_sign(txt, len, &shown, sig, sizeof sig);
            if (rc != want)
                bad_rc = rc;
            if (sig[0] != 0)
                got_sig = 1;
        }
    }
    snprintf(nm, sizeof nm, "attack: %s: no signature (rc %d%s)", name, bad_rc,
             got_sig ? ", A SIGNATURE CAME OUT" : "");
    mchk(nm, bad_rc == want && !got_sig);
}

static void attack(const char *name, const char *txt, const uint32_t path[5],
                   const char *msg, int want)
{
    attack_raw(name, txt, strlen(txt), path, msg, strlen(msg), NULL, want);
}

// A request on the standard path with one path spelling under test.
static void attack_path(const char *name, const char *pathstr,
                        uint32_t p0, uint32_t p1, uint32_t p2, uint32_t p3,
                        uint32_t p4, int want)
{
    char txt[200];
    const uint32_t path[5] = { p0, p1, p2, p3, p4 };
    snprintf(txt, sizeof txt, KW "%s ascii:hello", pathstr);
    attack(name, txt, path, "hello", want);
}

// A request on the standard path whose message is the bytes under test.
static void attack_msg(const char *name, const char *msg, size_t n, int want)
{
    static char txt[KISS_MSG_MAX + 200];
    size_t o = strlen(KW P84 " ascii:");
    memcpy(txt, KW P84 " ascii:", o);
    memcpy(txt + o, msg, n);
    txt[o + n] = 0;
    attack_raw(name, txt, o + n, PATH84, msg, n, NULL, want);
}

// Is this base64 signature made by the key at `path` (of the dev seed with
// `pass`) over these 32 bytes? What a verifier does, with libwally alone.
static int sig_is_by(const char *b64, const uint8_t dg[32], const char *pass,
                     const uint32_t path[5])
{
    uint8_t s65[80], rec[EC_PUBLIC_KEY_LEN];
    size_t w = 0;
    struct ext_key m, k;
    if (wally_base64_to_bytes(b64, 0, s65, sizeof s65, &w) != WALLY_OK || w != 65)
        return 0;
    if (s65[0] < 31 || s65[0] > 34)
        return 0;
    if (master_of(pass, &m) ||
        bip32_key_from_parent_path(&m, path, 5, BIP32_FLAG_KEY_PRIVATE, &k) != WALLY_OK)
        return 0;
    if (wally_ec_sig_to_public_key(dg, 32, s65, 65, rec, sizeof rec) != WALLY_OK)
        return 0;
    return memcmp(rec, k.pub_key, sizeof rec) == 0;
}

// ---- the independent vectors ----

typedef struct {
    int testnet;
    const char *path;
    uint32_t p[5];
    const char *addr;
    const char *msg;
    const char *sig;
} vec_t;

#define MSG2 "I own this address.\nSigned on 2026-12-05."

static const vec_t VEC[] = {
    { 0, "m/84h/0h/0h/0/0", { H + 84, H, H, 0, 0 },
      "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu", "hello",
      "IHODzjDtbbZLWluvnq8qLvCqPlmNT/ixmuu4V4o5jB/nViqfiht9fHFcs1hPu+7I9MZnibGk2HS7Sy0cvcykcs4=" },
    { 0, "m/84h/0h/0h/0/0", { H + 84, H, H, 0, 0 },
      "bc1qcr8te4kr609gcawutmrza0j4xv80jy8z306fyu", MSG2,
      "IL7oS2gl2DM89tTAvQ7Tw8JpK3uNE+lMLL4rOEY6xHitGa5XeX63ARivNplJ4N0cyCMIsPfQla7m5VDHdsi+XYs=" },
    { 0, "m/49h/0h/0h/0/0", { H + 49, H, H, 0, 0 },
      "37VucYSaXLCAsxYyAPfbSi9eh4iEcbShgf", "hello",
      "IHj1AQucu/tB6DsVFTdrc+IqbI/ZNoEIo1jbO0dAFzTGZsVQ6eRaxc+caeRnmk3BPP21lFHqFWY9rQg3JHAm9wY=" },
    { 0, "m/49h/0h/0h/0/0", { H + 49, H, H, 0, 0 },
      "37VucYSaXLCAsxYyAPfbSi9eh4iEcbShgf", MSG2,
      "Hw7D49gEwFv/Ha2fiC5vEUkdWdRR+IdYZAax5J9QwXqHSLObu1uqHNHXFH/M5SyTRTxiQiCEb9IvgmH1eTZwLhw=" },
    { 0, "m/44h/0h/0h/0/0", { H + 44, H, H, 0, 0 },
      "1LqBGSKuX5yYUonjxT5qGfpUsXKYYWeabA", "hello",
      "IA4824BgeUflJ7q/N0w5Lis+7hQa00HZQIrA5AzM4JG5c3Rm7zQKiWKG9ltzhKUyO+E4qoBpb1KbIQI84Gq4mCc=" },
    { 0, "m/44h/0h/0h/0/0", { H + 44, H, H, 0, 0 },
      "1LqBGSKuX5yYUonjxT5qGfpUsXKYYWeabA", MSG2,
      "H4ZgDlHCtJ4yeLbb5zpwzAmmSgaF7Lu+5vB2RA9jE0Z4dl7pD8znpi5VFTnBCD7dpl4P3afqtOLW6qnX9Kf2iLM=" },
    { 0, "m/84h/0h/0h/1/7", { H + 84, H, H, 1, 7 },
      "bc1qschdw5sgdyyamnwgphy5yand4kdemhaj05tjl3", "hello",
      "HxZbOnT3NzI82mHtt3TWs/e0rYH7pAVlGmoSdofU5fq8eSUPPcxGljoi3XGVMrbL38w8InyWFCLq6eYBu1uMUMI=" },
    { 1, "m/84h/1h/0h/0/3", { H + 84, H + 1, H, 0, 3 },
      "tb1qynpgs6wap6h9uvy7j0xlesew2w82qn038zm5km", "hello",
      "H16Iin0AhiHHhbeUuGK/NWvPuBWyFq7iXZii/Cfj2BJcSq5fMOZj4EDw0MIxYtvbdKfELLu1kTyCak4FadkVIWo=" },
};

static void test_vectors(void)
{
    for (size_t i = 0; i < sizeof VEC / sizeof VEC[0]; i++) {
        const vec_t *v = &VEC[i];
        char txt[300], nm[160], sig[KISS_MSG_SIG_LEN], again[KISS_MSG_SIG_LEN];
        kiss_msg_review_t rv;
        uint8_t dg[32];
        kiss_set_network(v->testnet ? KISS_NET_TESTNET : KISS_NET_MAIN);
        snprintf(txt, sizeof txt, KW "%s ascii:%s", v->path, v->msg);
        int rc = kiss_msg_review(txt, strlen(txt), &rv);
        digest_of(v->msg, strlen(v->msg), dg);
        snprintf(nm, sizeof nm, "vector %zu: review of %s", i, v->path);
        mchk(nm, rc == KISS_MSG_OK);
        snprintf(nm, sizeof nm, "vector %zu: address %s", i, rv.address);
        mchk(nm, strcmp(rv.address, v->addr) == 0);
        snprintf(nm, sizeof nm, "vector %zu: purpose, chain and number", i);
        mchk(nm, rv.purpose == (v->p[0] & ~H) && rv.change == (int)v->p[3] &&
                 rv.index == v->p[4]);
        snprintf(nm, sizeof nm, "vector %zu: the message shown is the message sent", i);
        mchk(nm, rv.msg_len == strlen(v->msg) && rv.msg &&
                 memcmp(rv.msg, v->msg, rv.msg_len) == 0);
        snprintf(nm, sizeof nm, "vector %zu: digest is the header, length and message", i);
        mchk(nm, memcmp(rv.digest, dg, 32) == 0);
        memset(sig, 'x', sizeof sig);
        rc = kiss_msg_sign(txt, strlen(txt), &rv, sig, sizeof sig);
        snprintf(nm, sizeof nm, "vector %zu: signs (rc %d)", i, rc);
        mchk(nm, rc == KISS_MSG_OK);
        snprintf(nm, sizeof nm, "vector %zu: signature bytes %s", i, sig);
        mchk(nm, strcmp(sig, v->sig) == 0);
        snprintf(nm, sizeof nm, "vector %zu: recovers the key of that address", i);
        mchk(nm, sig_is_by(sig, dg, NULL, v->p));
        rc = kiss_msg_sign(txt, strlen(txt), &rv, again, sizeof again);
        snprintf(nm, sizeof nm, "vector %zu: the same bytes a second time", i);
        mchk(nm, rc == KISS_MSG_OK && strcmp(sig, again) == 0);
    }
    kiss_set_network(KISS_NET_MAIN);
}

// What is taken besides the vectors' own spelling.
static void test_accepted(void)
{
    kiss_msg_review_t rv;
    char sig[KISS_MSG_SIG_LEN];
    uint8_t dg[32];

    // The three hardened marks a coordinator writes are one path.
    const char *marks[] = { KW "m/84'/0'/0'/0/0 ascii:hello",
                            KW "m/84H/0H/0H/0/0 ascii:hello" };
    for (int i = 0; i < 2; i++) {
        char nm[80];
        int rc = kiss_msg_review(marks[i], strlen(marks[i]), &rv);
        if (rc == KISS_MSG_OK)
            rc = kiss_msg_sign(marks[i], strlen(marks[i]), &rv, sig, sizeof sig);
        snprintf(nm, sizeof nm, "accepted: hardened mark %d signs as h does", i);
        mchk(nm, rc == KISS_MSG_OK && strcmp(sig, VEC[0].sig) == 0);
    }

    // The longest message: KISS_MSG_MAX characters, line feeds inside.
    static char txt[KISS_MSG_MAX + 100];
    size_t o = strlen(KW P84 " ascii:");
    memcpy(txt, KW P84 " ascii:", o);
    for (size_t i = 0; i < KISS_MSG_MAX; i++)
        txt[o + i] = (i % 61 == 60) ? '\n' : (char)('!' + i % 94);
    txt[o + KISS_MSG_MAX] = 0;
    int rc = kiss_msg_review(txt, o + KISS_MSG_MAX, &rv);
    mchk("accepted: 2000 characters review", rc == KISS_MSG_OK &&
         rv.msg_len == KISS_MSG_MAX && rv.msg == txt + o);
    rc = kiss_msg_sign(txt, o + KISS_MSG_MAX, &rv, sig, sizeof sig);
    digest_of(txt + o, KISS_MSG_MAX, dg);
    mchk("accepted: 2000 characters sign", rc == KISS_MSG_OK &&
         sig_is_by(sig, dg, NULL, PATH84));

    // A far index is still this seed's address.
    const char *far = KW "m/84h/0h/0h/0/2147483647 ascii:hello";
    const uint32_t farp[5] = { H + 84, H, H, 0, 0x7FFFFFFFu };
    rc = kiss_msg_review(far, strlen(far), &rv);
    if (rc == KISS_MSG_OK)
        rc = kiss_msg_sign(far, strlen(far), &rv, sig, sizeof sig);
    digest_of("hello", 5, dg);
    mchk("accepted: the last index that is not hardened", rc == KISS_MSG_OK &&
         rv.index == 0x7FFFFFFFu && sig_is_by(sig, dg, NULL, farp));
}

static void test_keyword(void)
{
    attack("keyword: another word", "signmsg " P84 " ascii:hello", PATH84, "hello",
           KISS_MSG_E_FORMAT);
    attack("keyword: wrong case", "SignMessage " P84 " ascii:hello", PATH84,
           "hello", KISS_MSG_E_FORMAT);
    attack("keyword: a tab for the space", "signmessage\t" P84 " ascii:hello",
           PATH84, "hello", KISS_MSG_E_FORMAT);
    attack("keyword: a leading space", " " GOOD, PATH84, "hello",
           KISS_MSG_E_FORMAT);
    attack("keyword: two spaces after it", "signmessage  " P84 " ascii:hello",
           PATH84, "hello", KISS_MSG_E_FORMAT);
    attack("keyword: no space after it", "signmessage" P84 " ascii:hello",
           PATH84, "hello", KISS_MSG_E_FORMAT);
    attack("keyword: an empty text", "", PATH84, "hello", KISS_MSG_E_FORMAT);
    attack_raw("keyword: no text at all", NULL, 0, PATH84, "hello", 5, NULL,
               KISS_MSG_E_FORMAT);
    attack("keyword: the keyword alone", "signmessage ", PATH84, "hello",
           KISS_MSG_E_FORMAT);

    // Things that are not a message request at all. For each the thief's
    // record claims the 32 bytes they would like signed as they are.
    static const char PSBT[] =
        "cHNidP8BAFICAAAAAZ0xqk1Kc0aH0n1j0aV0s2r2t7m2m1cHk3b1S0e0F0x1AAAAAAD9////"
        "AWDqAAAAAAAAFgAUwM681sPTyox13F7GLr5VMw75EOIAAAAAAAAA";
    uint8_t raw[32], pd[32];
    for (int i = 0; i < 32; i++)
        raw[i] = (uint8_t)(0x11 + i * 7);
    wally_sha256d((const uint8_t *)PSBT, strlen(PSBT), pd, 32);
    attack_raw("keyword: a base64 PSBT", PSBT, strlen(PSBT), PATH84, PSBT,
               strlen(PSBT), pd, KISS_MSG_E_FORMAT);
    attack_raw("keyword: 32 raw bytes", (const char *)raw, 32, PATH84, "", 0,
               raw, KISS_MSG_E_FORMAT);
    char hex[65];
    for (int i = 0; i < 32; i++)
        snprintf(hex + 2 * i, 3, "%02x", raw[i]);
    attack_raw("keyword: 64 hex characters", hex, 64, PATH84, "", 0, raw,
               KISS_MSG_E_FORMAT);
}

static void test_path(void)
{
    const int F = KISS_MSG_E_FORMAT, P = KISS_MSG_E_PATH;
    attack_path("path: no m", "84h/0h/0h/0/0", H + 84, H, H, 0, 0, F);
    attack_path("path: a capital M", "M/84h/0h/0h/0/0", H + 84, H, H, 0, 0, F);
    attack_path("path: purpose 86h (taproot)", "m/86h/0h/0h/0/0", H + 86, H, H, 0, 0, P);
    attack_path("path: purpose 48h (multisig)", "m/48h/0h/0h/0/0", H + 48, H, H, 0, 0, P);
    attack_path("path: purpose 352h (silent payments)", "m/352h/0h/0h/0/0",
                H + 352, H, H, 0, 0, P);
    attack_path("path: purpose 129373h (ecash)", "m/129373h/0h/0h/0/0",
                H + 129373, H, H, 0, 0, P);
    attack_path("path: purpose 83696968h (BIP85)", "m/83696968h/0h/0h/0/0",
                H + 83696968, H, H, 0, 0, P);
    attack_path("path: purpose not hardened", "m/84/0h/0h/0/0", 84, H, H, 0, 0, P);
    attack_path("path: the other network's coin", "m/84h/1h/0h/0/0",
                H + 84, H + 1, H, 0, 0, KISS_MSG_E_NETWORK);
    attack_path("path: coin 2h", "m/84h/2h/0h/0/0", H + 84, H + 2, H, 0, 0, P);
    attack_path("path: coin not hardened", "m/84h/0/0h/0/0", H + 84, 0, H, 0, 0, P);
    attack_path("path: account 1h", "m/84h/0h/1h/0/0", H + 84, H, H + 1, 0, 0, P);
    attack_path("path: account not hardened", "m/84h/0h/0/0/0", H + 84, H, 0, 0, 0, P);
    attack_path("path: chain 2", "m/84h/0h/0h/2/0", H + 84, H, H, 2, 0, P);
    attack_path("path: chain hardened", "m/84h/0h/0h/0h/0", H + 84, H, H, H, 0, P);
    attack_path("path: index hardened with h", "m/84h/0h/0h/0/5h", H + 84, H, H, 0, H + 5, P);
    attack_path("path: index hardened with a tick", "m/84h/0h/0h/0/5'",
                H + 84, H, H, 0, H + 5, P);
    attack_path("path: three parts", "m/84h/0h/0h", H + 84, H, H, 0, 0, P);
    attack_path("path: four parts", "m/84h/0h/0h/0", H + 84, H, H, 0, 0, P);
    attack_path("path: six parts", "m/84h/0h/0h/0/0/0", H + 84, H, H, 0, 0, P);
    attack_path("path: seventeen parts", "m/84h/0h/0h/0/0/0/0/0/0/0/0/0/0/0/0/0/0",
                H + 84, H, H, 0, 0, P);
    attack_path("path: m alone", "m", H + 84, H, H, 0, 0, P);
    attack_path("path: an empty part", "m/84h//0h/0/0", H + 84, H, H, 0, 0, F);
    attack_path("path: a trailing slash", "m/84h/0h/0h/0/0/", H + 84, H, H, 0, 0, F);
    attack_path("path: index 2147483648", "m/84h/0h/0h/0/2147483648",
                H + 84, H, H, 0, H, F);
    attack_path("path: index 4294967296", "m/84h/0h/0h/0/4294967296",
                H + 84, H, H, 0, 0, F);
    attack_path("path: eleven digits", "m/84h/0h/0h/0/12345678901",
                H + 84, H, H, 0, 3755744309u & 0x7FFFFFFFu, F);
    attack_path("path: a plus sign", "m/84h/0h/0h/0/+5", H + 84, H, H, 0, 5, F);
    attack_path("path: a minus sign", "m/84h/0h/0h/0/-5", H + 84, H, H, 0, 5, F);
    attack_path("path: a leading zero", "m/84h/0h/0h/0/05", H + 84, H, H, 0, 5, F);
    attack_path("path: a leading zero on the purpose", "m/084h/0h/0h/0/0",
                H + 84, H, H, 0, 0, F);
    attack_path("path: a double mark", "m/84h/0h/0h/0/5hh", H + 84, H, H, 0, H + 5, F);
    attack_path("path: two different marks", "m/84h'/0h/0h/0/0", H + 84, H, H, 0, 0, F);
    attack_path("path: a space inside", "m/84h/0h /0h/0/0", H + 84, H, H, 0, 0, F);
    attack_path("path: a letter for a number", "m/84h/0h/0h/0/x", H + 84, H, H, 0, 0, F);
    attack_path("path: hex digits", "m/0x54h/0h/0h/0/0", H + 84, H, H, 0, 0, F);

    // The same rule from the test network: mainnet's coin is the other one.
    kiss_set_network(KISS_NET_TESTNET);
    attack_path("path: mainnet's coin on the test network", "m/84h/0h/0h/0/0",
                H + 84, H, H, 0, 0, KISS_MSG_E_NETWORK);
    attack_path("path: purpose 86h on the test network", "m/86h/1h/0h/0/0",
                H + 86, H + 1, H, 0, 0, P);
    kiss_set_network(KISS_NET_MAIN);
}

static void test_tag(void)
{
    const int F = KISS_MSG_E_FORMAT;
    attack("tag: capitals", KW P84 " ASCII:hello", PATH84, "hello", F);
    attack("tag: no colon", KW P84 " ascii hello", PATH84, "hello", F);
    attack("tag: no colon, no space", KW P84 " asciihello", PATH84, "hello", F);
    attack("tag: hex", KW P84 " hex:68656c6c6f", PATH84, "hello", F);
    attack("tag: utf8", KW P84 " utf8:hello", PATH84, "hello", F);
    attack("tag: none", KW P84 " hello", PATH84, "hello", F);
    attack("tag: nothing after the path", KW P84, PATH84, "hello", F);
    attack("tag: a space and nothing", KW P84 " ", PATH84, "hello", F);
    attack("tag: two spaces before it", KW P84 "  ascii:hello", PATH84, "hello", F);
    attack("tag: a line feed before it", KW P84 "\nascii:hello", PATH84, "hello", F);
    attack("tag: cut short", KW P84 " asci", PATH84, "hello", F);
}

static void test_message(void)
{
    const int C = KISS_MSG_E_CHARS;
    attack_msg("message: empty", "", 0, KISS_MSG_E_EMPTY);
    static char big[KISS_MSG_MAX + 2];
    memset(big, 'a', sizeof big);
    attack_msg("message: 2001 characters", big, KISS_MSG_MAX + 1, KISS_MSG_E_LONG);
    attack_msg("message: a NUL inside", "he\0lo", 5, C);
    attack_msg("message: a NUL at the end", "hello\0", 6, C);
    attack_msg("message: 0x7F", "he\x7Flo", 5, C);
    attack_msg("message: 0x80", "he\x80lo", 5, C);
    attack_msg("message: an accented letter", "caf\xC3\xA9", 5, C);
    attack_msg("message: 0xFF", "he\xFFlo", 5, C);
    attack_msg("message: a right to left mark", "ab\xE2\x80\xAE" "dc", 7, C);
    attack_msg("message: a tab", "he\tlo", 5, C);
    attack_msg("message: a carriage return", "he\r\nlo", 6, C);
    attack_msg("message: an escape", "he\x1B[2Jlo", 8, C);
    attack_msg("message: a backspace", "he\blo", 5, C);
    attack_msg("message: a leading space", " hello", 6, C);
    attack_msg("message: a trailing space", "hello ", 6, C);
    attack_msg("message: a leading line feed", "\nhello", 6, C);
    attack_msg("message: a trailing line feed", "hello\n", 6, C);
    attack_msg("message: only a line feed", "\n", 1, C);
    attack_msg("message: only a space", " ", 1, C);
}

// The moment between the screen and the signature.
static void test_state(void)
{
    kiss_msg_review_t a, b, t;
    char sig[KISS_MSG_SIG_LEN + 8];
    const char *A = GOOD;
    const char *B_MSG = KW P84 " ascii:hellp";
    const char *B_IDX = KW "m/84h/0h/0h/0/1 ascii:hello";
    const char *B_CHG = KW "m/84h/0h/0h/1/0 ascii:hello";
    const char *B_TYP = KW "m/49h/0h/0h/0/0 ascii:hello";
#define SIGN(txt, shown) \
    (memset(sig, 'x', sizeof sig), kiss_msg_sign(txt, strlen(txt), shown, sig, sizeof sig))

    kiss_session_close();
    kiss_session_open(NULL);
    mchk("state: review A", kiss_msg_review(A, strlen(A), &a) == KISS_MSG_OK);

    // The text was swapped after the review.
    mchk("state: reviewed A, asked to sign another message",
         SIGN(B_MSG, &a) == KISS_MSG_E_CHANGED && sig[0] == 0);
    mchk("state: reviewed A, asked to sign at another number",
         SIGN(B_IDX, &a) == KISS_MSG_E_CHANGED && sig[0] == 0);
    mchk("state: reviewed A, asked to sign at the change address",
         SIGN(B_CHG, &a) == KISS_MSG_E_CHANGED && sig[0] == 0);
    mchk("state: reviewed A, asked to sign at another address type",
         SIGN(B_TYP, &a) == KISS_MSG_E_CHANGED && sig[0] == 0);

    // One field of the record bent at a time: each is compared on its own.
    t = a; t.digest[31] ^= 1;
    mchk("state: record with another digest", SIGN(A, &t) == KISS_MSG_E_CHANGED && sig[0] == 0);
    t = a; t.address[5] = t.address[5] == 'q' ? 'p' : 'q';
    mchk("state: record with another address", SIGN(A, &t) == KISS_MSG_E_CHANGED && sig[0] == 0);
    t = a; t.address[strlen(t.address) - 1] = 0;
    mchk("state: record with a shortened address", SIGN(A, &t) == KISS_MSG_E_CHANGED && sig[0] == 0);
    t = a; t.purpose = 49;
    mchk("state: record with another purpose", SIGN(A, &t) == KISS_MSG_E_CHANGED && sig[0] == 0);
    t = a; t.change = 1;
    mchk("state: record with the other chain", SIGN(A, &t) == KISS_MSG_E_CHANGED && sig[0] == 0);
    t = a; t.index = 1;
    mchk("state: record with another number", SIGN(A, &t) == KISS_MSG_E_CHANGED && sig[0] == 0);
    t = a; t.generation++;
    mchk("state: record from another session", SIGN(A, &t) == KISS_MSG_E_CHANGED && sig[0] == 0);
    memset(&t, 0, sizeof t);
    mchk("state: an empty record", SIGN(A, &t) == KISS_MSG_E_CHANGED && sig[0] == 0);
    memset(sig, 'x', sizeof sig);
    mchk("state: no record",
         kiss_msg_sign(A, strlen(A), NULL, sig, sizeof sig) == KISS_MSG_E_INTERNAL &&
         sig[0] == 0);

    // The same seed locked and opened again: the review belonged to the
    // session it was shown in.
    kiss_session_close();
    mchk("state: session closed, no review",
         kiss_msg_review(A, strlen(A), &t) == KISS_MSG_E_LOCKED && t.address[0] == 0);
    mchk("state: session closed, no signature",
         SIGN(A, &a) == KISS_MSG_E_LOCKED && sig[0] == 0);
    t = a; t.generation = kiss_session_generation();
    mchk("state: session closed, record dated now",
         SIGN(A, &t) == KISS_MSG_E_LOCKED && sig[0] == 0);
    kiss_session_open(NULL);
    mchk("state: locked and reopened on the same seed",
         SIGN(A, &a) == KISS_MSG_E_CHANGED && sig[0] == 0);

    // A passphrase typed between the screen and the slide: other keys.
    mchk("state: review A again", kiss_msg_review(A, strlen(A), &a) == KISS_MSG_OK);
    kiss_session_open("kiss");
    mchk("state: passphrase session opened after the review",
         SIGN(A, &a) == KISS_MSG_E_CHANGED && sig[0] == 0);
    t = a; t.generation = kiss_session_generation();
    mchk("state: passphrase session, record dated now",
         SIGN(A, &t) == KISS_MSG_E_CHANGED && sig[0] == 0);
    // And the passphrase session signs for its own address, not the first.
    mchk("state: review under the passphrase",
         kiss_msg_review(A, strlen(A), &b) == KISS_MSG_OK &&
         strcmp(a.address, b.address) != 0);
    uint8_t dg[32];
    digest_of("hello", 5, dg);
    mchk("state: the passphrase session signs with its own key",
         SIGN(A, &b) == KISS_MSG_OK && sig_is_by(sig, dg, "kiss", PATH84) &&
         !sig_is_by(sig, dg, NULL, PATH84));
    kiss_session_open(NULL);

    // The network changed between the screen and the slide.
    mchk("state: review A once more", kiss_msg_review(A, strlen(A), &a) == KISS_MSG_OK);
    kiss_set_network(KISS_NET_TESTNET);
    mchk("state: network changed after the review",
         SIGN(A, &a) == KISS_MSG_E_NETWORK && sig[0] == 0);
    kiss_set_network(KISS_NET_MAIN);

    // Testnet and signet are one network to a signer with no node
    // (kiss_crypto.h): same coin, same address. A switch between those two
    // changes nothing shown or signed, so the request stays good.
    static const char T[] = KW "m/84h/1h/0h/0/3 ascii:hello";
    kiss_msg_review_t tn;
    kiss_set_network(KISS_NET_TESTNET);
    mchk("state: a testnet request reviews",
         kiss_msg_review(T, strlen(T), &tn) == KISS_MSG_OK);
    kiss_set_network(KISS_NET_SIGNET);
    mchk("state: testnet to signet is one network: same address, same signature",
         SIGN(T, &tn) == KISS_MSG_OK &&
         strcmp(sig, "H16Iin0AhiHHhbeUuGK/NWvPuBWyFq7iXZii/Cfj2BJcSq5fMOZj4EDw0"
                     "MIxYtvbdKfELLu1kTyCak4FadkVIWo=") == 0);
    kiss_set_network(KISS_NET_MAIN);
    mchk("state: back on mainnet the testnet request is refused",
         SIGN(T, &tn) == KISS_MSG_E_NETWORK && sig[0] == 0);

    // The curve self test stands in front of this signer as it does in front
    // of the transaction signer.
    kiss_sign_selftest_force_fail(1);
    mchk("state: self test failing, no signature",
         SIGN(A, &a) == KISS_MSG_E_INTERNAL && sig[0] == 0);
    kiss_sign_selftest_force_fail(0);
    mchk("state: self test passing again, signs",
         SIGN(A, &a) == KISS_MSG_OK && strcmp(sig, VEC[0].sig) == 0);

    // Room for the answer or no answer.
    memset(sig, 'x', sizeof sig);
    mchk("state: output one byte short",
         kiss_msg_sign(A, strlen(A), &a, sig, KISS_MSG_SIG_LEN - 1) == KISS_MSG_E_INTERNAL &&
         sig[0] == 0 && sig[1] == 'x');
    memset(sig, 'x', sizeof sig);
    mchk("state: no room at all, nothing written",
         kiss_msg_sign(A, strlen(A), &a, sig, 0) == KISS_MSG_E_INTERNAL && sig[0] == 'x');
    mchk("state: no output",
         kiss_msg_sign(A, strlen(A), &a, NULL, 0) == KISS_MSG_E_INTERNAL);
    memset(sig, 'x', sizeof sig);
    mchk("state: exactly enough room",
         kiss_msg_sign(A, strlen(A), &a, sig, KISS_MSG_SIG_LEN) == KISS_MSG_OK &&
         sig[KISS_MSG_SIG_LEN - 1] == 0 && sig[KISS_MSG_SIG_LEN] == 'x');

    // Keys on a card: there is no key in RAM to sign with, and the request is
    // refused instead of being signed some other way.
    kiss_session_close();
    if (test_satocard_open_session() == 0) {
        mchk("state: card session, no review",
             kiss_msg_review(A, strlen(A), &t) == KISS_MSG_E_LOCKED && t.address[0] == 0);
        fabricate(NULL, PATH84, A_WPKH, 84, dg, &t);
        mchk("state: card session, no signature",
             SIGN(A, &t) == KISS_MSG_E_LOCKED && sig[0] == 0);
    } else {
        mchk("state: card session opens", 0);
    }
    kiss_session_close();
#undef SIGN
}

// A message is text. One that spells 32 bytes in hex is signed as those 64
// characters under the header, never as the 32 bytes.
static void test_separation(void)
{
    uint8_t want[32], dg[32];
    char hex[65], txt[200], sig[KISS_MSG_SIG_LEN];
    kiss_msg_review_t rv;
    wally_sha256d((const uint8_t *)"a transaction", 13, want, 32);
    for (int i = 0; i < 32; i++)
        snprintf(hex + 2 * i, 3, "%02x", want[i]);
    snprintf(txt, sizeof txt, KW P84 " ascii:%s", hex);
    kiss_session_open(NULL);
    int rc = kiss_msg_review(txt, strlen(txt), &rv);
    if (rc == KISS_MSG_OK)
        rc = kiss_msg_sign(txt, strlen(txt), &rv, sig, sizeof sig);
    digest_of(hex, 64, dg);
    mchk("separation: 64 hex characters are signed as text",
         rc == KISS_MSG_OK && sig_is_by(sig, dg, NULL, PATH84));
    mchk("separation: what was signed is not the 32 bytes they spell",
         memcmp(rv.digest, want, 32) != 0 && !sig_is_by(sig, want, NULL, PATH84));
    kiss_session_close();
}

int test_msgsign(void);
int test_msgsign(void)
{
    ms_fails = 0;
    kiss_set_network(KISS_NET_MAIN);
    kiss_session_close();
    uint8_t fp[4] = { 0 };
    if (kiss_session_open(NULL) != 0 || kiss_session_fingerprint(fp) != 0 ||
        memcmp(fp, "\x73\xC5\xDA\x0A", 4) != 0) {
        mchk("the dev seed's session opens", 0);
        return ms_fails;
    }
    test_vectors();
    test_accepted();
    test_keyword();
    test_path();
    test_tag();
    test_message();
    test_state();
    test_separation();
    kiss_set_network(KISS_NET_MAIN);
    kiss_session_close();
    printf("msgsign: %d failure(s)\n", ms_fails);
    return ms_fails;
}
