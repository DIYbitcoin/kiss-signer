// Hostile-PSBT cases: what a coordinator can put in a PSBT to make the signer
// report something other than the truth. Three families, each adapted from a
// published signer's attack suite and rebuilt here on this signer's own
// fixtures:
//
//   - a PSBT that already carries a signature under one of our keys, so the
//     signer's own signature never lands and "signed" is a claim about bytes
//     somebody else wrote;
//   - extra or contradictory key derivations naming this wallet's fingerprint
//     on an input or an output;
//   - a fingerprint that claims (or disclaims) ownership falsely.
//
// Every fixture is built with libwally directly, independent of the code
// under test, from the BIP84 dev mnemonic the rest of test_crypto.c uses.
// Signatures are checked here by recomputing the sighash and verifying, not by
// asking kiss_psbt whether it signed.
#include <stdio.h>
#include <string.h>

#include "kiss_crypto.h"
#include "kiss_psbt.h"

#include <wally_bip32.h>
#include <wally_bip39.h>
#include <wally_crypto.h>
#include <wally_map.h>
#include <wally_psbt.h>
#include <wally_psbt_members.h>
#include <wally_script.h>
#include <wally_transaction.h>
#include <wally_transaction_members.h>

#define H BIP32_INITIAL_HARDENED_CHILD

static int fails;

static void chkb(const char *name, int ok)
{
    if (ok) printf("PASS: %s\n", name);
    else { printf("FAIL: %s\n", name); fails++; }
}

static struct ext_key a_master;
static uint8_t a_fp[4];

static void derive(const uint32_t *path, size_t n, struct ext_key *o)
{
    bip32_key_from_parent_path(&a_master, path, n, BIP32_FLAG_KEY_PRIVATE, o);
}

static void p2wpkh(const uint8_t pub[33], uint8_t spk[22])
{
    size_t w = 0;
    wally_witness_program_from_bytes(pub, 33, WALLY_SCRIPT_HASH160, spk, 22, &w);
}

// Replace the keypath map of input (out == 0) or output (out == 1) `idx` with
// these entries, in exactly this order. wally keeps insertion order through a
// serialize/parse round trip, and the order is what two of the cases turn on.
static void set_keypaths(struct wally_psbt *p, int out, size_t idx, int n,
                         const uint8_t (*pubs)[33], const uint8_t (*fps)[4],
                         const uint32_t (*paths)[5])
{
    struct wally_map *m = NULL;
    int ok = wally_map_keypath_public_key_init_alloc(2, &m) == WALLY_OK;
    for (int i = 0; ok && i < n; i++)
        ok = wally_map_keypath_add(m, pubs[i], 33, fps[i], 4, paths[i], 5) == WALLY_OK;
    ok = ok && (out ? wally_psbt_set_output_keypaths(p, idx, m)
                    : wally_psbt_set_input_keypaths(p, idx, m)) == WALLY_OK;
    if (!ok)
        printf("FAIL: attack fixture keypaths\n");
    wally_map_free(m);
}

static void kp1(struct wally_psbt *p, int out, size_t idx, const uint8_t pub[33],
                const uint8_t fp[4], const uint32_t path[5])
{
    uint8_t pubs[1][33], fps[1][4];
    uint32_t paths[1][5];
    memcpy(pubs[0], pub, 33);
    memcpy(fps[0], fp, 4);
    memcpy(paths[0], path, sizeof paths[0]);
    set_keypaths(p, out, idx, 1, (const uint8_t (*)[33])pubs,
                 (const uint8_t (*)[4])fps, (const uint32_t (*)[5])paths);
}

// A valid public key nobody in this file holds the derivation for: the point
// for the scalar b..b. A pattern like 02 11..11 is usually not on the curve,
// and libwally refuses it before the signer ever sees it.
static void stranger_pub(uint8_t b, uint8_t out[33])
{
    uint8_t priv[32];
    memset(priv, b, 32);
    if (wally_ec_public_key_from_private_key(priv, 32, out, 33) != WALLY_OK)
        printf("FAIL: stranger key\n");
}

static const uint32_t P_IN[5]  = {H + 84, H, H, 0, 0};
static const uint32_t P_CHG[5] = {H + 84, H, H, 1, 0};

// One P2WPKH input of ours at 0/0 (100000 sats, previous transaction attached
// so every amount is proven), out0 60000 to a stranger, out1 39000 change at
// 1/0. Returned unserialized so each case can bend one thing.
static struct wally_psbt *base_psbt(void)
{
    struct ext_key kin, kchg;
    derive(P_IN, 5, &kin);
    derive(P_CHG, 5, &kchg);
    uint8_t in_spk[22], chg_spk[22], ext_spk[22] = {0x00, 0x14};
    memset(ext_spk + 2, 0x11, 20);
    p2wpkh(kin.pub_key, in_spk);
    p2wpkh(kchg.pub_key, chg_spk);

    struct wally_tx *prev = NULL, *tx = NULL;
    uint8_t dummy[32], txid[32];
    memset(dummy, 0xBB, 32);
    wally_tx_init_alloc(2, 0, 1, 1, &prev);
    wally_tx_add_raw_input(prev, dummy, 32, 0, 0xFFFFFFFF, NULL, 0, NULL, 0);
    wally_tx_add_raw_output(prev, 100000, in_spk, 22, 0);
    wally_tx_get_txid(prev, txid, 32);

    wally_tx_init_alloc(2, 0, 1, 2, &tx);
    wally_tx_add_raw_input(tx, txid, 32, 0, 0xFFFFFFFD, NULL, 0, NULL, 0);
    wally_tx_add_raw_output(tx, 60000, ext_spk, 22, 0);
    wally_tx_add_raw_output(tx, 39000, chg_spk, 22, 0);

    struct wally_psbt *p = NULL;
    wally_psbt_init_alloc(0, 1, 2, 0, 0, &p);
    wally_psbt_set_global_tx(p, tx);
    wally_psbt_set_input_utxo(p, 0, prev);
    struct wally_tx_output *u = NULL;
    wally_tx_output_init_alloc(100000, in_spk, 22, &u);
    wally_psbt_set_input_witness_utxo(p, 0, u);
    wally_tx_output_free(u);
    kp1(p, 0, 0, kin.pub_key, a_fp, P_IN);
    kp1(p, 1, 1, kchg.pub_key, a_fp, P_CHG);

    wally_tx_free(prev);
    wally_tx_free(tx);
    wally_bzero(&kin, sizeof kin);
    wally_bzero(&kchg, sizeof kchg);
    return p;
}

static size_t ser(struct wally_psbt *p, uint8_t *out, size_t cap)
{
    size_t w = 0;
    if (wally_psbt_to_bytes(p, 0, out, cap, &w) != WALLY_OK)
        w = 0;
    wally_psbt_free(p);
    return w;
}


// Does input `i` of a SIGNED psbt carry a signature under `pub` that verifies
// against the sighash a finalizer will check? Recomputed from the signed bytes
// with wally alone.
static int input_sig_verifies(const uint8_t *psbt, size_t len, size_t i,
                              const uint8_t pub[33])
{
    struct wally_psbt *p = NULL;
    struct wally_tx *tx = NULL;
    int ok = 0;
    if (wally_psbt_from_bytes(psbt, len, 0, &p) != WALLY_OK)
        return 0;
    size_t idx = 0;
    if (wally_map_find(&p->inputs[i].signatures, pub, 33, &idx) == WALLY_OK && idx) {
        const struct wally_map_item *it = &p->inputs[i].signatures.items[idx - 1];
        uint8_t code[32], h[32], sig[64];
        size_t cl = 0;
        if (it->value_len >= 9 && it->value[it->value_len - 1] == WALLY_SIGHASH_ALL &&
            wally_psbt_get_input_scriptcode(p, i, p->inputs[i].witness_utxo->script,
                                            p->inputs[i].witness_utxo->script_len,
                                            code, sizeof code, &cl) == WALLY_OK &&
            wally_psbt_extract(p, WALLY_PSBT_EXTRACT_NON_FINAL, &tx) == WALLY_OK &&
            wally_psbt_get_input_signature_hash(p, i, tx, code, cl, 0, h, 32) == WALLY_OK &&
            wally_ec_sig_from_der(it->value, it->value_len - 1, sig, 64) == WALLY_OK &&
            wally_ec_sig_verify(pub, 33, h, 32, EC_FLAG_ECDSA, sig, 64) == WALLY_OK)
            ok = 1;
    }
    wally_tx_free(tx);
    wally_psbt_free(p);
    return ok;
}

// And does a finalizer accept it end to end?
static int finalizes(const uint8_t *psbt, size_t len)
{
    struct wally_psbt *p = NULL;
    struct wally_tx *tx = NULL;
    int ok = wally_psbt_from_bytes(psbt, len, 0, &p) == WALLY_OK &&
             wally_psbt_finalize(p, 0) == WALLY_OK &&
             wally_psbt_extract(p, 0, &tx) == WALLY_OK;
    wally_tx_free(tx);
    wally_psbt_free(p);
    return ok;
}

static uint8_t pb[4096], sb[4096];

// ---- 1. a signature that is already there ---------------------------------

static void test_presigned(void)
{
    struct ext_key kin, kchg;
    derive(P_IN, 5, &kin);
    derive(P_CHG, 5, &kchg);
    wpsbt_summary_t s;
    size_t pl, sw = 0;

    // Garbage under OUR input key. libwally signs nothing for a key that
    // already has a signature, by design -- so before the fix the signer
    // returned success with these nine bytes as "its" signature.
    static const uint8_t junk[9] = {0x30, 0x06, 0x02, 0x01, 0x01, 0x02, 0x01, 0x01, 0x01};
    struct wally_psbt *p = base_psbt();
    wally_psbt_add_input_signature(p, 0, kin.pub_key, 33, junk, sizeof junk);
    pl = ser(p, pb, sizeof pb);
    chkb("presigned junk: loads", kiss_psbt_load(pb, pl, &s) == 0 && s.status == WPSBT_READY);
    int rc = kiss_psbt_sign(sb, sizeof sb, &sw);
    chkb("presigned junk: never reports success over a bad signature",
         rc != 0 || input_sig_verifies(sb, sw, 0, kin.pub_key));
    chkb("presigned junk: signs, replacing it with a valid one",
         rc == 0 && input_sig_verifies(sb, sw, 0, kin.pub_key) && finalizes(sb, sw));
    kiss_psbt_free();

    // A real signature by another key of ours, filed under our input key.
    // Well formed, verifies against nothing: the same hole without the tell of
    // a malformed DER.
    {
        uint8_t h[32], sig[64], der[73];
        size_t dl = 0;
        memset(h, 0x42, 32);
        wally_ec_sig_from_bytes(kchg.priv_key + 1, 32, h, 32, EC_FLAG_ECDSA, sig, 64);
        wally_ec_sig_to_der(sig, 64, der, sizeof der, &dl);
        der[dl++] = WALLY_SIGHASH_ALL;
        p = base_psbt();
        wally_psbt_add_input_signature(p, 0, kin.pub_key, 33, der, dl);
        pl = ser(p, pb, sizeof pb);
        chkb("presigned wrong sig: loads", kiss_psbt_load(pb, pl, &s) == 0 && s.status == WPSBT_READY);
        rc = kiss_psbt_sign(sb, sizeof sb, &sw);
        chkb("presigned wrong sig: signs with a valid one",
             rc == 0 && input_sig_verifies(sb, sw, 0, kin.pub_key) && finalizes(sb, sw));
        kiss_psbt_free();
    }

    // Legitimate: the owner feeds back a PSBT this device already signed. It
    // must sign again, to the same bytes (RFC6979 + grind is deterministic).
    p = base_psbt();
    pl = ser(p, pb, sizeof pb);
    uint8_t first[4096];
    size_t fl = 0;
    kiss_psbt_load(pb, pl, &s);
    chkb("resign: first sign", kiss_psbt_sign(first, sizeof first, &fl) == 0);
    kiss_psbt_free();
    chkb("resign: signed PSBT loads again",
         kiss_psbt_load(first, fl, &s) == 0 && s.status == WPSBT_READY);
    rc = kiss_psbt_sign(sb, sizeof sb, &sw);
    chkb("resign: signs again, valid", rc == 0 && input_sig_verifies(sb, sw, 0, kin.pub_key));
    char fa[9], fb[9];
    chkb("resign: identical signature",
         rc == 0 && kiss_psbt_sig_fingerprint(first, fl, fa) == 0 &&
         kiss_psbt_sig_fingerprint(sb, sw, fb) == 0 && strcmp(fa, fb) == 0);
    kiss_psbt_free();

    // A signature under a key that is NOT ours rides along untouched and does
    // not stop ours: a foreign partial signature is not this signer's to judge.
    {
        uint8_t other[33];
        stranger_pub(0x33, other);
        p = base_psbt();
        wally_psbt_add_input_signature(p, 0, other, 33, junk, sizeof junk);
        pl = ser(p, pb, sizeof pb);
        chkb("foreign sig: loads", kiss_psbt_load(pb, pl, &s) == 0 && s.status == WPSBT_READY);
        rc = kiss_psbt_sign(sb, sizeof sb, &sw);
        chkb("foreign sig: ours still signs", rc == 0 && input_sig_verifies(sb, sw, 0, kin.pub_key));
        kiss_psbt_free();
    }

    wally_bzero(&kin, sizeof kin);
    wally_bzero(&kchg, sizeof kchg);
}

// ---- 2. extra and contradictory derivations --------------------------------

static void test_extra_derivations(void)
{
    struct ext_key kin, kchg, kother, kfar;
    const uint32_t P_OTHER[5] = {H + 84, H, H, 1, 5};
    const uint32_t P_FAKE[5]  = {H + 84, H, H, 0, 99999};
    const uint32_t P_FAR[5]   = {H + 84, H, H, 1, 100000};
    derive(P_IN, 5, &kin);
    derive(P_CHG, 5, &kchg);
    derive(P_OTHER, 5, &kother);
    derive(P_FAR, 5, &kfar);
    uint8_t fake[33];
    stranger_pub(0x11, fake);
    wpsbt_summary_t s;
    size_t pl, sw = 0;
    char nm[96];

    // Input: the real derivation plus a second entry claiming our fingerprint.
    // Both orders, because the verdict must not depend on which one a parser
    // happens to read first. Before the fix, real-first signed and fake-first
    // refused: the same PSBT, two answers.
    for (int order = 0; order < 2; order++) {
        uint8_t pp[2][33];
        const uint8_t fps[2][4] = {{a_fp[0], a_fp[1], a_fp[2], a_fp[3]},
                                   {a_fp[0], a_fp[1], a_fp[2], a_fp[3]}};
        uint32_t paths[2][5];
        memcpy(pp[order], kin.pub_key, 33);
        memcpy(paths[order], P_IN, sizeof P_IN);
        memcpy(pp[!order], fake, 33);
        memcpy(paths[!order], P_FAKE, sizeof P_FAKE);
        struct wally_psbt *p = base_psbt();
        set_keypaths(p, 0, 0, 2, (const uint8_t (*)[33])pp, fps,
                     (const uint32_t (*)[5])paths);
        pl = ser(p, pb, sizeof pb);
        snprintf(nm, sizeof nm, "input + forged twin (%s first): STOP", order ? "forged" : "real");
        chkb(nm, kiss_psbt_load(pb, pl, &s) == 0 && s.status == WPSBT_STOP);
        snprintf(nm, sizeof nm, "input + forged twin (%s first): no signature", order ? "forged" : "real");
        chkb(nm, kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
        kiss_psbt_free();
    }

    // Input: the real derivation plus a GENUINE second key of ours that the
    // script does not spend. Nothing a single-sig input needs.
    for (int order = 0; order < 2; order++) {
        uint8_t pubs[2][33];
        const uint8_t fps[2][4] = {{a_fp[0], a_fp[1], a_fp[2], a_fp[3]},
                                   {a_fp[0], a_fp[1], a_fp[2], a_fp[3]}};
        uint32_t paths[2][5];
        memcpy(pubs[order], kin.pub_key, 33);
        memcpy(paths[order], P_IN, sizeof P_IN);
        memcpy(pubs[!order], kother.pub_key, 33);
        memcpy(paths[!order], P_OTHER, sizeof P_OTHER);
        struct wally_psbt *p = base_psbt();
        set_keypaths(p, 0, 0, 2, (const uint8_t (*)[33])pubs, fps,
                     (const uint32_t (*)[5])paths);
        pl = ser(p, pb, sizeof pb);
        snprintf(nm, sizeof nm, "input + second real key (%s first): STOP", order ? "second" : "spent");
        chkb(nm, kiss_psbt_load(pb, pl, &s) == 0 && s.status == WPSBT_STOP);
        kiss_psbt_free();
    }

    // Change: the real derivation plus a forged entry claiming our
    // fingerprint. Both orders again.
    for (int order = 0; order < 2; order++) {
        uint8_t pubs[2][33];
        const uint8_t fps[2][4] = {{a_fp[0], a_fp[1], a_fp[2], a_fp[3]},
                                   {a_fp[0], a_fp[1], a_fp[2], a_fp[3]}};
        uint32_t paths[2][5];
        memcpy(pubs[order], kchg.pub_key, 33);
        memcpy(paths[order], P_CHG, sizeof P_CHG);
        memcpy(pubs[!order], fake, 33);
        memcpy(paths[!order], P_FAKE, sizeof P_FAKE);
        struct wally_psbt *p = base_psbt();
        set_keypaths(p, 1, 1, 2, (const uint8_t (*)[33])pubs, fps,
                     (const uint32_t (*)[5])paths);
        pl = ser(p, pb, sizeof pb);
        snprintf(nm, sizeof nm, "change + forged twin (%s first): STOP", order ? "forged" : "real");
        chkb(nm, kiss_psbt_load(pb, pl, &s) == 0 && s.status == WPSBT_STOP);
        kiss_psbt_free();
    }

    // A derivation naming our fingerprint with a path deeper than any key
    // this wallet has. On an output it used to fall through to "a send",
    // quietly, while a 5-deep path with the wrong pubkey refused: one lie,
    // two verdicts. It is a claim of ours that cannot be ours.
    {
        uint8_t v[4 + 4 * 12];
        memcpy(v, a_fp, 4);
        for (int d = 0; d < 12; d++) {
            v[4 + 4 * d] = 5; v[5 + 4 * d] = 0; v[6 + 4 * d] = 0; v[7 + 4 * d] = 0;
        }
        struct wally_psbt *p = base_psbt();
        struct wally_map *m = NULL;
        if (wally_map_keypath_public_key_init_alloc(1, &m) != WALLY_OK ||
            wally_map_add(m, kchg.pub_key, 33, v, sizeof v) != WALLY_OK ||
            wally_psbt_set_output_keypaths(p, 1, m) != WALLY_OK)
            printf("FAIL: attack fixture deep keypath\n");
        wally_map_free(m);
        pl = ser(p, pb, sizeof pb);
        chkb("change claims our fp at depth 12: STOP",
             kiss_psbt_load(pb, pl, &s) == 0 && s.status == WPSBT_STOP);
        kiss_psbt_free();
    }

    // Legitimate: an input that also carries a derivation under somebody
    // else's fingerprint (a coordinator's own bookkeeping, a cosigner's key)
    // is ours exactly once and still signs.
    {
        uint8_t pubs[2][33];
        const uint8_t fps[2][4] = {{a_fp[0], a_fp[1], a_fp[2], a_fp[3]},
                                   {0xde, 0xad, 0xbe, 0xef}};
        const uint32_t paths[2][5] = {{H + 84, H, H, 0, 0}, {H + 84, H, H, 0, 7}};
        memcpy(pubs[0], kin.pub_key, 33);
        memcpy(pubs[1], fake, 33);
        struct wally_psbt *p = base_psbt();
        set_keypaths(p, 0, 0, 2, (const uint8_t (*)[33])pubs, fps, paths);
        pl = ser(p, pb, sizeof pb);
        chkb("input + foreign-fp entry: READY",
             kiss_psbt_load(pb, pl, &s) == 0 && s.status == WPSBT_READY);
        chkb("input + foreign-fp entry: signs valid",
             kiss_psbt_sign(sb, sizeof sb, &sw) == 0 &&
             input_sig_verifies(sb, sw, 0, kin.pub_key));
        kiss_psbt_free();
    }

    // Change parked far out, with a forged input derivation riding along to
    // widen whatever range a signer infers from the inputs. The bar counts
    // from this signer's own verified inputs, and a forged entry is not one:
    // it refuses the whole thing now; without it the gap caution is what fires.
    {
        uint8_t far_spk[22];
        p2wpkh(kfar.pub_key, far_spk);
        for (int with_fake = 0; with_fake < 2; with_fake++) {
            struct wally_psbt *p = base_psbt();
            wally_tx_set_output_script(p->tx, 1, far_spk, 22);
            kp1(p, 1, 1, kfar.pub_key, a_fp, P_FAR);
            if (with_fake) {
                uint8_t pubs[2][33];
                const uint8_t fps[2][4] = {{a_fp[0], a_fp[1], a_fp[2], a_fp[3]},
                                           {a_fp[0], a_fp[1], a_fp[2], a_fp[3]}};
                const uint32_t paths[2][5] = {{H + 84, H, H, 0, 0}, {H + 84, H, H, 0, 99999}};
                memcpy(pubs[0], kin.pub_key, 33);
                memcpy(pubs[1], fake, 33);
                set_keypaths(p, 0, 0, 2, (const uint8_t (*)[33])pubs, fps, paths);
            }
            pl = ser(p, pb, sizeof pb);
            int ok = kiss_psbt_load(pb, pl, &s) == 0;
            if (with_fake)
                chkb("far change + forged input entry: STOP", ok && s.status == WPSBT_STOP);
            else
                chkb("far change alone: gap caution, not plain change",
                     ok && s.status == WPSBT_CAUTION && (s.caution_flags & WPSBT_C_GAP_CHANGE));
            kiss_psbt_free();
        }
    }
    // The same widening with a REAL derivation: a second input that is
    // genuinely ours at 0/99999, with a previous transaction made up to match
    // (so it counts as proven; the coin need not exist), beside the owner's
    // real coin at 0/0, paying
    // back to the owner's own receive address 0/100000. It re-derives, so it
    // is not refused; the bar must still count from the lowest input on that
    // chain, or this one invented coin would hide the output from the warning.
    {
        struct ext_key khigh, kfarrx;
        const uint32_t P_HIGH[5]   = {H + 84, H, H, 0, 99999};
        const uint32_t P_FARRX[5]  = {H + 84, H, H, 0, 100000};
        derive(P_HIGH, 5, &khigh);
        derive(P_FARRX, 5, &kfarrx);
        uint8_t high_spk[22], far_spk[22], txid2[32];
        p2wpkh(khigh.pub_key, high_spk);
        p2wpkh(kfarrx.pub_key, far_spk);
        struct wally_tx *prev2 = NULL;
        uint8_t dummy2[32];
        memset(dummy2, 0xCC, 32);
        wally_tx_init_alloc(2, 0, 1, 1, &prev2);
        wally_tx_add_raw_input(prev2, dummy2, 32, 0, 0xFFFFFFFF, NULL, 0, NULL, 0);
        wally_tx_add_raw_output(prev2, 1000, high_spk, 22, 0);
        wally_tx_get_txid(prev2, txid2, 32);
        struct wally_psbt *p = base_psbt();
        struct wally_tx_input *ti = NULL;
        wally_tx_input_init_alloc(txid2, 32, 0, 0xFFFFFFFD, NULL, 0, NULL, &ti);
        int added = wally_psbt_add_tx_input_at(p, 1, 0, ti) == WALLY_OK;
        wally_tx_input_free(ti);
        wally_psbt_set_input_utxo(p, 1, prev2);
        wally_tx_free(prev2);
        struct wally_tx_output *u = NULL;
        wally_tx_output_init_alloc(1000, high_spk, 22, &u);
        wally_psbt_set_input_witness_utxo(p, 1, u);
        wally_tx_output_free(u);
        kp1(p, 0, 1, khigh.pub_key, a_fp, P_HIGH);
        wally_tx_set_output_script(p->tx, 1, far_spk, 22);
        kp1(p, 1, 1, kfarrx.pub_key, a_fp, P_FARRX);
        pl = ser(p, pb, sizeof pb);
        int ok = added && kiss_psbt_load(pb, pl, &s) == 0;
        chkb("far self-send + real far input: floor from the lowest input",
             ok && s.outs[1].gap_floor == WPSBT_GAP_INDEX);
        chkb("far self-send + real far input: gap caution still fires",
             ok && (s.caution_flags & WPSBT_C_GAP_CHANGE) != 0);
        kiss_psbt_free();
        wally_bzero(&khigh, sizeof khigh);
        wally_bzero(&kfarrx, sizeof kfarrx);
    }
    wally_bzero(&kin, sizeof kin);
    wally_bzero(&kchg, sizeof kchg);
    wally_bzero(&kother, sizeof kother);
    wally_bzero(&kfar, sizeof kfar);
}

// ---- 3. fingerprints that lie ----------------------------------------------

static void test_false_fingerprints(void)
{
    struct ext_key kchg;
    derive(P_CHG, 5, &kchg);
    uint8_t fake[33];
    stranger_pub(0x44, fake);
    const uint8_t foreign_fp[4] = {0xde, 0xad, 0xbe, 0xef};
    wpsbt_summary_t s;
    size_t pl;

    // An output claims our fingerprint and change path under a pubkey that
    // is not the one that path derives.
    struct wally_psbt *p = base_psbt();
    kp1(p, 1, 1, fake, a_fp, P_CHG);
    pl = ser(p, pb, sizeof pb);
    chkb("output claims our fp, forged key: STOP",
         kiss_psbt_load(pb, pl, &s) == 0 && s.status == WPSBT_STOP);
    kiss_psbt_free();

    // The right path and key, paid to the LEGACY address of that key. The
    // key is ours; the address is not one a BIP84 wallet watches.
    {
        uint8_t pkh[25];
        size_t w = 0;
        wally_scriptpubkey_p2pkh_from_bytes(kchg.pub_key, 33, WALLY_SCRIPT_HASH160, pkh, 25, &w);
        p = base_psbt();
        wally_tx_set_output_script(p->tx, 1, pkh, w);
        pl = ser(p, pb, sizeof pb);
        chkb("change key paid to its 1... address: STOP",
             kiss_psbt_load(pb, pl, &s) == 0 && s.status == WPSBT_STOP);
        kiss_psbt_free();
    }

    // Our real change key, at another account of the same seed. Its own key,
    // but not this wallet's account: never passed off as change.
    {
        struct ext_key k999;
        const uint32_t P999[5] = {H + 84, H, H + 999, 0, 0};
        uint8_t spk[22];
        derive(P999, 5, &k999);
        p2wpkh(k999.pub_key, spk);
        p = base_psbt();
        wally_tx_set_output_script(p->tx, 1, spk, 22);
        kp1(p, 1, 1, k999.pub_key, a_fp, P999);
        pl = ser(p, pb, sizeof pb);
        int ok = kiss_psbt_load(pb, pl, &s) == 0;
        chkb("change at account 999h: not counted as change",
             ok && (s.status == WPSBT_STOP || !s.outs[1].is_change));
        kiss_psbt_free();
        wally_bzero(&k999, sizeof k999);
    }

    // The other direction: an output that pays our real change key while its
    // derivation names somebody else's fingerprint. A coordinator that only
    // had the bare zpub writes exactly this. It is shown as a send -- the
    // address is on the screen and the amount counts as leaving -- which
    // over-reports, never hides. Not refused: that would break the bare-zpub
    // coordinators the fingerprint panel in kiss_psbt.h exists for.
    p = base_psbt();
    kp1(p, 1, 1, kchg.pub_key, foreign_fp, P_CHG);
    pl = ser(p, pb, sizeof pb);
    chkb("our change under a foreign fp: shown as a send",
         kiss_psbt_load(pb, pl, &s) == 0 && s.status != WPSBT_STOP &&
         !s.outs[1].is_change && s.send_sats == 99000);
    kiss_psbt_free();

    wally_bzero(&kchg, sizeof kchg);
}

// The signing step holds its own line. Load admits only our standard
// addresses, but a signer handed the master key would sign wherever the
// PSBT's keypath points, so the load gate was the one thing between a
// coordinator and a signature at any path this seed can reach. Here the
// input is bent AFTER load to account 7, outside the wallet, with the public
// key that path really derives: nothing may come out signed.
static void test_sign_rechecks_path(void)
{
    static const uint32_t P_FAR[5] = {H + 84, H, H + 7, 0, 0};
    wpsbt_summary_t sum;
    size_t pl = ser(base_psbt(), pb, sizeof pb);
    chkb("sign path: base loads READY",
         kiss_psbt_load(pb, pl, &sum) == 0 && sum.status == WPSBT_READY);
    struct wally_psbt *p = kiss_psbt_test_loaded();
    struct ext_key kfar;
    derive(P_FAR, 5, &kfar);
    if (p)
        kp1(p, 0, 0, kfar.pub_key, a_fp, P_FAR);
    size_t sw = 0, idx = 0;
    chkb("sign path: account outside the wallet signs nothing",
         p && kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    chkb("sign path: no signature under that key",
         p && wally_map_find(&p->inputs[0].signatures, kfar.pub_key, 33,
                             &idx) == WALLY_OK && idx == 0);
    wally_bzero(&kfar, sizeof kfar);
    kiss_psbt_free();
}

// Put one record at the head of input 0's map. libwally will not write the
// records of an input that is final beside a derivation, so the bytes are
// built by hand, the way a coordinator would send them.
static size_t add_in0(uint8_t *b, size_t len, size_t cap, uint8_t key,
                      const uint8_t *val, uint8_t vl)
{
    size_t p = 5;                                   // past the magic
    while (p < len && b[p]) {                       // the global map
        p += 1u + b[p];
        if (p >= len || b[p] >= 0xfd)
            return 0;
        p += 1u + b[p];
    }
    p++;
    if (p >= len || len + 3u + vl > cap)
        return 0;
    memmove(b + p + 3 + vl, b + p, len - p);
    b[p] = 1; b[p + 1] = key; b[p + 2] = vl;
    memcpy(b + p + 3, val, vl);
    return len + 3u + vl;
}

// An input of ours that arrives already final. libwally leaves the signature
// and the derivation of a final input out of what it writes, so the signer
// said "signed" over a file with no signature of ours in it.
static void test_already_final(void)
{
    static const uint8_t SCRIPTSIG[2] = { 0x01, 0x51 };
    static const uint8_t WITNESS[3] = { 0x01, 0x01, 0x51 };
    wpsbt_summary_t sum;
    size_t sw = 0;
    for (int ver = 0; ver <= 2; ver += 2)
        for (int wit = 0; wit < 2; wit++) {
            struct wally_psbt *p = base_psbt();
            if (ver)
                chkb("final input: v2 fixture", wally_psbt_set_version(p, 0, 2) == WALLY_OK);
            size_t pl = ser(p, pb, sizeof pb);
            chkb("final input: loads READY without the record",
                 kiss_psbt_load(pb, pl, &sum) == 0 && sum.status == WPSBT_READY);
            kiss_psbt_free();
            pl = wit ? add_in0(pb, pl, sizeof pb, 0x08, WITNESS, sizeof WITNESS)
                     : add_in0(pb, pl, sizeof pb, 0x07, SCRIPTSIG, sizeof SCRIPTSIG);
            chkb(wit ? "final input: a final witness is a STOP"
                     : "final input: a final scriptSig is a STOP",
                 pl && kiss_psbt_load(pb, pl, &sum) == 0 && sum.status == WPSBT_STOP &&
                 strcmp(sum.reason, "input is already final") == 0);
            chkb("final input: nothing is signed",
                 kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
            kiss_psbt_free();
        }

    // Finalized the way libwally writes it, with no derivation left to say
    // whose it is. It may be the owner's own signed file, so it is not told
    // as another wallet's.
    {
        struct wally_psbt *q = base_psbt(), *back = NULL;
        int ok = wally_psbt_set_input_final_scriptsig(q, 0, SCRIPTSIG, sizeof SCRIPTSIG) == WALLY_OK;
        size_t ql = ser(q, pb, sizeof pb);
        ok = ok && wally_psbt_from_bytes(pb, ql, 0, &back) == WALLY_OK &&
             back->inputs[0].keypaths.num_items == 0;
        wally_psbt_free(back);
        chkb("final input with its derivation dropped: told as final",
             ok && kiss_psbt_load(pb, ql, &sum) == 0 && sum.status == WPSBT_STOP &&
             strcmp(sum.reason, "input is already final") == 0);
        chkb("final input with its derivation dropped: nothing is signed",
             kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
        kiss_psbt_free();
    }

    // Another wallet's final input is still told as not this wallet's: that
    // sentence is what brings up the two fingerprints to compare.
    {
        static const uint8_t other_fp[4] = {0xde, 0xad, 0xbe, 0xef};
        uint8_t pub[33];
        stranger_pub(0x44, pub);
        struct wally_psbt *q = base_psbt();
        kp1(q, 0, 0, pub, other_fp, P_IN);
        size_t ql = ser(q, pb, sizeof pb);
        ql = add_in0(pb, ql, sizeof pb, 0x08, WITNESS, sizeof WITNESS);
        chkb("final input of another wallet: told as not ours",
             ql && kiss_psbt_load(pb, ql, &sum) == 0 && sum.status == WPSBT_STOP &&
             strcmp(sum.reason, "input is not this wallet's") == 0);
        kiss_psbt_free();
    }

    // And the signing step holds its own line: made final AFTER the load gate.
    size_t pl = ser(base_psbt(), pb, sizeof pb);
    chkb("final input: base loads READY",
         kiss_psbt_load(pb, pl, &sum) == 0 && sum.status == WPSBT_READY);
    struct wally_psbt *p = kiss_psbt_test_loaded();
    chkb("final input: made final after load",
         p && wally_psbt_set_input_final_scriptsig(p, 0, SCRIPTSIG,
                                                   sizeof SCRIPTSIG) == WALLY_OK);
    chkb("final input: signing refuses it too",
         kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();
}

// A transaction that spends nothing or pays nobody. A PSBTv2 that leaves its
// two counts out reads as zero of each, came out READY, and "signed".
static void test_empty_tx(void)
{
    static const uint8_t NO_COUNTS[] = {
        'p', 's', 'b', 't', 0xff,
        0x01, 0x02, 0x04, 0x02, 0x00, 0x00, 0x00,      // tx version 2
        0x01, 0xfb, 0x04, 0x02, 0x00, 0x00, 0x00,      // PSBT version 2
        0x00 };
    static const uint8_t ZERO_COUNTS[] = {
        'p', 's', 'b', 't', 0xff,
        0x01, 0x02, 0x04, 0x02, 0x00, 0x00, 0x00,
        0x01, 0x04, 0x01, 0x00,                        // input count 0
        0x01, 0x05, 0x01, 0x00,                        // output count 0
        0x01, 0xfb, 0x04, 0x02, 0x00, 0x00, 0x00,
        0x00 };
    static const uint8_t NO_INPUTS[] = {
        'p', 's', 'b', 't', 0xff,
        0x01, 0x02, 0x04, 0x02, 0x00, 0x00, 0x00,
        0x01, 0x04, 0x01, 0x00,                        // input count 0
        0x01, 0x05, 0x01, 0x01,                        // output count 1
        0x01, 0xfb, 0x04, 0x02, 0x00, 0x00, 0x00,
        0x00,
        0x01, 0x03, 0x08, 0, 0, 0, 0, 0, 0, 0, 0,      // 0 sats
        0x01, 0x04, 0x16, 0x00, 0x14,                  // a P2WPKH script
        0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11,
        0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11,
        0x00 };
    wpsbt_summary_t sum;
    size_t sw = 0;
    int rc = kiss_psbt_load(NO_COUNTS, sizeof NO_COUNTS, &sum);
    chkb("empty tx: no counts is not signable", rc != 0 || sum.status == WPSBT_STOP);
    chkb("empty tx: no counts, nothing signed", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();
    rc = kiss_psbt_load(ZERO_COUNTS, sizeof ZERO_COUNTS, &sum);
    chkb("empty tx: zero counts is not signable", rc != 0 || sum.status == WPSBT_STOP);
    chkb("empty tx: zero counts, nothing signed", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();
    rc = kiss_psbt_load(NO_INPUTS, sizeof NO_INPUTS, &sum);
    chkb("empty tx: no inputs is a STOP", rc == 0 && sum.status == WPSBT_STOP);
    chkb("empty tx: no inputs, nothing signed", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();

    // Our coin, no outputs: all of it would go to the fee.
    struct wally_psbt *p = base_psbt();
    chkb("empty tx: no-output fixture",
         wally_psbt_set_version(p, 0, 2) == WALLY_OK &&
         wally_psbt_set_tx_modifiable_flags(p, 3) == WALLY_OK &&
         wally_psbt_remove_output(p, 1) == WALLY_OK &&
         wally_psbt_remove_output(p, 0) == WALLY_OK && p->num_inputs == 1);
    size_t pl = ser(p, pb, sizeof pb);
    chkb("empty tx: no outputs is a STOP",
         pl && kiss_psbt_load(pb, pl, &sum) == 0 && sum.status == WPSBT_STOP);
    chkb("empty tx: no outputs, nothing signed", kiss_psbt_sign(sb, sizeof sb, &sw) != 0);
    kiss_psbt_free();
}

int test_psbt_attacks(void)
{
    fails = 0;
    printf("---- hostile PSBTs ----\n");
    uint8_t seed[BIP39_SEED_LEN_512];
    size_t sl = 0;
    if (bip39_mnemonic_to_seed("abandon abandon abandon abandon abandon abandon "
                               "abandon abandon abandon abandon abandon about",
                               NULL, seed, sizeof seed, &sl) != WALLY_OK ||
        bip32_key_from_seed(seed, sizeof seed, BIP32_VER_MAIN_PRIVATE, 0, &a_master) != WALLY_OK ||
        bip32_key_get_fingerprint(&a_master, a_fp, 4) != WALLY_OK) {
        printf("FAIL: attack fixture keys\n");
        return 1;
    }
    wally_bzero(seed, sizeof seed);
    kiss_set_network(0);
    if (kiss_session_open(NULL) != 0) {
        printf("FAIL: attack session open\n");
        return 1;
    }
    test_presigned();
    test_extra_derivations();
    test_false_fingerprints();
    test_sign_rechecks_path();
    test_already_final();
    test_empty_tx();
    wally_bzero(&a_master, sizeof a_master);
    return fails;
}
