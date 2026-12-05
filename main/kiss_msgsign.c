// Sign a text message at one of this signer's own addresses. See
// kiss_msgsign.h for the format and what comes back.
//
// EVERY FIELD TAKEN FROM THE QR CODE, and what forging, omitting or swapping
// it does. Whoever made the code is assumed to be the thief.
//
//   the keyword     Anything but "signmessage " first is refused. A PSBT, a
//                   bare 32 byte value and 64 hex characters are all "not a
//                   request": this signer has no call that signs a hash it
//                   was handed.
//   the path        Exactly m/<44|49|84>h/<coin>h/0h/<0|1>/<index>, the same
//                   rule the transaction signer applies to its own inputs
//                   (kiss_psbt_path_purpose). Another purpose (taproot's 86,
//                   the silent payment, ecash and BIP85 trees), another
//                   account, a third chain, a hardened index, fewer or more
//                   than five parts: refused, so no key outside the addresses
//                   this signer hands out can be made to sign. The coin must
//                   be the network the signer is set to. A valid path swapped
//                   for another valid one signs for the address that is ON
//                   THE SCREEN, because the address shown is derived from the
//                   path that is signed with.
//   the tag         "ascii:" exactly. There is no hex or binary form.
//   the message     1 to KISS_MSG_MAX characters, printable ASCII and line
//                   feeds, not starting or ending in white space. Anything
//                   else refuses the whole request: a byte the screen cannot
//                   draw as itself would be signed unseen.
//   an address      There is none in the format and none is read.
//   a fingerprint   There is none either. A request built for another seed
//                   signs for THIS seed's address at that path, which is the
//                   one shown; the coordinator's own check then fails.
//
// WHAT IS SIGNED is always the double SHA256 of the fixed header, the length
// and the message. The header starts every signed text, so no input chooses
// the 32 bytes that are signed. The text hashed for a transaction is never
// such a text (it ends in hash type bytes a message here cannot hold, or is
// hashed another way for taproot), so one signature standing for both would
// take two different texts with the same SHA256.
#include "kiss_msgsign.h"

#include <string.h>

static const char KW[]  = "signmessage ";
static const char TAG[] = "ascii:";

// One path part: decimal, no sign, no leading zero, under 2^31, then at most
// one of ' h H. Those three marks are the same hardened part, so a path has
// one number per part and no second key behind another spelling.
static int path_part(const char **pp, const char *end, uint32_t *out)
{
    const char *p = *pp;
    uint64_t v = 0;
    int nd = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        if (nd == 1 && v == 0)
            return 1;                       // "084": a leading zero
        v = v * 10 + (uint64_t)(*p - '0');
        if (++nd > 10)
            return 1;
        p++;
    }
    if (nd == 0 || v >= 0x80000000u)
        return 1;
    if (p < end && (*p == 'h' || *p == 'H' || *p == '\'')) {
        v |= 0x80000000u;
        p++;
    }
    *out = (uint32_t)v;
    *pp = p;
    return 0;
}

int kiss_msg_parse(const char *txt, size_t len, kiss_msg_req_t *req)
{
    if (!req)
        return KISS_MSG_E_INTERNAL;
    memset(req, 0, sizeof *req);
    if (!txt)
        return KISS_MSG_E_FORMAT;
    const char *p = txt, *end = txt + len;
    if (len < sizeof KW - 1 || memcmp(p, KW, sizeof KW - 1) != 0)
        return KISS_MSG_E_FORMAT;
    p += sizeof KW - 1;
    if (p >= end || *p != 'm')
        return KISS_MSG_E_FORMAT;
    p++;
    size_t n = 0;
    while (p < end && *p == '/') {
        uint32_t part;
        p++;
        if (path_part(&p, end, &part))
            return KISS_MSG_E_FORMAT;
        if (n < 5)
            req->path[n] = part;
        if (++n > 16)
            return KISS_MSG_E_PATH;
    }
    if (p >= end || *p != ' ')
        return KISS_MSG_E_FORMAT;
    p++;
    if ((size_t)(end - p) < sizeof TAG - 1 || memcmp(p, TAG, sizeof TAG - 1) != 0)
        return KISS_MSG_E_FORMAT;
    p += sizeof TAG - 1;
    if (n != 5)
        return KISS_MSG_E_PATH;

    const size_t ml = (size_t)(end - p);
    if (ml == 0)
        return KISS_MSG_E_EMPTY;
    if (ml > KISS_MSG_MAX)
        return KISS_MSG_E_LONG;
    for (size_t i = 0; i < ml; i++) {
        const unsigned char c = (unsigned char)p[i];
        if (c != '\n' && (c < 0x20 || c > 0x7E))
            return KISS_MSG_E_CHARS;
    }
    // White space at either end draws as nothing. Sparrow trims the message
    // before it builds the code, so it never sends any.
    if (p[0] == ' ' || p[0] == '\n' || p[ml - 1] == ' ' || p[ml - 1] == '\n')
        return KISS_MSG_E_CHARS;
    req->msg = p;
    req->msg_len = ml;
    return KISS_MSG_OK;
}

// The simulator has no libwally. It runs the parser above for real and stands
// in for the two calls below (sim/sim_main.c), as it does for every signer.
#ifndef KISS_NO_WALLY

#include "kiss_crypto.h"
#include "kiss_psbt.h"

#include <wally_address.h>
#include <wally_bip32.h>
#include <wally_core.h>
#include <wally_crypto.h>

// Everything a review is, plus the key when the caller is about to sign.
// priv and pub are written only on KISS_MSG_OK.
static int review_keyed(const char *txt, size_t len, kiss_msg_review_t *rv,
                        uint8_t priv[EC_PRIVATE_KEY_LEN],
                        uint8_t pub[EC_PUBLIC_KEY_LEN])
{
    memset(rv, 0, sizeof *rv);
    kiss_msg_req_t rq;
    int rc = kiss_msg_parse(txt, len, &rq);
    if (rc != KISS_MSG_OK)
        return rc;
    // The transaction signer's rule for its ordinary inputs, not a copy of
    // it: a key that may sign a message is one that may sign such a spend.
    // (The silent payment keys the transaction signer also uses are not
    // reachable here.)
    const uint32_t purpose = kiss_psbt_path_purpose(rq.path, 5);
    if (!purpose)
        return kiss_psbt_path_other_network(rq.path, 5) ? KISS_MSG_E_NETWORK
                                                        : KISS_MSG_E_PATH;
    const struct ext_key *master = kiss_session_master();   // NULL on a card
    if (!master)
        return KISS_MSG_E_LOCKED;

    struct ext_key k;
    char *addr = NULL;
    const int testnet = kiss_testnet();
    rc = KISS_MSG_E_INTERNAL;
    if (bip32_key_from_parent_path(master, rq.path, 5, BIP32_FLAG_KEY_PRIVATE,
                                   &k) != WALLY_OK)
        goto out;
    int ok;
    if (purpose == 84)
        ok = wally_bip32_key_to_addr_segwit(&k, testnet ? "tb" : "bc", 0,
                                            &addr) == WALLY_OK;
    else if (purpose == 49)
        ok = wally_bip32_key_to_address(&k, WALLY_ADDRESS_TYPE_P2SH_P2WPKH,
                                        testnet ? 0xC4 : 0x05, &addr) == WALLY_OK;
    else
        ok = wally_bip32_key_to_address(&k, WALLY_ADDRESS_TYPE_P2PKH,
                                        testnet ? 0x6F : 0x00, &addr) == WALLY_OK;
    if (!ok || !addr || strlen(addr) + 1 > sizeof rv->address)
        goto out;
    size_t w = 0;
    if (wally_format_bitcoin_message((const unsigned char *)rq.msg, rq.msg_len,
                                     BITCOIN_MESSAGE_FLAG_HASH, rv->digest,
                                     sizeof rv->digest, &w) != WALLY_OK ||
        w != sizeof rv->digest)
        goto out;
    strcpy(rv->address, addr);
    rv->purpose = purpose;
    rv->change = (int)rq.path[3];
    rv->index = rq.path[4];
    rv->msg = rq.msg;
    rv->msg_len = rq.msg_len;
    rv->generation = kiss_session_generation();
    if (priv)
        memcpy(priv, k.priv_key + 1, EC_PRIVATE_KEY_LEN);
    if (pub)
        memcpy(pub, k.pub_key, EC_PUBLIC_KEY_LEN);
    rc = KISS_MSG_OK;
out:
    wally_bzero(&k, sizeof k);
    if (addr)
        wally_free_string(addr);
    if (rc != KISS_MSG_OK)
        memset(rv, 0, sizeof *rv);
    return rc;
}

int kiss_msg_review(const char *txt, size_t len, kiss_msg_review_t *rv)
{
    if (!rv)
        return KISS_MSG_E_INTERNAL;
    return review_keyed(txt, len, rv, NULL, NULL);
}

int kiss_msg_sign(const char *txt, size_t len, const kiss_msg_review_t *shown,
                  char *sig, size_t cap)
{
    if (sig && cap)
        sig[0] = 0;
    if (!shown || !sig || cap < KISS_MSG_SIG_LEN)
        return KISS_MSG_E_INTERNAL;

    uint8_t priv[EC_PRIVATE_KEY_LEN] = { 0 }, pub[EC_PUBLIC_KEY_LEN] = { 0 };
    uint8_t s65[EC_SIGNATURE_RECOVERABLE_LEN] = { 0 }, rec[EC_PUBLIC_KEY_LEN];
    kiss_msg_review_t now;
    char *b64 = NULL;
    int rc = review_keyed(txt, len, &now, priv, pub);
    if (rc != KISS_MSG_OK)
        goto out;
    // The screen and the signature are about the same thing or there is no
    // signature: same session, same address, same 32 bytes to sign.
    rc = KISS_MSG_E_CHANGED;
    if (now.generation != shown->generation || now.purpose != shown->purpose ||
        now.change != shown->change || now.index != shown->index ||
        strcmp(now.address, shown->address) != 0 ||
        memcmp(now.digest, shown->digest, sizeof now.digest) != 0)
        goto out;
    rc = KISS_MSG_E_INTERNAL;
    // The same gate kiss_psbt_sign stands behind: the curve code reproduced
    // its golden vectors on this chip, or nothing is signed with a real key.
    if (kiss_sign_selftest() != 0)
        goto out;
    // RFC6979, no grinding: the bytes are the ones any other signer gives for
    // this key and message, which is what lets a test pin them.
    if (wally_ec_sig_from_bytes(priv, sizeof priv, now.digest, sizeof now.digest,
                                EC_FLAG_ECDSA | EC_FLAG_RECOVERABLE,
                                s65, sizeof s65) != WALLY_OK)
        goto out;
    // What a verifier does with it: the first byte must lead back to the key
    // of the address that was shown.
    if (s65[0] < 31 || s65[0] > 34 ||
        wally_ec_sig_to_public_key(now.digest, sizeof now.digest, s65, sizeof s65,
                                   rec, sizeof rec) != WALLY_OK ||
        memcmp(rec, pub, sizeof rec) != 0)
        goto out;
    if (wally_base64_from_bytes(s65, sizeof s65, 0, &b64) != WALLY_OK || !b64 ||
        strlen(b64) != KISS_MSG_SIG_LEN - 1)
        goto out;
    memcpy(sig, b64, KISS_MSG_SIG_LEN);
    rc = KISS_MSG_OK;
out:
    wally_bzero(priv, sizeof priv);
    wally_bzero(s65, sizeof s65);
    if (b64)
        wally_free_string(b64);
    return rc;
}

#endif  // !KISS_NO_WALLY
